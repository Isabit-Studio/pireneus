// The GPU's part of an impostor's bake (shaders in impostor.slang) : each view is drawn several times larger than it will
// be, into targets of its own, then reduced into its place in the grid. All of them go to the CPU at the end, at once.

#include "impostor/impostor_bake.h"

#include <SDL3/SDL.h>

#include "renderer/render3d/render3d_internal.h"

#define TARGET_COUNT 4
#define GRID_COUNT 5               // the same, and what's emissive
#define MAX_VIEW_SIZE 2048         // while it's drawn
#define TRIANGLES_PER_FRAME 12000000 // for the GPU to have time for the rest : the system stops what takes seconds
#define VIEWS_PER_FRAME 16

static GpuPipeline* capture_pipeline;
static GpuPipeline* store_pipeline;
static GpuPipeline* store_emissive_pipeline;

static ImpostorSource source;
static float bounds[6];
static int active;
static int next_view;
static int reduction;              // texels of a view as it's drawn, for one in the grid, across
static int emissive;               // whether anything is
static Texture* view_targets[TARGET_COUNT]; // what CaptureOutput says
static Texture* view_depth;
static Texture* grid[GRID_COUNT];  // color, geometry, surface, light, emissive

static int create_pipelines(void)
{
    if (store_emissive_pipeline)
    {
        return 1;
    }

    GpuPipelineDesc desc;
    SDL_zero(desc);
    desc.vertex_shader = "ip_capture_vs";
    desc.fragment_shader = "ip_capture_ps";
    desc.color_count = TARGET_COUNT;
    desc.depth_format = GPU_FORMAT_D32;
    desc.depth_test = 1;
    desc.depth_write = 1;

    for (int i = 0; i < TARGET_COUNT; i++)
    {
        desc.color_formats[i] = GPU_FORMAT_RGBA16F;
    }

    capture_pipeline = gpu_create_pipeline(&desc);

    desc.vertex_shader = "r3_screen_vs";
    desc.fragment_shader = "ip_store_ps";
    desc.depth_format = GPU_FORMAT_NONE;
    desc.depth_test = 0;
    desc.depth_write = 0;
    store_pipeline = gpu_create_pipeline(&desc);
    store_emissive_pipeline = r3_screen_pipeline("ip_store_emissive_ps", GPU_FORMAT_RGBA16F, GPU_BLEND_NONE);

    return capture_pipeline && store_pipeline && store_emissive_pipeline;
}

static void destroy_targets(void)
{
    for (int i = 0; i < TARGET_COUNT; i++)
    {
        r3_destroy_target(&view_targets[i]);
    }

    for (int i = 0; i < GRID_COUNT; i++)
    {
        r3_destroy_target(&grid[i]);
    }

    r3_destroy_target(&view_depth);
}

int impostor_capture_start(const ImpostorSource* new_source)
{
    const ImpostorSettings* settings = &new_source->settings;
    impostor_capture_cancel();

    if (settings->frames < IMPOSTOR_MIN_FRAMES || settings->frames > IMPOSTOR_MAX_FRAMES || settings->frame_size < IMPOSTOR_MIN_FRAME_SIZE ||
        settings->frame_size > IMPOSTOR_MAX_FRAME_SIZE || (settings->frame_size & (settings->frame_size - 1)) != 0 || !create_pipelines())
    {
        return 0;
    }

    source = *new_source;
    next_view = 0;
    emissive = 0;
    reduction = SDL_clamp(MAX_VIEW_SIZE / settings->frame_size, 1, 4);

    int view_size = settings->frame_size * reduction;
    int grid_size = settings->frames * settings->frame_size;
    int ok = 1;

    for (int i = 0; i < TARGET_COUNT; i++)
    {
        view_targets[i] = r3_create_target(view_size, view_size, GPU_FORMAT_RGBA16F, GPU_USAGE_RENDER_TARGET);
        ok &= view_targets[i] != NULL;
    }

    for (int i = 0; i < GRID_COUNT; i++)
    {
        grid[i] = r3_create_target(grid_size, grid_size, GPU_FORMAT_RGBA16F, GPU_USAGE_RENDER_TARGET);
        ok &= grid[i] != NULL;
    }

    view_depth = r3_create_target(view_size, view_size, GPU_FORMAT_D32, GPU_USAGE_DEPTH_TARGET);
    active = 1;

    if (!ok || !view_depth)
    {
        impostor_capture_cancel();
        return 0;
    }

    return 1;
}

// The box around what's drawn, and if it wasn't given, a sphere.
static int measure(void)
{
    bounds[0] = bounds[1] = bounds[2] = 1e30f;
    bounds[3] = bounds[4] = bounds[5] = -1e30f;

    for (int i = 0; i < r3.draw_count; i++)
    {
        const R3Draw* draw = &r3.draws[i];

        for (int axis = 0; axis < 3 && draw->radius >= 0.0f; axis++)
        {
            bounds[axis] = SDL_min(bounds[axis], draw->center[axis] - draw->extent[axis]);
            bounds[axis + 3] = SDL_max(bounds[axis + 3], draw->center[axis] + draw->extent[axis]);
        }

        const float* light = r3.instances[i].emissive;
        emissive |= light[0] > 0.0f || light[1] > 0.0f || light[2] > 0.0f;
    }

    if (bounds[0] > bounds[3])
    {
        return 0;
    }

    if (source.radius > 0.0f)
    {
        return 1;
    }

    for (int axis = 0; axis < 3; axis++)
    {
        source.center[axis] = (bounds[axis] + bounds[axis + 3]) * 0.5f;
    }

    // Up to the farthest corner of each part's own box : much closer than the whole box's, when there are many.
    for (int i = 0; i < r3.draw_count; i++)
    {
        const R3Draw* draw = &r3.draws[i];
        float squared = 0.0f;

        for (int axis = 0; axis < 3; axis++)
        {
            float away = SDL_fabsf(draw->center[axis] - source.center[axis]) + draw->extent[axis];
            squared += away * away;
        }

        source.radius = draw->radius >= 0.0f ? SDL_max(source.radius, SDL_sqrtf(squared)) : source.radius;
    }

    return source.radius > 0.0f;
}

static void draw_view(R3PassConstants* constants, int view)
{
    const ImpostorSettings* settings = &source.settings;
    int x = view % settings->frames;
    int y = view / settings->frames;
    float right[3];
    float up[3];

    SDL_memcpy(constants->params, source.center, sizeof(source.center));
    constants->params[3] = source.radius;
    impostor_view(settings->frames, settings->from_above, x, y, constants->params2, right, up);

    GpuPassDesc pass;
    SDL_zero(pass);
    pass.color_count = TARGET_COUNT;
    pass.depth = view_depth;
    pass.depth_load = GPU_LOAD_CLEAR;
    pass.depth_clear = 1.0f;

    for (int i = 0; i < TARGET_COUNT; i++)
    {
        pass.colors[i].texture = view_targets[i];
        pass.colors[i].load = GPU_LOAD_CLEAR;
    }

    pass.colors[1].clear[2] = -2.0f; // CAPTURE_EMPTY
    gpu_begin_pass(&pass);
    gpu_bind_pipeline(capture_pipeline);

    for (int i = 0; i < r3.draw_count; i++)
    {
        constants->ids[3] = (uint32_t)i;
        gpu_push_constants(constants, sizeof(*constants));
        gpu_draw_indexed(r3.draws[i].mesh, r3.draws[i].first_index, r3.draws[i].index_count);
    }

    gpu_end_pass();

    // Into its place.
    SDL_zero(pass);
    pass.color_count = TARGET_COUNT;

    for (int i = 0; i < TARGET_COUNT; i++)
    {
        constants->inputs[i] = gpu_texture_index(view_targets[i]);
        pass.colors[i].texture = grid[i];
        pass.colors[i].load = view == 0 ? GPU_LOAD_CLEAR : GPU_LOAD_KEEP;
    }

    constants->params[0] = (float)reduction;
    constants->params[1] = (float)(x * settings->frame_size);
    constants->params[2] = (float)(y * settings->frame_size);
    gpu_begin_pass(&pass);
    gpu_set_viewport(x * settings->frame_size, y * settings->frame_size, settings->frame_size, settings->frame_size);
    gpu_bind_pipeline(store_pipeline);
    gpu_push_constants(constants, sizeof(*constants));
    gpu_draw(3);
    gpu_end_pass();

    if (!emissive)
    {
        return;
    }

    pass.color_count = 1;
    pass.colors[0].texture = grid[4];
    gpu_begin_pass(&pass);
    gpu_set_viewport(x * settings->frame_size, y * settings->frame_size, settings->frame_size, settings->frame_size);
    gpu_bind_pipeline(store_emissive_pipeline);
    gpu_push_constants(constants, sizeof(*constants));
    gpu_draw(3);
    gpu_end_pass();
}

int impostor_capture_render(void)
{
    int view_count = source.settings.frames * source.settings.frames;

    if (!active || (next_view == 0 && !measure()))
    {
        next_view = -1; // nothing to see : finish() says so
        return 1;
    }

    GpuFrameAllocation memory = gpu_frame_alloc(sizeof(R3Instance) * (size_t)SDL_max(1, r3.draw_count));

    if (!memory.mapped)
    {
        return 0; // the next frame has room
    }

    SDL_memcpy(memory.mapped, r3.instances, sizeof(R3Instance) * (size_t)r3.draw_count);

    R3PassConstants constants;
    SDL_zero(constants);
    constants.ids[0] = memory.buffer_index;
    constants.ids[2] = memory.offset;

    Sint64 triangles = 0;

    for (int i = 0; i < r3.draw_count; i++)
    {
        triangles += r3.draws[i].index_count / 3;
    }

    int views = (int)SDL_clamp(TRIANGLES_PER_FRAME / SDL_max(1, triangles), 1, VIEWS_PER_FRAME);

    for (int i = 0; i < views && next_view < view_count; i++)
    {
        draw_view(&constants, next_view++);
    }

    return next_view == view_count;
}

float impostor_capture_progress(void)
{
    return active ? (float)SDL_max(0, next_view) / (float)(source.settings.frames * source.settings.frames) : 0.0f;
}

void* impostor_capture_finish(size_t* out_size)
{
    size_t width = (size_t)source.settings.frames * (size_t)source.settings.frame_size;
    size_t size = width * width * 4 * sizeof(uint16_t);
    uint16_t* images[GRID_COUNT] = { NULL };
    void* file = NULL;
    int ok = active && next_view == source.settings.frames * source.settings.frames;
    *out_size = 0;

    for (int i = 0; ok && i < GRID_COUNT; i++)
    {
        if ((i == 3 && source.light == 0) || (i == 4 && !emissive))
        {
            continue;
        }

        images[i] = SDL_malloc(size);
        ok = images[i] && gpu_read_texture(grid[i], images[i], size);
    }

    impostor_capture_cancel();

    if (ok)
    {
        ImpostorImages captured = { images[0], images[1], images[2], images[4], images[3] };
        file = impostor_build(&source, bounds, &captured, out_size);
    }

    for (int i = 0; i < GRID_COUNT; i++)
    {
        SDL_free(images[i]);
    }

    return file;
}

void impostor_capture_cancel(void)
{
    if (active)
    {
        wait_renderer_idle();
        destroy_targets();
        active = 0;
    }
}

void impostor_capture_shutdown(void)
{
    impostor_capture_cancel();

    GpuPipeline** pipelines[3] = { &capture_pipeline, &store_pipeline, &store_emissive_pipeline };

    for (int i = 0; i < 3; i++)
    {
        if (*pipelines[i])
        {
            gpu_destroy_pipeline(*pipelines[i]);
            *pipelines[i] = NULL;
        }
    }
}
