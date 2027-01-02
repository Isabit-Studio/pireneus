// The backend dispatcher : picks the rendering backend once, on the first create_renderer(), then
// forwards every renderer.h and gpu.h call to it. Checks shared by all backends live here too.

#include "renderer/renderer.h"
#include "renderer/renderer_backend.h"
#include "renderer/gpu.h"
#ifndef PIRENEUS_UWP
#include "renderer/vulkan/vulkan_renderer.h"
#endif
#ifdef _WIN32
#include "renderer/dx12/dx12_renderer.h"
#endif
#ifdef __APPLE__
#include "renderer/metal/metal_renderer.h"
#endif

#include <SDL3/SDL.h>
#include <stdio.h>

static const RendererBackend* backend;

// Draw counts : `counting` accumulates until end_frame(), which publishes it as `counted`.
typedef struct
{
    int draw_calls;
    int vertices_2d;
    int mesh_draws;
    int indirect_draws;
} DrawCounts;

static DrawCounts counting;
static DrawCounts counted;

static const char* wanted_backend = PIRENEUS_DEFAULT_RENDERER;
static ShaderLoader shader_loader;

const char* renderer_default_backend(void)
{
    return PIRENEUS_DEFAULT_RENDERER;
}

void renderer_set_backend(const char* name)
{
    wanted_backend = name && name[0] ? name : PIRENEUS_DEFAULT_RENDERER;
}

void renderer_set_shader_loader(ShaderLoader loader)
{
    shader_loader = loader;
}

void* renderer_load_shader(const char* name, const char* extension, size_t* out_size)
{
    char path[512];

    if (shader_loader)
    {
        SDL_snprintf(path, sizeof(path), "%s%s", name, extension);
        return shader_loader(path, out_size);
    }

    const char* base_path = SDL_GetBasePath();
    SDL_snprintf(path, sizeof(path), "%sshaders/%s%s", base_path ? base_path : "", name, extension);

    return SDL_LoadFile(path, out_size);
}

// The backend of this name, NULL if this platform doesn't have it.
static const RendererBackend* find_backend(const char* name)
{
#ifdef PIRENEUS_UWP
    return dx12_get_backend(); // the only graphics API a UWP app has
#else
    if (SDL_strcmp(name, "vulkan") == 0)
    {
        return vulkan_get_backend();
    }

#ifdef _WIN32
    if (SDL_strcmp(name, "dx12") == 0)
    {
        return dx12_get_backend();
    }
#endif

#ifdef __APPLE__
    if (SDL_strcmp(name, "metal") == 0)
    {
        return metal_get_backend();
    }
#endif

    return NULL;
#endif
}

// Picks the backend, once, the first time create_renderer() is called : the PIRENEUS_RENDERER environment
// variable's, else renderer_set_backend()'s, else the compiled-in default (the CMake variable of the same name).
static const RendererBackend* select_backend(void)
{
    const char* requested = SDL_getenv("PIRENEUS_RENDERER");
    const char* name = requested ? requested : wanted_backend;
    const RendererBackend* found = find_backend(name);

    if (!found)
    {
        printf("Unknown or unavailable rendering backend '%s', falling back to %s.\n", name, PIRENEUS_DEFAULT_RENDERER);
        found = find_backend(PIRENEUS_DEFAULT_RENDERER);
    }

    return found;
}

int create_renderer(Window* window)
{
    backend = select_backend();
    return backend->create_renderer(window);
}

void destroy_renderer(void)
{
    backend->destroy_renderer();
}

void wait_renderer_idle(void)
{
    backend->wait_renderer_idle();
}

int begin_frame(void)
{
    return backend->begin_frame();
}

void end_frame(void)
{
    backend->end_frame();
    counted = counting;
    SDL_zero(counting);
}

void renderer_get_stats(RendererStats* out_stats)
{
    SDL_zerop(out_stats);
    out_stats->gpu_frame_ms = -1.0f;

    if (backend)
    {
        backend->get_stats(out_stats);
    }

    out_stats->draw_calls = counted.draw_calls;
    out_stats->vertices_2d = counted.vertices_2d;
    out_stats->mesh_draws = counted.mesh_draws;
    out_stats->indirect_draws = counted.indirect_draws;
}

void destroy_texture(Texture* texture)
{
    backend->destroy_texture(texture);
}

Texture* white_texture(void)
{
    return backend->white_texture();
}

void texture_get_size(Texture* texture, int* out_width, int* out_height)
{
    backend->texture_get_size(texture, out_width, out_height);
}

Texture* create_texture_from_pixels(const void* rgba_pixels, int width, int height)
{
    if (!rgba_pixels || width <= 0 || height <= 0)
    {
        return NULL;
    }

    return backend->create_texture_from_pixels(rgba_pixels, width, height);
}

RenderTarget* create_render_target(int width, int height)
{
    return backend->create_render_target(width, height);
}

void destroy_render_target(RenderTarget* target)
{
    backend->destroy_render_target(target);
}

Texture* render_target_texture(RenderTarget* target)
{
    return backend->render_target_texture(target);
}

int begin_render_target_pass(RenderTarget* target)
{
    return backend->begin_render_target_pass(target);
}

void end_render_target_pass(void)
{
    backend->end_render_target_pass();
}

void draw_vertices(const Vertex* vertices, int vertex_count, Texture* texture)
{
    counting.draw_calls++;
    counting.vertices_2d += vertex_count;
    backend->draw_vertices(vertices, vertex_count, texture);
}

Mesh* create_mesh(const MeshVertex* vertices, int vertex_count, const uint32_t* indices, int index_count)
{
    if (!vertices || !indices || vertex_count <= 0 || index_count <= 0)
    {
        return NULL;
    }

    return backend->create_mesh(vertices, vertex_count, indices, index_count);
}

void destroy_mesh(Mesh* mesh)
{
    if (mesh)
    {
        backend->destroy_mesh(mesh);
    }
}

int gpu_supported(void)
{
    return backend->gpu_supported();
}

Texture* gpu_create_texture(const GpuTextureDesc* desc)
{
    if (!desc || desc->width <= 0 || desc->height <= 0 || desc->mip_count < 1 || desc->mip_count > GPU_MAX_MIPS)
    {
        return NULL;
    }

    return backend->gpu_create_texture(desc);
}

uint32_t gpu_texture_index(Texture* texture)
{
    return backend->gpu_texture_index(texture);
}

Texture* gpu_resize_texture(Texture* texture, int added)
{
    int levels = texture ? backend->gpu_texture_level_count(texture) + added : 0;
    return levels >= 1 && levels <= GPU_MAX_MIPS ? backend->gpu_resize_texture(texture, added) : NULL;
}

int gpu_write_texture(Texture* texture, int level, int first_row, int row_count, const void* rows)
{
    return texture && rows && level >= 0 && level < backend->gpu_texture_level_count(texture) && row_count > 0 &&
        backend->gpu_write_texture(texture, level, first_row, row_count, rows);
}

int gpu_texture_level_count(Texture* texture)
{
    return backend->gpu_texture_level_count(texture);
}

void gpu_swap_textures(Texture* a, Texture* b)
{
    backend->gpu_swap_textures(a, b);
}

Mesh* gpu_resize_mesh(Mesh* mesh, int vertex_count, int index_count)
{
    return mesh && vertex_count > 0 && index_count > 0 ? backend->gpu_resize_mesh(mesh, vertex_count, index_count) : NULL;
}

int gpu_write_mesh(Mesh* mesh, int first_vertex, const MeshVertex* vertices, int vertex_count, int first_index, const uint32_t* indices, int index_count)
{
    return mesh && backend->gpu_write_mesh(mesh, first_vertex, vertices, vertex_count, first_index, indices, index_count);
}

void gpu_swap_meshes(Mesh* a, Mesh* b)
{
    backend->gpu_swap_meshes(a, b);
}

GpuBuffer* gpu_create_buffer(const void* data, size_t size)
{
    return data && size > 0 ? backend->gpu_create_buffer(data, size) : NULL;
}

GpuBuffer* gpu_create_dynamic_buffer(size_t size, void** out_mapped)
{
    return size > 0 ? backend->gpu_create_dynamic_buffer((size + 3) & ~(size_t)3, out_mapped) : NULL;
}

void gpu_destroy_buffer(GpuBuffer* buffer)
{
    if (buffer)
    {
        backend->gpu_destroy_buffer(buffer);
    }
}

uint32_t gpu_buffer_index(GpuBuffer* buffer)
{
    return backend->gpu_buffer_index(buffer);
}

uint32_t gpu_mesh_vertices_index(Mesh* mesh)
{
    return backend->gpu_mesh_vertices_index(mesh);
}

uint32_t gpu_mesh_indices_index(Mesh* mesh)
{
    return backend->gpu_mesh_indices_index(mesh);
}

GpuFrameAllocation gpu_frame_alloc(size_t size)
{
    return backend->gpu_frame_alloc(size);
}

GpuPipeline* gpu_create_pipeline(const GpuPipelineDesc* desc)
{
    return backend->gpu_create_pipeline(desc);
}

void gpu_destroy_pipeline(GpuPipeline* pipeline)
{
    if (pipeline)
    {
        backend->gpu_destroy_pipeline(pipeline);
    }
}

void gpu_begin_pass(const GpuPassDesc* pass)
{
    backend->gpu_begin_pass(pass);
}

void gpu_end_pass(void)
{
    backend->gpu_end_pass();
}

void gpu_bind_pipeline(GpuPipeline* pipeline)
{
    backend->gpu_bind_pipeline(pipeline);
}

void gpu_push_constants(const void* data, int size)
{
    backend->gpu_push_constants(data, size);
}

void gpu_draw(int vertex_count)
{
    counting.draw_calls++;
    backend->gpu_draw(vertex_count);
}

int gpu_raytracing_supported(void)
{
    return backend->gpu_raytracing_supported();
}

int gpu_format_supported(GpuFormat format)
{
    return backend->gpu_format_supported(format);
}

uint32_t gpu_build_ray_scene(const GpuRayInstance* instances, int count)
{
    return backend->gpu_build_ray_scene(instances, count);
}

int gpu_read_texture(Texture* texture, void* out_pixels, size_t size)
{
    return texture && out_pixels ? backend->gpu_read_texture(texture, out_pixels, size) : 0;
}

void gpu_set_viewport(int x, int y, int width, int height)
{
    if (width > 0 && height > 0)
    {
        backend->gpu_set_viewport(x, y, width, height);
    }
}

void gpu_draw_indexed(Mesh* mesh, int first_index, int index_count)
{
    gpu_draw_indexed_instanced(mesh, first_index, index_count, 1);
}

void gpu_draw_indexed_instanced(Mesh* mesh, int first_index, int index_count, int instance_count)
{
    if (mesh && index_count > 0 && instance_count > 0)
    {
        counting.draw_calls++;
        counting.mesh_draws++;
        backend->gpu_draw_indexed_instanced(mesh, first_index, index_count, instance_count);
    }
}

int gpu_driven_supported(void)
{
    return backend->gpu_driven_supported && backend->gpu_driven_supported();
}

GpuBuffer* gpu_create_storage_buffer(size_t size)
{
    return size > 0 && gpu_driven_supported() ? backend->gpu_create_storage_buffer((size + 3) & ~(size_t)3) : NULL;
}

uint32_t gpu_storage_index(GpuBuffer* buffer)
{
    return backend->gpu_storage_index(buffer);
}

void gpu_buffer_barrier(GpuBuffer* buffer, GpuBufferUse use)
{
    backend->gpu_buffer_barrier(buffer, use);
}

GpuPipeline* gpu_create_compute_pipeline(const char* compute_shader)
{
    return gpu_driven_supported() ? backend->gpu_create_compute_pipeline(compute_shader) : NULL;
}

void gpu_dispatch(GpuPipeline* pipeline, const void* constants, int size, int groups_x, int groups_y)
{
    if (groups_x > 0 && groups_y > 0)
    {
        backend->gpu_dispatch(pipeline, constants, size, groups_x, groups_y);
    }
}

void gpu_draw_indexed_indirect(Mesh* mesh, GpuBuffer* commands, size_t offset, int count)
{
    if (mesh && count > 0)
    {
        counting.draw_calls++;
        counting.indirect_draws++;
        backend->gpu_draw_indexed_indirect(mesh, commands, offset, count);
    }
}

void gpu_request_readback(GpuBuffer* buffer, size_t size)
{
    if (size > 0 && size <= GPU_MAX_READBACK)
    {
        backend->gpu_request_readback(buffer, size);
    }
}

const void* gpu_readback(void)
{
    return gpu_driven_supported() ? backend->gpu_readback() : NULL;
}

int gpu_compute_supported(void)
{
    return backend && gpu_driven_supported() && backend->gpu_begin_compute; // no renderer, in a program that only bakes
}

int gpu_begin_compute(void)
{
    return gpu_compute_supported() && backend->gpu_begin_compute();
}

float gpu_end_compute(void)
{
    return backend->gpu_end_compute();
}

int gpu_read_buffer(GpuBuffer* buffer, size_t offset, void* out_data, size_t size)
{
    return buffer && size > 0 && gpu_compute_supported() && backend->gpu_read_buffer(buffer, offset, out_data, size);
}

int gpu_create_static_ray_scene(const GpuRayTriangles* geometries, int geometry_count, const GpuRayPlace* places, int place_count)
{
    return gpu_compute_supported() && gpu_raytracing_supported() && geometry_count > 0 && geometry_count <= GPU_MAX_STATIC_RAY_GEOMETRIES &&
        place_count > 0 && place_count <= GPU_MAX_STATIC_RAY_PLACES && backend->gpu_create_static_ray_scene(geometries, geometry_count, places, place_count);
}

void gpu_destroy_static_ray_scene(void)
{
    if (gpu_compute_supported())
    {
        backend->gpu_destroy_static_ray_scene();
    }
}

// Clamped once here for every backend : Vulkan requires a non-negative scissor offset, and an
// off-screen/inverted rectangle simply becomes an empty one (which clips everything).
void set_scissor(int x, int y, int width, int height)
{
    if (x < 0)
    {
        width += x;
        x = 0;
    }

    if (y < 0)
    {
        height += y;
        y = 0;
    }

    backend->set_scissor(x, y, SDL_max(0, width), SDL_max(0, height));
}
