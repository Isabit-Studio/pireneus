// The part of a bake that the graphics card does (bake_internal.h) : tracing the rays of the lightmaps' texels and of
// the probes, with its ray tracing hardware or, where it has none, compute shaders that do the same work
// (lightmapper.slang).
//
// Two threads share it. The bake's own lays the scene out, cuts the texels and probes into batches, and waits for
// each ; the renderer's, the only one that may use the graphics card, runs them in slices of a few dozen
// milliseconds between the editor's frames (bake_update()).

#include "bake/bake_internal.h"

#include <stdio.h>

#include "renderer/gpu.h"
#include "debug.h"

#define SLICE_MS 28.0f            // of work between two frames : the editor stays usable, the card stays busy
#define MAX_BATCH (1 << 20)       // texels or probes
#define FIRST_SLICE 16384         // samples, before knowing how fast they go
#define MAX_BUFFER (512ull << 20) // what every Direct3D 12 card can see of one
#define PROGRESS_STEPS 10000

#define MASK_OCCLUDERS 1u
#define MASK_OTHERS 2u
#define LEAF 0x80000000u
#define NONE 0xFFFFFFFFu

// --- What lightmapper.slang reads

typedef struct
{
    float sky[9][4];          // radiance, spherical harmonics
    float sun[4];             // toward it, and its disk's radius at a distance of 1
    uint32_t light_count;
    uint32_t has_sun;
    uint32_t bounces;
    uint32_t aa_samples;
    uint32_t has_triangles;
    uint32_t places_root;     // emulation : their tree's ; NONE : there's none
    uint32_t triangle_count;  // emulation : in leaves, what's past them are places
    uint32_t others;          // hardware : the first of the scene's own triangles that don't occlude
    float probe_margin;       // meters
    float probe_reach;
    float probe_offset_validity;
    float probe_rays;
} Parameters;

typedef struct
{
    float position[3];
    uint32_t type;
    float direction[3];       // directional : toward it
    float range;
    float color[3];
    float clearance;
    float cos_outer;
    float cos_inner;
    uint32_t baked;
    uint32_t unused;
} GpuLight;

typedef struct
{
    float normal[3];
    uint32_t emissive;        // RGB9E5
    uint32_t albedo[3];       // RGB10
    float see_through;
} GpuShading;

typedef struct
{
    float v0[3];
    uint32_t occludes;
    float e1[3];
    uint32_t unused1;
    float e2[3];
    uint32_t unused2;
} GpuTriangle;

typedef struct
{
    float min[3];
    uint32_t child;           // a node, or LEAF | (triangles - 1) << 29 | the first one
    float max[3];
    uint32_t unused;
} GpuChild;

typedef struct
{
    GpuChild children[2];
} GpuNode;

// Where one of a crowd is (Place).
typedef struct
{
    float to_local[12];
    float normals0[3];
    uint32_t occluders;       // hardware : its first triangle, of those that occlude, among all of the scene's
    float normals1[3];
    uint32_t others;          // and of the others
    float normals2[3];
    uint32_t root;            // emulation : its tree's
} GpuPlace;

typedef struct
{
    float lo[2];
    float hi[2];
    uint32_t chart;
    uint32_t first;
    uint32_t count;
    float size;
} GpuTexel;

typedef struct
{
    float position[3];
    float unused;
} GpuProbe;

typedef struct
{
    float sums[4][4];         // spherical harmonics : red, green, blue, and the sky's share
    float position[3];
    float validity;
    float sun;
    float unused[3];
} ProbeSums;

typedef struct
{
    uint32_t parameters_buffer;
    uint32_t lights_buffer;
    uint32_t shading_buffer;
    uint32_t triangles_buffer;
    uint32_t nodes_buffer;
    uint32_t items_buffer;
    uint32_t charts_buffer;
    uint32_t surface_buffer;
    uint32_t entries_buffer;
    uint32_t sums_buffer;
    uint32_t first_item;
    uint32_t item_count;
    uint32_t first_sample;
    uint32_t sample_count;
    uint32_t batch_first;
    uint32_t places_buffer;
} Constants;

SDL_COMPILE_TIME_ASSERT(gpu_texel_size, sizeof(GpuTexel) == 32);
SDL_COMPILE_TIME_ASSERT(gpu_node_size, sizeof(GpuNode) == 64);
SDL_COMPILE_TIME_ASSERT(gpu_light_size, sizeof(GpuLight) == 64);
SDL_COMPILE_TIME_ASSERT(gpu_shading_size, sizeof(GpuShading) == 32);
SDL_COMPILE_TIME_ASSERT(gpu_triangle_size, sizeof(GpuTriangle) == 48);
SDL_COMPILE_TIME_ASSERT(gpu_place_size, sizeof(GpuPlace) == 96);
SDL_COMPILE_TIME_ASSERT(gathered_size, sizeof(Gathered) == 64);
SDL_COMPILE_TIME_ASSERT(probe_sums_size, sizeof(ProbeSums) == 96);
SDL_COMPILE_TIME_ASSERT(surface_triangle_size, sizeof(SurfaceTriangle) == 48);
SDL_COMPILE_TIME_ASSERT(v3_size, sizeof(V3) == 12);
SDL_COMPILE_TIME_ASSERT(parameters_size, sizeof(Parameters) == 208);

// --- The job's

// What the bake's thread waits for.
typedef enum
{
    REQUEST_NONE,
    REQUEST_SCENE,            // the scene and the shaders, for the job's device
    REQUEST_BATCH
} Request;

enum
{
    PIPELINE_TEXELS,
    PIPELINE_PLACE_PROBES,
    PIPELINE_PROBES,
    PIPELINE_COUNT
};

typedef struct
{
    const void* data;
    size_t size;
} Span;

typedef struct BakeGpu
{
    SDL_AtomicInt request;    // Request
    SDL_Semaphore* answered;
    int succeeded;            // the last one
    int scene_device;         // the scene that's there is for this one ; BAKE_DEVICE_AUTO : none
    Work work;                // for the progress only

    // The scene, laid out by the bake's thread.
    Parameters parameters;
    Span lights;
    Span shading;
    Span triangles;           // emulation
    Span nodes;
    Span places;
    float* positions;         // hardware : 9 per triangle
    GpuRayTriangles* geometries; // in pairs, what occludes then what doesn't : the scene's own, then each crowd's
    int geometry_count;
    GpuRayPlace* ray_places;
    int ray_place_count;
    int triangle_count;       // the crowds' too, once each

    // The batch.
    int probes;               // 0 : texels
    int first;
    int count;
    int samples;
    long long done_before;    // samples, in the batches before this one
    long long total;
    Span items;
    Span charts;
    Span surface;
    Span entries;
    void* sums;               // what comes back : Gathered or ProbeSums

    // [by emulation, by the hardware] : created by the bake's thread, as drivers may take seconds to compile them.
    GpuPipeline* pipelines[2][PIPELINE_COUNT];

    // The renderer's thread.
    GpuBuffer* parameters_buffer;
    GpuBuffer* lights_buffer;
    GpuBuffer* shading_buffer;
    GpuBuffer* triangles_buffer;
    GpuBuffer* nodes_buffer;
    GpuBuffer* places_buffer;
    GpuBuffer* items_buffer;
    GpuBuffer* charts_buffer;
    GpuBuffer* surface_buffer;
    GpuBuffer* entries_buffer;
    GpuBuffer* sums_buffer;
    size_t sums_capacity;
    int running;              // the batch is there
    int placed;               // probes : where they go is known
    int sample;               // where the batch is at : samples are done in order, for every item
    int item;
    double rate[PIPELINE_COUNT]; // samples per millisecond ; 0 : not known yet
    long long last_slice;
} BakeGpu;

// --- On the renderer's thread

static void destroy_buffer(GpuBuffer** buffer)
{
    if (*buffer)
    {
        gpu_destroy_buffer(*buffer);
        *buffer = NULL;
    }
}

static void close_batch(BakeGpu* gpu)
{
    destroy_buffer(&gpu->items_buffer);
    destroy_buffer(&gpu->charts_buffer);
    destroy_buffer(&gpu->surface_buffer);
    destroy_buffer(&gpu->entries_buffer);
    gpu->running = 0;
}

static void destroy_scene(BakeGpu* gpu)
{
    close_batch(gpu);
    destroy_buffer(&gpu->parameters_buffer);
    destroy_buffer(&gpu->lights_buffer);
    destroy_buffer(&gpu->shading_buffer);
    destroy_buffer(&gpu->triangles_buffer);
    destroy_buffer(&gpu->nodes_buffer);
    destroy_buffer(&gpu->places_buffer);
    destroy_buffer(&gpu->sums_buffer);
    gpu->sums_capacity = 0;
    gpu_destroy_static_ray_scene();

    SDL_zeroa(gpu->rate);
}

static int upload(GpuBuffer** out_buffer, Span span)
{
    if (span.size > MAX_BUFFER)
    {
        printf("The scene is too large for the graphics card to bake (%.0f MB in one piece).\n", (double)span.size / 1048576.0);
        return 0;
    }

    *out_buffer = gpu_create_buffer(span.data, span.size);
    return *out_buffer != NULL;
}

static int create_scene(BakeGpu* gpu, int ray_tracing)
{
    destroy_scene(gpu);
    Span parameters = { &gpu->parameters, sizeof(gpu->parameters) };

    if (!upload(&gpu->parameters_buffer, parameters) || !upload(&gpu->lights_buffer, gpu->lights) || !upload(&gpu->shading_buffer, gpu->shading) ||
        !upload(&gpu->places_buffer, gpu->places))
    {
        return 0;
    }

    if (!ray_tracing)
    {
        return upload(&gpu->triangles_buffer, gpu->triangles) && upload(&gpu->nodes_buffer, gpu->nodes);
    }

    return gpu_create_static_ray_scene(gpu->geometries, gpu->geometry_count, gpu->ray_places, gpu->ray_place_count);
}

static int open_batch(BakeGpu* gpu)
{
    size_t size = (size_t)gpu->count * (gpu->probes ? sizeof(ProbeSums) : sizeof(Gathered));

    if (size > gpu->sums_capacity)
    {
        destroy_buffer(&gpu->sums_buffer);
        gpu->sums_buffer = gpu_create_storage_buffer(size);
        gpu->sums_capacity = gpu->sums_buffer ? size : 0;
    }

    gpu->sample = 0;
    gpu->item = 0;
    gpu->placed = !gpu->probes;
    gpu->last_slice = 0;
    gpu->running = gpu->sums_buffer && upload(&gpu->items_buffer, gpu->items) &&
        (gpu->probes || (upload(&gpu->charts_buffer, gpu->charts) && upload(&gpu->surface_buffer, gpu->surface) && upload(&gpu->entries_buffer, gpu->entries)));

    return gpu->running;
}

static uint32_t buffer_index(GpuBuffer* buffer)
{
    return buffer ? gpu_buffer_index(buffer) : 0;
}

// Some more of the batch, for about SLICE_MS : a few samples of every item, or one sample of a part of them.
static int run_slice(BakeGpu* gpu, int ray_tracing)
{
    int pipeline = !gpu->probes ? PIPELINE_TEXELS : gpu->placed ? PIPELINE_PROBES : PIPELINE_PLACE_PROBES;
    int samples = gpu->placed ? gpu->samples : 1;
    double* rate = &gpu->rate[pipeline];

    // As many samples as the last ones' pace says, yet never many more at once than what's known to go well : a
    // card that doesn't answer for two seconds is reset.
    long long budget = *rate > 0.0 ? (long long)(*rate * SLICE_MS) : pipeline == PIPELINE_PLACE_PROBES ? FIRST_SLICE / 64 : FIRST_SLICE;
    budget = gpu->last_slice > 0 ? SDL_min(budget, gpu->last_slice * 4) : budget;
    budget = SDL_max(budget, 64);

    Constants constants = {
        .parameters_buffer = buffer_index(gpu->parameters_buffer),
        .lights_buffer = buffer_index(gpu->lights_buffer),
        .shading_buffer = buffer_index(gpu->shading_buffer),
        .triangles_buffer = buffer_index(gpu->triangles_buffer),
        .nodes_buffer = buffer_index(gpu->nodes_buffer),
        .items_buffer = buffer_index(gpu->items_buffer),
        .charts_buffer = buffer_index(gpu->charts_buffer),
        .surface_buffer = buffer_index(gpu->surface_buffer),
        .entries_buffer = buffer_index(gpu->entries_buffer),
        .sums_buffer = gpu_storage_index(gpu->sums_buffer),
        .first_item = (uint32_t)gpu->item,
        .item_count = (uint32_t)SDL_min(budget, (long long)(gpu->count - gpu->item)),
        .first_sample = (uint32_t)gpu->sample,
        .sample_count = 1,
        .batch_first = (uint32_t)gpu->first,
        .places_buffer = buffer_index(gpu->places_buffer)
    };

    if (gpu->item == 0 && budget >= gpu->count)
    {
        constants.sample_count = (uint32_t)SDL_min(budget / gpu->count, (long long)(samples - gpu->sample));
    }

    if (!gpu_begin_compute())
    {
        return 0;
    }

    gpu_buffer_barrier(gpu->sums_buffer, GPU_BUFFER_COMPUTE_WRITE);
    gpu_dispatch(gpu->pipelines[ray_tracing][pipeline], &constants, sizeof(constants), (int)(constants.item_count + 63) / 64, 1);
    float ms = gpu_end_compute();

    if (ms < 0.0f)
    {
        return 0;
    }

    gpu->last_slice = (long long)constants.item_count * constants.sample_count;
    *rate = (double)gpu->last_slice / SDL_max((double)ms, 0.05);

    gpu->item += (int)constants.item_count;

    if (gpu->item >= gpu->count)
    {
        gpu->item = 0;
        gpu->sample += (int)constants.sample_count;
    }

    if (gpu->sample >= samples)
    {
        gpu->sample = gpu->placed ? gpu->sample : 0;
        gpu->last_slice = gpu->placed ? gpu->last_slice : 0;
        gpu->running = !gpu->placed;
        gpu->placed = 1;
    }

    long long done = gpu->done_before + (gpu->placed ? (long long)gpu->sample * gpu->count + gpu->item : 0);
    SDL_SetAtomicInt(&gpu->work.done, (int)((double)done / (double)SDL_max(gpu->total, 1) * PROGRESS_STEPS));
    return 1;
}

void bake_gpu_update(BakeJob* job)
{
    BakeGpu* gpu = job->gpu;
    int request = gpu ? SDL_GetAtomicInt(&gpu->request) : REQUEST_NONE;

    if (request == REQUEST_NONE)
    {
        return;
    }

    int ray_tracing = job->device == BAKE_DEVICE_RAYTRACING;
    int succeeded = 0;

    if (!SDL_GetAtomicInt(&job->cancel))
    {
        if (request == REQUEST_SCENE)
        {
            succeeded = create_scene(gpu, ray_tracing);
        }
        else if ((gpu->running || open_batch(gpu)) && run_slice(gpu, ray_tracing))
        {
            if (gpu->running)
            {
                return; // more, next time
            }

            succeeded = gpu_read_buffer(gpu->sums_buffer, 0, gpu->sums, (size_t)gpu->count * (gpu->probes ? sizeof(ProbeSums) : sizeof(Gathered)));
        }
    }

    close_batch(gpu);
    gpu->succeeded = succeeded;
    SDL_SetAtomicInt(&gpu->request, REQUEST_NONE);
    SDL_SignalSemaphore(gpu->answered);
}

void bake_gpu_open(BakeJob* job, BakeDevice wanted)
{
    job->device = BAKE_DEVICE_CPU;

    if (wanted != BAKE_DEVICE_CPU && gpu_compute_supported())
    {
        job->device = wanted != BAKE_DEVICE_COMPUTE && gpu_raytracing_supported() ? BAKE_DEVICE_RAYTRACING : BAKE_DEVICE_COMPUTE;
        job->gpu = SDL_calloc(1, sizeof(BakeGpu));
        job->gpu->answered = SDL_CreateSemaphore(0);
        job->gpu->work.count = PROGRESS_STEPS;
    }
}

static void free_layout(BakeGpu* gpu)
{
    SDL_free((void*)gpu->lights.data);
    SDL_free((void*)gpu->shading.data);
    SDL_free((void*)gpu->triangles.data);
    SDL_free((void*)gpu->nodes.data);
    SDL_free((void*)gpu->places.data);
    SDL_free(gpu->positions);
    SDL_free(gpu->geometries);
    SDL_free(gpu->ray_places);
    gpu->lights.data = gpu->shading.data = gpu->triangles.data = gpu->nodes.data = gpu->places.data = NULL;
    gpu->positions = NULL;
    gpu->geometries = NULL;
    gpu->ray_places = NULL;
}

void bake_gpu_release(BakeJob* job)
{
    if (job->gpu)
    {
        for (int i = 0; i < PIPELINE_COUNT * 2; i++)
        {
            GpuPipeline* pipeline = job->gpu->pipelines[i / PIPELINE_COUNT][i % PIPELINE_COUNT];

            if (pipeline)
            {
                gpu_destroy_pipeline(pipeline);
            }
        }

        destroy_scene(job->gpu);
        free_layout(job->gpu);
        SDL_DestroySemaphore(job->gpu->answered);
        SDL_free(job->gpu);
        job->gpu = NULL;
    }
}

// --- On the bake's thread

static int ask(BakeJob* job, Request request)
{
    SDL_SetAtomicInt(&job->gpu->request, request);
    SDL_WaitSemaphore(job->gpu->answered);
    return job->gpu->succeeded;
}

static uint32_t pack_rgb10(V3 c)
{
    uint32_t r = (uint32_t)(SDL_clamp(c.x, 0.0f, 1.0f) * 1023.0f + 0.5f);
    uint32_t g = (uint32_t)(SDL_clamp(c.y, 0.0f, 1.0f) * 1023.0f + 0.5f);
    uint32_t b = (uint32_t)(SDL_clamp(c.z, 0.0f, 1.0f) * 1023.0f + 0.5f);
    return r | g << 10 | b << 20;
}

// Three 9-bit mantissas that share an exponent : light of any brightness, to half a percent.
static uint32_t pack_rgb9e5(V3 c)
{
    float r = SDL_clamp(c.x, 0.0f, 65408.0f), g = SDL_clamp(c.y, 0.0f, 65408.0f), b = SDL_clamp(c.z, 0.0f, 65408.0f);
    float brightest = SDL_max(r, SDL_max(g, b));

    if (brightest < 1e-7f)
    {
        return 0;
    }

    int exponent = SDL_max(-16, (int)SDL_floorf(SDL_logf(brightest) / SDL_logf(2.0f))) + 1;
    float scale = SDL_powf(2.0f, (float)(9 - exponent));

    if (brightest * scale + 0.5f >= 512.0f)
    {
        exponent++;
        scale *= 0.5f;
    }

    return (uint32_t)(r * scale + 0.5f) | (uint32_t)(g * scale + 0.5f) << 9 | (uint32_t)(b * scale + 0.5f) << 18 | (uint32_t)(exponent + 15) << 27;
}

static void copy_v3(float out[3], V3 v)
{
    out[0] = v.x;
    out[1] = v.y;
    out[2] = v.z;
}

static void* allocate(Span* span, size_t count, size_t size)
{
    span->size = SDL_max(count, 1) * size;
    span->data = SDL_calloc(SDL_max(count, 1), size);
    return (void*)span->data;
}

static void lay_out_parameters(BakeGpu* gpu, const Scene* scene, const ProbeTree* tree)
{
    const BakeSettings* settings = &scene->settings;
    Parameters* p = &gpu->parameters;

    for (int i = 0; i < 9; i++)
    {
        for (int c = 0; c < 3; c++)
        {
            p->sky[i][c] = settings->sky_sh[i][c] * settings->sky_intensity;
        }
    }

    if (scene->sun)
    {
        copy_v3(p->sun, normalize(v3(-scene->sun->direction[0], -scene->sun->direction[1], -scene->sun->direction[2])));
        p->sun[3] = SDL_tanf(SDL_max(scene->sun->angular_radius, 0.0f));
        p->has_sun = 1;
    }

    p->light_count = (uint32_t)scene->light_count;
    p->bounces = (uint32_t)settings->bounces;
    p->aa_samples = (uint32_t)settings->aa_samples;
    p->has_triangles = scene->triangle_count > 0;
    p->triangle_count = (uint32_t)gpu->triangle_count;
    p->probe_margin = tree->spacing * 0.05f;
    p->probe_reach = tree->spacing * VIRTUAL_OFFSET;
    p->probe_offset_validity = OFFSET_VALIDITY;
    p->probe_rays = (float)settings->probe_rays;
}

static int lay_out_lights(BakeGpu* gpu, const Scene* scene)
{
    GpuLight* out = allocate(&gpu->lights, (size_t)scene->light_count, sizeof(GpuLight));

    for (int i = 0; i < scene->light_count && out; i++)
    {
        const BakeLight* light = &scene->lights[i];
        V3 direction = v3(light->direction[0], light->direction[1], light->direction[2]);
        float outer = SDL_clamp(light->spot_angle, 1.0f, 179.0f) * 0.5f * PI_F / 180.0f;
        float inner = outer * (1.0f - SDL_clamp(light->spot_softness, 0.0f, 1.0f));
        SDL_memcpy(out[i].position, light->position, sizeof(out[i].position));
        SDL_memcpy(out[i].color, light->color, sizeof(out[i].color));
        copy_v3(out[i].direction, normalize(light->type == BAKE_LIGHT_DIRECTIONAL ? mul(direction, -1.0f) : direction));
        out[i].type = (uint32_t)light->type;
        out[i].range = light->range;
        out[i].clearance = scene->light_clearance[i];
        out[i].cos_outer = SDL_cosf(outer);
        out[i].cos_inner = SDL_max(SDL_cosf(inner), out[i].cos_outer + 1e-4f);
        out[i].baked = light->baked != 0;
    }

    return out != NULL;
}

// A child as its parent has it : leaves have no node of their own.
static GpuChild lay_out_child(const Node* nodes, const int* indices, int index, int first_leaf)
{
    const Node* node = &nodes[index];
    GpuChild child;
    SDL_zero(child);
    SDL_memcpy(child.min, node->min, sizeof(child.min));
    SDL_memcpy(child.max, node->max, sizeof(child.max));
    child.child = node->count > 0 ? LEAF | (uint32_t)(node->count - 1) << 29 | (uint32_t)(node->first + first_leaf) : (uint32_t)indices[index];
    return child;
}

static int inner_count(const Scene* tree)
{
    int count = 0;

    for (int i = 0; i < tree->node_count; i++)
    {
        count += tree->nodes[i].count == 0;
    }

    return tree->node_count > 0 ? SDL_max(1, count) : 0;
}

// A tree's nodes, from `first_node` (its root), whose leaves count from `first_leaf`.
static int lay_out_tree(GpuNode* nodes, const Scene* tree, int first_node, int first_leaf)
{
    int* indices = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, tree->node_count));
    int next = first_node;

    if (!indices)
    {
        return 0;
    }

    for (int i = 0; i < tree->node_count; i++)
    {
        indices[i] = tree->nodes[i].count > 0 ? -1 : next++;
    }

    // A handful of triangles, a single leaf : both children of a root that has to be there.
    if (next == first_node && tree->node_count > 0)
    {
        nodes[first_node].children[0] = nodes[first_node].children[1] = lay_out_child(tree->nodes, indices, 0, first_leaf);
    }

    for (int i = 0; i < tree->node_count; i++)
    {
        if (indices[i] >= 0)
        {
            nodes[indices[i]].children[0] = lay_out_child(tree->nodes, indices, tree->nodes[i].first, first_leaf);
            nodes[indices[i]].children[1] = lay_out_child(tree->nodes, indices, tree->nodes[i].first + 1, first_leaf);
        }
    }

    SDL_free(indices);
    return 1;
}

// The scene's own triangles, then the crowds'.
static const Scene* scene_part(const Scene* scene, int part)
{
    return part == 0 ? scene : &scene->crowds[part - 1];
}

// For the emulation : one buffer with every tree, the scene's own first, then the places', then the crowds'.
static int lay_out_trees(BakeGpu* gpu, const Scene* scene)
{
    int node_count = inner_count(scene);
    gpu->parameters.places_root = scene->place_count > 0 ? (uint32_t)node_count : NONE;
    int first_node = node_count + (scene->place_tree ? inner_count(scene->place_tree) : 0);
    node_count = first_node;

    for (int c = 0; c < scene->crowd_count; c++)
    {
        node_count += inner_count(&scene->crowds[c]);
    }

    GpuNode* nodes = allocate(&gpu->nodes, (size_t)node_count, sizeof(GpuNode));
    GpuTriangle* triangles = allocate(&gpu->triangles, (size_t)gpu->triangle_count, sizeof(GpuTriangle));
    uint32_t* roots = SDL_calloc((size_t)scene->crowd_count + 1, sizeof(uint32_t));
    GpuPlace* places = (GpuPlace*)gpu->places.data;
    int laid_out = nodes && triangles && roots;
    int first_triangle = 0;

    for (int part = 0; part <= scene->crowd_count && laid_out; part++)
    {
        const Scene* source = scene_part(scene, part);
        roots[part] = part == 0 ? 0 : (uint32_t)first_node;
        laid_out = lay_out_tree(nodes, source, (int)roots[part], first_triangle);
        first_node += part == 0 ? 0 : inner_count(source);

        for (int i = 0; i < source->triangle_count; i++)
        {
            GpuTriangle* out = &triangles[first_triangle++];
            copy_v3(out->v0, source->triangles[i].v0);
            copy_v3(out->e1, source->triangles[i].e1);
            copy_v3(out->e2, source->triangles[i].e2);
            out->occludes = source->triangles[i].occludes != 0;
        }
    }

    for (int i = 0; i < scene->place_count && laid_out; i++)
    {
        places[i].root = roots[scene->places[i].crowd + 1];
    }

    if (laid_out && scene->place_count > 0)
    {
        laid_out = lay_out_tree(nodes, scene->place_tree, (int)gpu->parameters.places_root, gpu->triangle_count);
    }

    SDL_free(roots);
    return laid_out;
}

// For the hardware : where the lists of triangles are. A hit's InstanceID is twice its place, 0 for the scene's own, and
// one more for what doesn't occlude.
static int lay_out_ray_places(BakeGpu* gpu, const Scene* scene, int (*firsts)[2])
{
    static const float identity[12] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
    GpuPlace* places = (GpuPlace*)gpu->places.data;
    gpu->geometry_count = (scene->crowd_count + 1) * 2;
    gpu->geometries = SDL_calloc((size_t)gpu->geometry_count, sizeof(GpuRayTriangles));
    gpu->ray_places = SDL_calloc(((size_t)scene->place_count + 1) * 2, sizeof(GpuRayPlace));
    gpu->ray_place_count = 0;
    gpu->parameters.others = (uint32_t)firsts[0][1];

    if (!gpu->geometries || !gpu->ray_places)
    {
        return 0;
    }

    for (int part = 0; part <= scene->crowd_count; part++)
    {
        int end = firsts[part][0] + scene_part(scene, part)->triangle_count;
        gpu->geometries[part * 2] = (GpuRayTriangles){ gpu->positions + (size_t)firsts[part][0] * 9, firsts[part][1] - firsts[part][0] };
        gpu->geometries[part * 2 + 1] = (GpuRayTriangles){ gpu->positions + (size_t)firsts[part][1] * 9, end - firsts[part][1] };
    }

    for (int i = -1; i < scene->place_count; i++)
    {
        int part = i < 0 ? 0 : scene->places[i].crowd + 1;

        if (i >= 0)
        {
            places[i].occluders = (uint32_t)firsts[part][0];
            places[i].others = (uint32_t)firsts[part][1];
        }

        for (int k = 0; k < 2; k++)
        {
            if (gpu->geometries[part * 2 + k].triangle_count > 0 || i < 0)
            {
                GpuRayPlace* place = &gpu->ray_places[gpu->ray_place_count++];
                SDL_memcpy(place->transform, i < 0 ? identity : scene->places[i].to_world, sizeof(place->transform));
                place->geometry = part * 2 + k;
                place->id = (uint32_t)(i + 1) * 2u + (uint32_t)k;
                place->mask = k == 0 ? MASK_OCCLUDERS : MASK_OTHERS;
            }
        }
    }

    return 1;
}

static int create_pipelines(BakeJob* job, int ray_tracing)
{
    static const char* const names[PIPELINE_COUNT][2] = {
        { "lm_texels_cs", "lm_texels_rt_cs" }, { "lm_place_probes_cs", "lm_place_probes_rt_cs" }, { "lm_probes_cs", "lm_probes_rt_cs" }
    };

    for (int i = 0; i < PIPELINE_COUNT; i++)
    {
        GpuPipeline** pipeline = &job->gpu->pipelines[ray_tracing][i];

        if (!*pipeline && !SDL_GetAtomicInt(&job->cancel))
        {
            *pipeline = gpu_create_compute_pipeline(names[i][ray_tracing]);
        }

        if (!*pipeline)
        {
            return 0;
        }
    }

    return 1;
}

// Each triangle's shading, and for the hardware its corners. The emulation has them in their trees' order ; the hardware,
// in two lists per part of the scene, those that occlude first : `firsts`.
static int lay_out_triangles(BakeGpu* gpu, const Scene* scene, int ray_tracing, int (*firsts)[2])
{
    GpuShading* shading = allocate(&gpu->shading, (size_t)gpu->triangle_count, sizeof(GpuShading));
    gpu->positions = ray_tracing ? SDL_malloc(sizeof(float) * 9 * (size_t)SDL_max(1, gpu->triangle_count)) : NULL;
    int first = 0;

    if (!shading || (ray_tracing && !gpu->positions))
    {
        return 0;
    }

    for (int part = 0; part <= scene->crowd_count; part++)
    {
        const Scene* source = scene_part(scene, part);
        int occluder_count = 0;

        for (int i = 0; i < source->triangle_count; i++)
        {
            occluder_count += source->triangles[i].occludes != 0;
        }

        firsts[part][0] = first;
        firsts[part][1] = first + occluder_count;
        int next[2] = { firsts[part][0], firsts[part][1] };

        for (int i = 0; i < source->triangle_count; i++)
        {
            const Triangle* t = &source->triangles[i];
            int index = ray_tracing ? next[t->occludes == 0]++ : first + i;
            copy_v3(shading[index].normal, t->normal);
            shading[index].emissive = pack_rgb9e5(t->emissive);
            shading[index].see_through = t->see_through;

            for (int k = 0; k < 3; k++)
            {
                shading[index].albedo[k] = pack_rgb10(t->albedo[k]);
            }

            if (ray_tracing)
            {
                float* p = &gpu->positions[(size_t)index * 9];
                copy_v3(p, t->v0);
                copy_v3(p + 3, add(t->v0, t->e1));
                copy_v3(p + 6, add(t->v0, t->e2));
            }
        }

        first += source->triangle_count;
    }

    return 1;
}

static int lay_out_scene(BakeGpu* gpu, const Scene* scene, int ray_tracing)
{
    GpuPlace* places = allocate(&gpu->places, (size_t)scene->place_count, sizeof(GpuPlace));
    int (*firsts)[2] = SDL_calloc((size_t)scene->crowd_count + 1, sizeof(*firsts));

    for (int i = 0; i < scene->place_count && places; i++)
    {
        const Place* place = &scene->places[i];
        SDL_memcpy(places[i].to_local, place->to_local, sizeof(places[i].to_local));
        SDL_memcpy(places[i].normals0, &place->normals[0], sizeof(places[i].normals0));
        SDL_memcpy(places[i].normals1, &place->normals[3], sizeof(places[i].normals1));
        SDL_memcpy(places[i].normals2, &place->normals[6], sizeof(places[i].normals2));
    }

    int laid_out = places && firsts && lay_out_lights(gpu, scene) && lay_out_triangles(gpu, scene, ray_tracing, firsts) &&
        (ray_tracing ? lay_out_ray_places(gpu, scene, firsts) : lay_out_trees(gpu, scene));

    SDL_free(firsts);
    return laid_out;
}

// The scene as the job's device wants it, and there.
static int prepare_scene(BakeJob* job)
{
    BakeGpu* gpu = job->gpu;
    const Scene* scene = &job->scene;
    int ray_tracing = job->device == BAKE_DEVICE_RAYTRACING;

    if (gpu->scene_device == (int)job->device)
    {
        return 1;
    }

    if (!create_pipelines(job, ray_tracing))
    {
        return 0;
    }

    free_layout(gpu);
    SDL_zero(gpu->parameters);
    gpu->scene_device = BAKE_DEVICE_AUTO;
    gpu->triangle_count = 0;

    for (int part = 0; part <= scene->crowd_count; part++)
    {
        gpu->triangle_count += scene_part(scene, part)->triangle_count;
    }

    if (!lay_out_scene(gpu, scene, ray_tracing))
    {
        printf("Not enough memory to bake with the graphics card.\n");
        return 0;
    }

    lay_out_parameters(gpu, scene, &job->tree);

    if (!ask(job, REQUEST_SCENE))
    {
        return 0;
    }

    gpu->scene_device = (int)job->device;
    free_layout(gpu); // the card has it
    return 1;
}

// The texels of a batch, and what their samples need of the charts : offsets count from the batch's own.
static int lay_out_texels(BakeJob* job)
{
    BakeGpu* gpu = job->gpu;
    const Texel* texels = &job->texels[gpu->first];
    int first_chart = texels[0].chart;
    int chart_count = texels[gpu->count - 1].chart - first_chart + 1;
    int first_entry = texels[0].first;
    int last_entry = first_entry;
    int first_triangle = job->surface_entries[first_entry];
    int last_triangle = first_triangle;

    // The same lists may come back, for each of a crowd.
    for (int i = 0; i < gpu->count; i++)
    {
        first_entry = SDL_min(first_entry, texels[i].first);
        last_entry = SDL_max(last_entry, texels[i].first + texels[i].count - 1);
    }

    GpuTexel* items = allocate(&gpu->items, (size_t)gpu->count, sizeof(GpuTexel));
    V3* charts = allocate(&gpu->charts, (size_t)chart_count * 4, sizeof(V3));
    uint32_t* entries = allocate(&gpu->entries, (size_t)(last_entry - first_entry + 1), sizeof(uint32_t));

    if (!items || !charts || !entries)
    {
        return 0;
    }

    // Lists have gaps, past what large ones were cut down to : only what texels point at counts.
    for (int i = 0; i < gpu->count; i++)
    {
        for (int k = 0; k < texels[i].count; k++)
        {
            int triangle = job->surface_entries[texels[i].first + k];
            first_triangle = SDL_min(first_triangle, triangle);
            last_triangle = SDL_max(last_triangle, triangle);
        }
    }

    for (int i = 0; i < gpu->count; i++)
    {
        const Texel* texel = &texels[i];
        texel_footprint(&job->surface_charts[texel->chart], texel, items[i].lo, items[i].hi);
        items[i].chart = (uint32_t)(texel->chart - first_chart);
        items[i].first = (uint32_t)(texel->first - first_entry);
        items[i].count = (uint32_t)texel->count;
        items[i].size = texel->size;

        for (int k = 0; k < texel->count; k++)
        {
            entries[items[i].first + (uint32_t)k] = (uint32_t)(job->surface_entries[texel->first + k] - first_triangle);
        }
    }

    for (int c = 0; c < chart_count; c++)
    {
        const SurfaceChart* chart = &job->surface_charts[first_chart + c];
        charts[c * 4] = chart->origin;
        charts[c * 4 + 1] = chart->axes[0];
        charts[c * 4 + 2] = chart->axes[1];
        charts[c * 4 + 3] = chart->axes[2];
    }

    gpu->surface.data = &job->surface_triangles[first_triangle];
    gpu->surface.size = (size_t)(last_triangle - first_triangle + 1) * sizeof(SurfaceTriangle);
    return 1;
}

static int lay_out_probes(BakeJob* job)
{
    BakeGpu* gpu = job->gpu;
    GpuProbe* items = allocate(&gpu->items, (size_t)gpu->count, sizeof(GpuProbe));

    for (int i = 0; i < gpu->count && items; i++)
    {
        copy_v3(items[i].position, probe_position(&job->tree, &job->tree.nodes[job->tree.to_bake[gpu->first + i]]));
    }

    return items != NULL;
}

static void resolve_batch(BakeJob* job)
{
    BakeGpu* gpu = job->gpu;

    for (int i = 0; i < gpu->count && !gpu->probes; i++)
    {
        resolve_texel(job, gpu->first + i, &((const Gathered*)gpu->sums)[i]);
    }

    for (int i = 0; i < gpu->count && gpu->probes; i++)
    {
        const ProbeSums* sums = &((const ProbeSums*)gpu->sums)[i];
        float weight = 4.0f * PI_F / (float)gpu->samples;
        float coefficients[4][4];

        for (int k = 0; k < 16; k++)
        {
            coefficients[k / 4][k % 4] = sums->sums[k / 4][k % 4] * weight;
        }

        if (sums->validity > 0.0f)
        {
            resolve_probe(&job->tree.nodes[job->tree.to_bake[gpu->first + i]], coefficients, sums->sun, sums->validity);
        }
    }
}

// All the texels, or all the probes, batch after batch.
static int run_batches(BakeJob* job, int probes, int count, int samples, const char* stage, float base, float span)
{
    BakeGpu* gpu = job->gpu;

    if (count == 0)
    {
        return 1;
    }

    SDL_SetAtomicInt(&gpu->work.done, 0);
    job->stage = stage;
    job->stage_base = base;
    job->stage_span = span;
    job->work = &gpu->work;
    gpu->probes = probes;
    gpu->samples = samples;
    gpu->total = (long long)count * samples;
    gpu->sums = SDL_malloc((size_t)SDL_min(count, MAX_BATCH) * (probes ? sizeof(ProbeSums) : sizeof(Gathered)));

    Uint64 start = SDL_GetTicks();
    int succeeded = gpu->sums && prepare_scene(job);

    for (int first = 0; first < count && succeeded; first += MAX_BATCH)
    {
        gpu->first = first;
        gpu->count = SDL_min(count - first, MAX_BATCH);
        gpu->done_before = (long long)first * samples;
        succeeded = (probes ? lay_out_probes(job) : lay_out_texels(job)) && ask(job, REQUEST_BATCH);

        if (succeeded)
        {
            resolve_batch(job);
        }

        SDL_free((void*)gpu->items.data);
        SDL_free((void*)gpu->charts.data);
        SDL_free((void*)gpu->entries.data);
        gpu->items.data = gpu->charts.data = gpu->entries.data = NULL;
    }

    job->work = NULL;
    SDL_free(gpu->sums);
    gpu->sums = NULL;

    DEBUG_LOG("[bake] %s on the graphics card (%s) : %d, %d samples each, %.2f s%s\n", stage, job->device == BAKE_DEVICE_RAYTRACING ? "ray tracing" : "emulated",
        count, samples, (double)(SDL_GetTicks() - start) / 1000.0, succeeded ? "" : " : failed");

    return succeeded;
}

int bake_gpu_texels(BakeJob* job, float base, float span)
{
    return run_batches(job, 0, job->texel_count, job->scene.settings.samples, "Lightmaps", base, span);
}

int bake_gpu_probes(BakeJob* job, float base, float span)
{
    return run_batches(job, 1, job->tree.bake_count, job->scene.settings.probe_rays, "Probes", base, span);
}
