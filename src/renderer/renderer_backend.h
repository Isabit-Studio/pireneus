#ifndef _RENDERER_BACKEND_H_
#define _RENDERER_BACKEND_H_

#include "renderer/renderer.h"
#include "renderer/gpu.h"

// One function pointer per renderer.h entry point : the explicit, compiler-checked contract every
// backend (vulkan_renderer.c, dx12_renderer.c, metal_renderer.m, and any future one) must fill in entirely to expose
// itself via <backend>_get_backend(). renderer.c holds the currently selected instance of this and
// forwards every renderer.h call to it, which is what lets multiple backends coexist in the same
// binary and be chosen at runtime instead of at CMake-configure time.
typedef struct
{
    int (*create_renderer)(Window*);
    void (*destroy_renderer)(void);
    void (*wait_renderer_idle)(void);

    int (*begin_frame)(void);
    void (*end_frame)(void);

    void (*destroy_texture)(Texture*);
    Texture* (*white_texture)(void);
    void (*texture_get_size)(Texture*, int*, int*);
    Texture* (*create_texture_from_pixels)(const void*, int, int);

    RenderTarget* (*create_render_target)(int, int);
    void (*destroy_render_target)(RenderTarget*);
    Texture* (*render_target_texture)(RenderTarget*);

    int (*begin_render_target_pass)(RenderTarget*);
    void (*end_render_target_pass)(void);

    void (*draw_vertices)(const Vertex*, int, Texture*);
    void (*set_scissor)(int, int, int, int); // already clamped to x, y, width, height >= 0 by renderer.c

    Mesh* (*create_mesh)(const MeshVertex*, int, const uint32_t*, int);
    void (*destroy_mesh)(Mesh*);

    // gpu.h
    int (*gpu_supported)(void);
    Texture* (*gpu_create_texture)(const GpuTextureDesc*);
    uint32_t (*gpu_texture_index)(Texture*);
    Texture* (*gpu_resize_texture)(Texture*, int);
    int (*gpu_write_texture)(Texture*, int, int, int, const void*);
    int (*gpu_texture_level_count)(Texture*);
    void (*gpu_swap_textures)(Texture*, Texture*);
    Mesh* (*gpu_resize_mesh)(Mesh*, int, int);
    int (*gpu_write_mesh)(Mesh*, int, const MeshVertex*, int, int, const uint32_t*, int);
    void (*gpu_swap_meshes)(Mesh*, Mesh*);
    int (*gpu_read_texture)(Texture*, void*, size_t);
    GpuBuffer* (*gpu_create_buffer)(const void*, size_t);
    GpuBuffer* (*gpu_create_dynamic_buffer)(size_t, void**);
    void (*gpu_destroy_buffer)(GpuBuffer*);
    uint32_t (*gpu_buffer_index)(GpuBuffer*);
    uint32_t (*gpu_mesh_vertices_index)(Mesh*);
    uint32_t (*gpu_mesh_indices_index)(Mesh*);
    GpuFrameAllocation (*gpu_frame_alloc)(size_t);
    GpuPipeline* (*gpu_create_pipeline)(const GpuPipelineDesc*);
    void (*gpu_destroy_pipeline)(GpuPipeline*);
    void (*gpu_begin_pass)(const GpuPassDesc*);
    void (*gpu_end_pass)(void);
    void (*gpu_bind_pipeline)(GpuPipeline*);
    void (*gpu_set_viewport)(int, int, int, int);
    void (*gpu_push_constants)(const void*, int);
    void (*gpu_draw)(int);
    void (*gpu_draw_indexed_instanced)(Mesh*, int, int, int);
    int (*gpu_raytracing_supported)(void);
    int (*gpu_format_supported)(GpuFormat format);
    uint32_t (*gpu_build_ray_scene)(const GpuRayInstance*, int);

    // gpu.h, GPU-driven rendering : optional, all of these or none (NULL, as on Metal so far).
    int (*gpu_driven_supported)(void);
    GpuBuffer* (*gpu_create_storage_buffer)(size_t);
    uint32_t (*gpu_storage_index)(GpuBuffer*);
    void (*gpu_buffer_barrier)(GpuBuffer*, GpuBufferUse);
    GpuPipeline* (*gpu_create_compute_pipeline)(const char*);
    void (*gpu_dispatch)(GpuPipeline*, const void*, int, int, int);
    void (*gpu_draw_indexed_indirect)(Mesh*, GpuBuffer*, size_t, int);
    void (*gpu_request_readback)(GpuBuffer*, size_t);
    const void* (*gpu_readback)(void);

    // gpu.h, compute work outside frames : optional as well, with the above.
    int (*gpu_begin_compute)(void);
    float (*gpu_end_compute)(void);
    int (*gpu_read_buffer)(GpuBuffer*, size_t, void*, size_t);
    int (*gpu_create_static_ray_scene)(const GpuRayTriangles*, int, const GpuRayPlace*, int);
    void (*gpu_destroy_static_ray_scene)(void);

    // Statistics : fills only what the backend knows (backend, gpu_name, gpu_frame_ms, vram_*).
    void (*get_stats)(RendererStats*);
} RendererBackend;

// For the backends : a compiled shader ("sprite.vert", ".spv"), from wherever the application keeps them.
// SDL_free() it ; NULL if there's none.
void* renderer_load_shader(const char* name, const char* extension, size_t* out_size);

#endif // _RENDERER_BACKEND_H_
