// GPU-driven rendering (shaders in gpu_culling.slang), for both pipelines : the CPU only describes the
// frame's objects ; compute shaders cull them against each view (the camera, the sun's cascades) and write
// the arguments of indirect draws, one gpu_draw_indexed_indirect() per mesh instead of a push and a draw
// per object.
//
// On top of it, occlusion culling in two phases, against a pyramid of this frame's own depth : see
// gpu_culling.slang. A pipeline draws R3_VIEW_CAMERA, calls r3_culling_occlusion() with the depth it got,
// then draws R3_VIEW_CAMERA_LATE over it.
//
// Point and spot lights' shadows stay culled on the CPU : which casters a tile sees is what tells whether
// it must be drawn again at all (render3d_lights.c).

#include "renderer/render3d/render3d_internal.h"

#include <SDL3/SDL.h>
#include <stddef.h>
#include <stdio.h>

#define CULL_GROUP_SIZE 64    // numthreads of r3CullCs
#define PYRAMID_GROUP_SIZE 8  // numthreads of the pyramid's shaders
#define MAX_PYRAMID_LEVELS 16
#define BUCKET_TABLE_SIZE 16384 // a power of two, well above R3_MAX_DRAWS

// Mirror CULL_* in gpu_culling.slang.
enum
{
    R3_CULL_CAMERA = 1,
    R3_CULL_EARLY = 2,
    R3_CULL_LATE = 4
};

// Mirrors the COUNTER_* offsets.
typedef struct
{
    uint32_t drawn;
    uint32_t occluded;
    uint32_t triangles;
    uint32_t shadow_drawn;
} CullCounters;

// Mirrors CullDraw.
typedef struct
{
    float center[3];
    float radius;
    float extent[3];
    uint32_t hidden;      // 1 : not from the camera ; 2 : not into the sun's cascades
    uint32_t first_index;
    uint32_t index_count;
    uint32_t draw;
    uint32_t unused;
} CullDraw;

// Mirrors PyramidLayout.
typedef struct
{
    uint32_t size[4];
    uint32_t levels[MAX_PYRAMID_LEVELS][4];
} PyramidLayout;

SDL_COMPILE_TIME_ASSERT(cull_draw_size, sizeof(CullDraw) == 48);
SDL_COMPILE_TIME_ASSERT(indirect_draw_size, sizeof(GpuIndirectDraw) == 20);

// The objects of one mesh drawn by the same pipeline : consecutive draws in every view's commands, for one
// gpu_draw_indexed_indirect().
typedef struct
{
    Mesh* mesh;
    R3DrawKind kind;
    int first;
    int count;
} Bucket;

static GpuPipeline* cull_pipeline;
static GpuPipeline* reset_pipeline;
static GpuPipeline* pyramid_depth_pipeline;
static GpuPipeline* pyramid_depth_ms_pipeline;
static GpuPipeline* pyramid_reduce_pipeline;

static GpuBuffer* commands;   // R3_VIEW_COUNT x R3_MAX_DRAWS GpuIndirectDraw
static GpuBuffer* visibility; // a uint per draw : seen by the camera in the last frame
static GpuBuffer* counters;   // CullCounters
static GpuBuffer* pyramid;    // created with the targets, for their resolution
static PyramidLayout layout;

static Bucket buckets[R3_MAX_DRAWS];
static int bucket_count;
static int draw_buckets[R3_MAX_DRAWS];
static int bucket_table[BUCKET_TABLE_SIZE]; // bucket + 1 ; 0 : empty

// This frame's uploads, all in the frame's buffer.
static uint32_t draws_offset;
static uint32_t planes_offset; // 6 planes per view, see view_planes
static uint32_t layout_offset;
static int cascade_count;
static int occlusion;

int r3_culling_create(void)
{
    if (!gpu_driven_supported())
    {
        return 1; // objects are then culled and drawn one by one, from the CPU
    }

    cull_pipeline = gpu_create_compute_pipeline("r3_cull_cs");
    reset_pipeline = gpu_create_compute_pipeline("r3_cull_reset_cs");
    pyramid_depth_pipeline = gpu_create_compute_pipeline("r3_pyramid_depth_cs");
    pyramid_depth_ms_pipeline = gpu_create_compute_pipeline("r3_pyramid_depth_ms_cs");
    pyramid_reduce_pipeline = gpu_create_compute_pipeline("r3_pyramid_reduce_cs");

    commands = gpu_create_storage_buffer(sizeof(GpuIndirectDraw) * R3_MAX_DRAWS * R3_VIEW_COUNT);
    visibility = gpu_create_storage_buffer(sizeof(uint32_t) * R3_MAX_DRAWS);
    counters = gpu_create_storage_buffer(sizeof(CullCounters));

    return cull_pipeline && reset_pipeline && pyramid_depth_pipeline && pyramid_depth_ms_pipeline && pyramid_reduce_pipeline &&
        commands && visibility && counters;
}

void r3_culling_destroy(void)
{
    GpuPipeline** pipelines[5] = { &cull_pipeline, &reset_pipeline, &pyramid_depth_pipeline, &pyramid_depth_ms_pipeline, &pyramid_reduce_pipeline };
    GpuBuffer** storage[3] = { &commands, &visibility, &counters };

    for (int i = 0; i < 5; i++)
    {
        gpu_destroy_pipeline(*pipelines[i]);
        *pipelines[i] = NULL;
    }

    for (int i = 0; i < 3; i++)
    {
        gpu_destroy_buffer(*storage[i]);
        *storage[i] = NULL;
    }
}

int r3_culling_available(void)
{
    return commands != NULL;
}

// Level 0 at half the resolution, then halves down to a single texel, rounded up : no pixel is left out.
int r3_culling_create_targets(void)
{
    if (!r3_culling_available())
    {
        return 1;
    }

    uint32_t width = (uint32_t)r3.width;
    uint32_t height = (uint32_t)r3.height;
    uint32_t offset = 0;
    uint32_t level = 0;

    SDL_zero(layout);
    layout.size[0] = width;
    layout.size[1] = height;
    layout.size[3] = (uint32_t)r3.msaa_samples;

    do
    {
        width = (width + 1) / 2;
        height = (height + 1) / 2;
        layout.levels[level][0] = offset;
        layout.levels[level][1] = width;
        layout.levels[level][2] = height;
        offset += width * height * (uint32_t)sizeof(float);
        level++;
    } while ((width > 1 || height > 1) && level < MAX_PYRAMID_LEVELS);

    layout.size[2] = level;
    pyramid = gpu_create_storage_buffer(offset);

    return pyramid != NULL;
}

void r3_culling_destroy_targets(void)
{
    gpu_destroy_buffer(pyramid);
    pyramid = NULL;
}

static int find_bucket(Mesh* mesh, R3DrawKind kind)
{
    uint32_t slot = (uint32_t)((((uintptr_t)mesh >> 4) * 2654435761u) >> 7) + (uint32_t)kind;

    for (;; slot++)
    {
        int* entry = &bucket_table[slot & (BUCKET_TABLE_SIZE - 1)];

        if (*entry == 0)
        {
            Bucket* bucket = &buckets[bucket_count++];
            bucket->mesh = mesh;
            bucket->kind = kind;
            bucket->count = 0;
            *entry = bucket_count;
        }

        if (buckets[*entry - 1].mesh == mesh && buckets[*entry - 1].kind == kind)
        {
            return *entry - 1;
        }
    }
}

int r3_culling_prepare(const Mat4* view_projection, const float cascade_planes[][6][4], int cascades)
{
    if (!r3.quality.gpu_driven || !pyramid)
    {
        return 0;
    }

    GpuFrameAllocation draws_memory = gpu_frame_alloc(sizeof(CullDraw) * (size_t)SDL_max(1, r3.draw_count));
    GpuFrameAllocation planes_memory = gpu_frame_alloc(sizeof(float) * 6 * 4 * (size_t)(1 + cascades));
    GpuFrameAllocation layout_memory = gpu_frame_alloc(sizeof(layout));

    if (!draws_memory.mapped || !planes_memory.mapped || !layout_memory.mapped)
    {
        return 0;
    }

    draws_offset = draws_memory.offset;
    planes_offset = planes_memory.offset;
    layout_offset = layout_memory.offset;
    cascade_count = cascades;
    occlusion = r3.quality.gpu_occlusion_culling != 0;

    // Each object's bucket, then where each bucket's objects start, then the objects, sorted by bucket and
    // otherwise in the order they were added.
    SDL_zeroa(bucket_table);
    bucket_count = 0;

    for (int i = 0; i < r3.draw_count; i++)
    {
        draw_buckets[i] = find_bucket(r3.draws[i].mesh, r3_draw_kind(i));
        buckets[draw_buckets[i]].count++;
    }

    int first = 0;

    for (int b = 0; b < bucket_count; b++)
    {
        buckets[b].first = first;
        first += buckets[b].count;
        buckets[b].count = 0;
    }

    CullDraw* out = draws_memory.mapped;

    for (int i = 0; i < r3.draw_count; i++)
    {
        const R3Draw* draw = &r3.draws[i];
        Bucket* bucket = &buckets[draw_buckets[i]];

        CullDraw built; // written whole, never read back from frame memory
        SDL_zero(built);
        SDL_memcpy(built.center, draw->center, sizeof(built.center));
        SDL_memcpy(built.extent, draw->extent, sizeof(built.extent));
        built.radius = draw->radius;
        built.hidden = (draw->hidden ? 1u : 0u) | (r3_sun_caster(draw) ? 0u : 2u);
        built.first_index = (uint32_t)draw->first_index;
        built.index_count = (uint32_t)draw->index_count;
        built.draw = (uint32_t)i;
        out[bucket->first + bucket->count++] = built;
    }

    float camera_planes[6][4];
    r3_frustum_planes(view_projection, camera_planes);
    camera_planes[5][0] = camera_planes[5][1] = camera_planes[5][2] = 0.0f; // no far plane
    camera_planes[5][3] = 1.0f;

    SDL_memcpy(planes_memory.mapped, camera_planes, sizeof(camera_planes));
    SDL_memcpy((uint8_t*)planes_memory.mapped + sizeof(camera_planes), cascade_planes, sizeof(camera_planes) * (size_t)cascades);
    SDL_memcpy(layout_memory.mapped, &layout, sizeof(layout));

    return 1;
}

static int groups(int count, int group_size)
{
    return (count + group_size - 1) / group_size;
}

static float as_float(uint32_t value)
{
    float result;
    SDL_memcpy(&result, &value, sizeof(result)); // read back with asuint()
    return result;
}

// The push constants every culling shader reads (the top of gpu_culling.slang).
static R3PassConstants culling_constants(const R3PassConstants* frame_constants)
{
    R3PassConstants constants;
    SDL_zero(constants);
    SDL_memcpy(constants.ids, frame_constants->ids, sizeof(constants.ids));
    constants.ids[3] = (uint32_t)r3.draw_count;
    constants.inputs[0] = draws_offset;
    constants.inputs[2] = layout_offset;
    constants.params[0] = as_float(gpu_storage_index(commands));
    constants.params[1] = as_float(gpu_storage_index(visibility));
    constants.params[2] = as_float(gpu_storage_index(pyramid));
    constants.params[3] = as_float(gpu_storage_index(counters));
    return constants;
}

static size_t view_commands(int view)
{
    return sizeof(GpuIndirectDraw) * R3_MAX_DRAWS * (size_t)view;
}

// `planes` : 0 for the camera's, 1 + c for cascade c's.
static void cull_view(R3PassConstants* constants, int view, int planes, uint32_t mode)
{
    constants->inputs[1] = planes_offset + (uint32_t)(sizeof(float) * 6 * 4) * (uint32_t)planes;
    constants->inputs[3] = mode;
    constants->params2[0] = as_float((uint32_t)view_commands(view));
    gpu_dispatch(cull_pipeline, constants, sizeof(*constants), groups(r3.draw_count, CULL_GROUP_SIZE), 1);
}

void r3_culling_begin(const R3PassConstants* frame_constants)
{
    R3PassConstants constants = culling_constants(frame_constants);

    gpu_buffer_barrier(counters, GPU_BUFFER_COMPUTE_WRITE);
    gpu_dispatch(reset_pipeline, &constants, sizeof(constants), 1, 1);
    gpu_buffer_barrier(counters, GPU_BUFFER_COMPUTE_WRITE);
    gpu_buffer_barrier(commands, GPU_BUFFER_COMPUTE_WRITE);
    gpu_buffer_barrier(visibility, GPU_BUFFER_COMPUTE_WRITE);

    // Each view writes its own commands : nothing to wait for in between.
    for (int c = 0; c < cascade_count; c++)
    {
        cull_view(&constants, R3_VIEW_CASCADE_0 + c, 1 + c, 0);
    }

    cull_view(&constants, R3_VIEW_CAMERA, 0, R3_CULL_CAMERA | (occlusion ? R3_CULL_EARLY : 0));
    gpu_buffer_barrier(commands, GPU_BUFFER_INDIRECT);
}

int r3_culling_occlusion(const R3PassConstants* frame_constants, Texture* depth, int samples)
{
    if (!r3.gpu_driven || !occlusion)
    {
        return 0;
    }

    R3PassConstants constants = culling_constants(frame_constants);

    constants.inputs[0] = gpu_texture_index(depth);
    gpu_buffer_barrier(pyramid, GPU_BUFFER_COMPUTE_WRITE);
    gpu_dispatch(samples > 1 ? pyramid_depth_ms_pipeline : pyramid_depth_pipeline, &constants, sizeof(constants),
        groups((int)layout.levels[0][1], PYRAMID_GROUP_SIZE), groups((int)layout.levels[0][2], PYRAMID_GROUP_SIZE));
    gpu_buffer_barrier(pyramid, GPU_BUFFER_COMPUTE_WRITE);

    for (uint32_t level = 1; level < layout.size[2]; level++)
    {
        constants.inputs[0] = level;
        gpu_dispatch(pyramid_reduce_pipeline, &constants, sizeof(constants),
            groups((int)layout.levels[level][1], PYRAMID_GROUP_SIZE), groups((int)layout.levels[level][2], PYRAMID_GROUP_SIZE));
        gpu_buffer_barrier(pyramid, GPU_BUFFER_COMPUTE_WRITE);
    }

    constants.inputs[0] = draws_offset;
    gpu_buffer_barrier(commands, GPU_BUFFER_COMPUTE_WRITE);
    gpu_buffer_barrier(visibility, GPU_BUFFER_COMPUTE_WRITE);
    cull_view(&constants, R3_VIEW_CAMERA_LATE, 0, R3_CULL_CAMERA | R3_CULL_LATE);
    gpu_buffer_barrier(commands, GPU_BUFFER_INDIRECT);

    return 1;
}

void r3_culling_end(void)
{
    gpu_request_readback(counters, sizeof(CullCounters));
}

int r3_culling_two_phases(void)
{
    return r3.gpu_driven && occlusion;
}

void r3_culling_draw(R3PassConstants* constants, R3View view, R3DrawKind kind)
{
    // Each draw brings its own index, see GpuIndirectDraw.
    constants->ids[3] = 0;
    gpu_push_constants(constants, sizeof(*constants));

    for (int b = 0; b < bucket_count; b++)
    {
        if (buckets[b].kind == kind)
        {
            gpu_draw_indexed_indirect(buckets[b].mesh, commands, view_commands(view) + sizeof(GpuIndirectDraw) * (size_t)buckets[b].first, buckets[b].count);
        }
    }
}

void r3_culling_stats(Render3DStats* out_stats)
{
    const CullCounters* arrived = gpu_readback();

    if (arrived)
    {
        out_stats->drawn = (int)arrived->drawn;
        out_stats->occluded = (int)arrived->occluded;
        out_stats->triangles = (int)arrived->triangles;
        out_stats->shadow_casters = (int)arrived->shadow_drawn;
    }
}
