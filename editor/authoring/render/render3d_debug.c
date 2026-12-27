// The debug tools' overlay (render3d_set_debug(), shaders in debug_overlay.slang) : probes and boxes, drawn
// over the tone-mapped image. The debug views themselves are the pipelines' : each has a second shading
// pipeline for them (debug_view.slang).

#include "render/render3d_debug.h"

#include "renderer/render3d/render3d_internal.h"

#include <SDL3/SDL.h>

// Mirrors OVERLAY_* in debug_overlay.slang.
enum
{
    OVERLAY_BAKED,
    OVERLAY_REALTIME,
    OVERLAY_REFLECTION
};

#define SPHERE_VERTICES 6
#define BOX_VERTICES 72
#define POINT_SIZE 16

static GpuPipeline* probe_pipeline;
static GpuPipeline* box_pipeline;
static Texture* overlay_depth; // the spheres among themselves ; only there once something is shown

static int create(void)
{
    GpuPipelineDesc desc;
    SDL_zero(desc);
    desc.vertex_shader = "dbg_probe_vs";
    desc.fragment_shader = "dbg_probe_ps";
    desc.color_formats[0] = GPU_FORMAT_RGBA8;
    desc.color_count = 1;
    desc.depth_format = GPU_FORMAT_D32;
    desc.depth_test = 1;
    desc.depth_write = 1;
    probe_pipeline = gpu_create_pipeline(&desc);

    desc.vertex_shader = "dbg_box_vs";
    desc.fragment_shader = "dbg_box_ps";
    box_pipeline = gpu_create_pipeline(&desc);

    return probe_pipeline && box_pipeline;
}

static void destroy(void)
{
    if (probe_pipeline)
    {
        gpu_destroy_pipeline(probe_pipeline);
    }

    if (box_pipeline)
    {
        gpu_destroy_pipeline(box_pipeline);
    }

    probe_pipeline = box_pipeline = NULL;
}

static void destroy_targets(void)
{
    r3_destroy_target(&overlay_depth);
}

static int prepare(void)
{
    const Render3DDebug* debug = &r3.debug;

    if (debug->probe_shading == RENDER3D_PROBES_HIDDEN && !debug->show_bricks && !debug->show_realtime_probes && !debug->show_reflection_probes)
    {
        return 0;
    }

    if (!overlay_depth)
    {
        overlay_depth = r3_create_target(r3.width, r3.height, GPU_FORMAT_D32, GPU_USAGE_DEPTH_TARGET);
    }

    return overlay_depth != NULL;
}

static void draw_overlay(R3PassConstants* constants, GpuPipeline* pipeline, int kind, int count, int vertices)
{
    if (count <= 0)
    {
        return;
    }

    constants->inputs[0] = (uint32_t)kind;
    gpu_bind_pipeline(pipeline);
    gpu_push_constants(constants, sizeof(*constants));
    gpu_draw(count * vertices);
}

static void draw(R3PassConstants* constants, Texture* target, float exposure, const R3Frame* frame)
{
    const Render3DDebug* debug = &r3.debug;
    int baked = debug->probe_points && frame->probe_origin[3] > 0.0f;
    int realtime = frame->gi_origin[3] > 0.0f;

    GpuPassDesc pass;
    SDL_zero(pass);
    pass.colors[0].texture = target;
    pass.colors[0].load = GPU_LOAD_KEEP;
    pass.color_count = 1;
    pass.depth = overlay_depth;
    pass.depth_load = GPU_LOAD_CLEAR;
    pass.depth_clear = 1.0f;

    SDL_zero(constants->inputs);
    SDL_zero(constants->params);
    SDL_zero(constants->params2);
    constants->inputs[1] = baked ? gpu_buffer_index(debug->probe_points) : 0;
    constants->inputs[2] = gpu_texture_index(r3.scene_depth);
    constants->inputs[3] = (uint32_t)debug->probe_shading;
    constants->params[0] = debug->probe_size;
    constants->params[1] = debug->distance;
    constants->params[2] = exposure;
    constants->params[3] = (float)r3.look.tonemapper;
    constants->params2[0] = (float)(debug->probe_count * POINT_SIZE);

    gpu_begin_pass(&pass);

    if (baked && debug->probe_shading != RENDER3D_PROBES_HIDDEN)
    {
        draw_overlay(constants, probe_pipeline, OVERLAY_BAKED, debug->probe_count, SPHERE_VERTICES);
    }

    if (baked && debug->show_bricks)
    {
        draw_overlay(constants, box_pipeline, OVERLAY_BAKED, debug->brick_count, BOX_VERTICES);
    }

    if (realtime && debug->show_realtime_probes)
    {
        draw_overlay(constants, probe_pipeline, OVERLAY_REALTIME, (int)(frame->gi_grid[0] * frame->gi_grid[1] * frame->gi_grid[2]), SPHERE_VERTICES);
    }

    if (debug->show_reflection_probes)
    {
        draw_overlay(constants, probe_pipeline, OVERLAY_REFLECTION, (int)frame->reflection_probes[0], SPHERE_VERTICES);
        draw_overlay(constants, box_pipeline, OVERLAY_REFLECTION, (int)frame->reflection_probes[0], BOX_VERTICES);
    }

    gpu_end_pass();
}

void render3d_debug_enable(void)
{
    static const R3DebugHooks hooks = { create, destroy, destroy_targets, prepare, draw };
    r3_debug_hooks = &hooks;
    render3d_default_debug(&r3.debug);
}

void render3d_default_debug(Render3DDebug* out_debug)
{
    SDL_zerop(out_debug);
    out_debug->lightmap_density = 8.0f;
    out_debug->probe_size = 0.08f;
    out_debug->distance = 40.0f;
}

void render3d_set_debug(const Render3DDebug* debug)
{
    if (debug)
    {
        r3.debug = *debug;
    }
    else
    {
        render3d_default_debug(&r3.debug);
    }
}
