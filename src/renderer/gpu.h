#ifndef _GPU_H_
#define _GPU_H_

// The engine's low-level GPU layer : what a multi-pass renderer (renderer/render3d) is written against,
// once for every backend. renderer.h stays the simple, high-level API (sprites, render targets, meshes).
//
// Everything is BINDLESS, in the spirit of The Forge's visibility buffer : there is no per-draw
// resource binding at all. Every texture and buffer lives in one global table and is known to shaders
// by an integer index, passed through push constants or stored in other buffers. Shaders declare the
// table once (see the top of shaders/render3d_common.slang) : an unbounded array of textures, one of
// multisampled textures, an unbounded array of byte-address buffers, and four fixed samplers.
//
// Passes are recorded into the frame's own command list, so they must be issued after begin_frame()
// and before anything is drawn into the window (draw_vertices()...) :
//
//     begin_frame();
//     gpu_begin_pass(&pass); gpu_bind_pipeline(p); gpu_push_constants(...); gpu_draw(3); gpu_end_pass();
//     ... more passes ...
//     draw_vertices(...);   // the window pass starts here
//     end_frame();
//
// A texture is readable by shaders between passes ; gpu_begin_pass()/gpu_end_pass() transition its
// attachments for writing and back.

#include <stddef.h>
#include <stdint.h>

#include "renderer/renderer.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    GPU_FORMAT_NONE,
    GPU_FORMAT_RGBA8,      // UNORM ; also holds the visibility buffer's packed triangle IDs, exactly
    GPU_FORMAT_RGBA8_SRGB, // color textures, decoded to linear when sampled
    GPU_FORMAT_RGBA16F,
    GPU_FORMAT_RGBA32F,
    GPU_FORMAT_RG16F,
    GPU_FORMAT_R16F,
    GPU_FORMAT_R32F,
    GPU_FORMAT_R8,
    GPU_FORMAT_D32,
    // Block-compressed (4 x 4 texels per block), sampled only : what DDS files hold. A level's data is
    // its rows of blocks, tightly packed. gpu_format_supported() says whether the GPU samples them.
    GPU_FORMAT_BC1,        // RGB + 1-bit alpha, 8 bytes per block
    GPU_FORMAT_BC1_SRGB,
    GPU_FORMAT_BC3,        // RGBA, 16 bytes per block
    GPU_FORMAT_BC3_SRGB,
    GPU_FORMAT_BC5,         // RG (normal maps), 16 bytes per block
    GPU_FORMAT_RG32F       // new ones go last : files hold these values (.impostor, game.pak)
} GpuFormat;

enum
{
    GPU_USAGE_SAMPLED = 1,
    GPU_USAGE_RENDER_TARGET = 2,
    GPU_USAGE_DEPTH_TARGET = 4
};

// The fixed samplers, see the top of render3d_common.slang.
enum
{
    GPU_SAMPLER_POINT_CLAMP,
    GPU_SAMPLER_LINEAR_CLAMP,
    GPU_SAMPLER_ANISOTROPIC_WRAP, // material textures
    GPU_SAMPLER_PANORAMA,         // linear, wraps around the horizon, clamps at the poles
    GPU_SAMPLER_COUNT
};

#define GPU_MAX_COLOR_TARGETS 4
#define GPU_MAX_PUSH_CONSTANTS 128 // bytes
#define GPU_MAX_MIPS 16

typedef struct
{
    int width, height;
    int mip_count;                // >= 1
    GpuFormat format;
    unsigned usage;               // GPU_USAGE_*
    int samples;                  // 0 or 1 : single-sampled. Multisampled : shaders read its samples through
                                  // g_textures_ms[gpu_texture_index()] (Texture2DMS), not g_textures
    const void* mips[GPU_MAX_MIPS]; // tightly packed pixels of each level ; mips[0] == NULL : left uninitialized
} GpuTextureDesc;

typedef struct GpuBuffer GpuBuffer;
typedef struct GpuPipeline GpuPipeline;

typedef enum
{
    GPU_BLEND_NONE,
    GPU_BLEND_ALPHA,
    GPU_BLEND_ADD,
    GPU_BLEND_ATTENUATE // destination * source alpha + source : what's behind a medium, then its own light
} GpuBlend;

typedef struct
{
    const char* vertex_shader;   // compiled shader names, as in cmake/pireneus_shaders.cmake, without extension
    const char* fragment_shader; // NULL : depth only
    GpuFormat color_formats[GPU_MAX_COLOR_TARGETS];
    int color_count;
    GpuFormat depth_format;      // GPU_FORMAT_NONE : no depth
    int depth_test;              // LESS_OR_EQUAL against the depth target
    int depth_always;            // with depth_test : ALWAYS instead (clearing part of a depth target)
    int depth_write;
    GpuBlend blend;
    int cull_back;               // 0 : no culling
    float depth_bias_constant;   // shadow passes
    float depth_bias_slope;
    int samples;                 // the attachments' sample count ; 0 or 1 : single-sampled
} GpuPipelineDesc;

typedef enum
{
    GPU_LOAD_CLEAR,
    GPU_LOAD_KEEP,    // previous contents preserved
    GPU_LOAD_DISCARD  // contents undefined : every pixel gets overwritten
} GpuLoad;

typedef struct
{
    Texture* texture;
    GpuLoad load;
    float clear[4];
} GpuColorAttachment;

typedef struct
{
    GpuColorAttachment colors[GPU_MAX_COLOR_TARGETS];
    int color_count;
    Texture* depth;   // NULL : none
    GpuLoad depth_load;
    float depth_clear;
} GpuPassDesc;

// A block of this frame's upload memory, valid until the frame ends. A shader reads it through
// g_buffers[buffer_index], at byte offset `offset`.
typedef struct
{
    void* mapped;
    uint32_t buffer_index;
    uint32_t offset;
} GpuFrameAllocation;

int gpu_supported(void); // 0 if the GPU or driver lacks what this layer needs (bindless descriptors...)
int gpu_format_supported(GpuFormat format); // sampled textures of this format (BC needs a desktop GPU)

// What a level of a texture of this format, `width` x `height`, takes in bytes (blocks for BC formats).
static inline size_t gpu_format_level_size(GpuFormat format, int width, int height)
{
    switch (format)
    {
    case GPU_FORMAT_BC1:
    case GPU_FORMAT_BC1_SRGB: return (size_t)((width + 3) / 4) * (size_t)((height + 3) / 4) * 8;
    case GPU_FORMAT_BC3:
    case GPU_FORMAT_BC3_SRGB:
    case GPU_FORMAT_BC5: return (size_t)((width + 3) / 4) * (size_t)((height + 3) / 4) * 16;
    case GPU_FORMAT_RGBA16F:
    case GPU_FORMAT_RG32F: return (size_t)width * (size_t)height * 8;
    case GPU_FORMAT_RGBA32F: return (size_t)width * (size_t)height * 16;
    case GPU_FORMAT_R16F: return (size_t)width * (size_t)height * 2;
    case GPU_FORMAT_R8: return (size_t)width * (size_t)height;
    default: return (size_t)width * (size_t)height * 4;
    }
}

static inline int gpu_format_is_compressed(GpuFormat format)
{
    return format >= GPU_FORMAT_BC1 && format <= GPU_FORMAT_BC5;
}

Texture* gpu_create_texture(const GpuTextureDesc* desc); // NULL on failure ; destroy_texture() releases it
uint32_t gpu_texture_index(Texture* texture);

// --- More or less of a texture or a mesh, while it's in use (streaming/asset_streaming.h) -------------------------
//
// What's drawn with it holds a Texture* or a Mesh*, and keeps it. So another one is made, with the levels it's to have :
// the GPU copies those the two share, and the others are written a few rows at a time, over as many frames as it takes.
// Then the two trade places, and what's in the old one is destroyed. Nothing waits (but on Metal, as for any texture).
//
//     Texture* finer = gpu_resize_texture(texture, 1);
//     gpu_write_texture(finer, 0, ...); // all of its rows
//     gpu_swap_textures(texture, finer);
//     destroy_texture(finer);

// The same texture, with `added` more levels before its first one, each twice the size of the next : to be written before
// it's read. < 0 : without as many of its first ones. Sampled, single-sampled color textures only. NULL on failure.
Texture* gpu_resize_texture(Texture* texture, int added);

// `row_count` rows of a level from `first_row`, tightly packed : rows of blocks for BC formats. 0 on failure.
int gpu_write_texture(Texture* texture, int level, int first_row, int row_count, const void* rows);
int gpu_texture_level_count(Texture* texture);

// Each becomes the other, for all that holds them. gpu_texture_index() changes : it's to be asked for every frame.
void gpu_swap_textures(Texture* a, Texture* b);

// The same mesh, with that many vertices and indices : the first ones are those it had, the others are to be written.
Mesh* gpu_resize_mesh(Mesh* mesh, int vertex_count, int index_count); // NULL on failure
int gpu_write_mesh(Mesh* mesh, int first_vertex, const MeshVertex* vertices, int vertex_count, int first_index, const uint32_t* indices, int index_count);
void gpu_swap_meshes(Mesh* a, Mesh* b);

// Copies a single-sampled color texture's first level back to the CPU : tightly packed rows, top first,
// its format's pixels. Waits for the GPU : outside begin_frame()/end_frame() only (baking, captures).
int gpu_read_texture(Texture* texture, void* out_pixels, size_t size); // 0 on failure

// Static, read-only data in device memory.
GpuBuffer* gpu_create_buffer(const void* data, size_t size);

// Data the CPU writes every frame straight into memory that shaders read, for what gpu_frame_alloc() has no room
// for. The GPU is up to GPU_MAX_FRAMES_IN_FLIGHT - 1 frames behind : have that many, and write them in turn.
// `out_mapped` stays valid as long as the buffer ; it's write-combined memory, never to be read.
#define GPU_MAX_FRAMES_IN_FLIGHT 2
GpuBuffer* gpu_create_dynamic_buffer(size_t size, void** out_mapped); // NULL on failure

void gpu_destroy_buffer(GpuBuffer* buffer);
uint32_t gpu_buffer_index(GpuBuffer* buffer);

// A mesh's vertices (MeshVertex array) and 32-bit indices, as bindless buffers.
uint32_t gpu_mesh_vertices_index(Mesh* mesh);
uint32_t gpu_mesh_indices_index(Mesh* mesh);

GpuFrameAllocation gpu_frame_alloc(size_t size); // mapped == NULL if the frame's memory is exhausted

GpuPipeline* gpu_create_pipeline(const GpuPipelineDesc* desc); // NULL on failure
void gpu_destroy_pipeline(GpuPipeline* pipeline);

void gpu_begin_pass(const GpuPassDesc* pass);
void gpu_end_pass(void);
void gpu_bind_pipeline(GpuPipeline* pipeline);

// Restricts the current pass's drawing to a rectangle of its attachments, in pixels from their top-left
// corner : clip space then maps onto it (one tile of an atlas). gpu_begin_pass() resets it to the whole.
void gpu_set_viewport(int x, int y, int width, int height);
void gpu_push_constants(const void* data, int size); // size <= GPU_MAX_PUSH_CONSTANTS, multiple of 4
void gpu_draw(int vertex_count);                     // no vertex buffer : shaders use SV_VertexID
void gpu_draw_indexed(Mesh* mesh, int first_index, int index_count); // SV_VertexID = the index's value
// The same, `instance_count` times : SV_DrawInstance counts them from 0. At most GPU_MAX_INSTANCE_INDEX.
void gpu_draw_indexed_instanced(Mesh* mesh, int first_index, int index_count, int instance_count);

// Hardware ray tracing (DXR 1.1 / VK_KHR_ray_query), where the GPU has it : shaders trace against the
// scene given here through ray queries, from any pass.
typedef struct
{
    Mesh* mesh;          // NULL : nothing there, rays never hit it
    int first_index;
    int index_count;
    float transform[12]; // 3 rows of a row-major matrix
    int alpha_tested;    // the shader decides, per candidate hit, whether this surface stops the ray
} GpuRayInstance;

int gpu_raytracing_supported(void);

// Records this frame's scene, before the passes that trace against it ; a shader finds instance i under
// InstanceID i. Returns which entry of g_tlas[] holds it.
uint32_t gpu_build_ray_scene(const GpuRayInstance* instances, int count);

// --- GPU-driven rendering ------------------------------------------------------------------------
//
// Compute shaders, buffers they write, and draws whose arguments come from such a buffer : what lets the
// GPU itself decide what to draw (render3d_culling.c). Only where gpu_driven_supported() says so.

int gpu_driven_supported(void);

#define GPU_MAX_STORAGE_BUFFERS 16 // alive at once (Direct3D 12's binding tier 2 allows 64 writable views)

// A zero-filled buffer in device memory, written by compute shaders : g_rw_buffers[gpu_storage_index()]
// (gpu_culling.slang), and read by any shader as g_buffers[gpu_buffer_index()]. Every use of it must be
// announced with gpu_buffer_barrier(). gpu_destroy_buffer() releases it.
GpuBuffer* gpu_create_storage_buffer(size_t size); // NULL on failure
uint32_t gpu_storage_index(GpuBuffer* buffer);

typedef enum
{
    GPU_BUFFER_COMPUTE_WRITE, // g_rw_buffers, read or written. Again after itself : waits for the first writes
    GPU_BUFFER_SHADER_READ,   // g_buffers
    GPU_BUFFER_INDIRECT       // gpu_draw_indexed_indirect()
} GpuBufferUse;

// What the buffer is used for from now on, waiting for its previous use to be done. Outside passes.
void gpu_buffer_barrier(GpuBuffer* buffer, GpuBufferUse use);

GpuPipeline* gpu_create_compute_pipeline(const char* compute_shader); // NULL on failure. From any thread.

// Runs a compute pipeline over that many thread groups, with its push constants. Outside passes, between
// begin_frame() and the first draw into the window.
void gpu_dispatch(GpuPipeline* pipeline, const void* constants, int size, int groups_x, int groups_y);

// One draw of gpu_draw_indexed_indirect(), as compute shaders write it : what Vulkan and Direct3D 12 both
// expect. `first_instance` is how a draw tells its shaders which object it is : SV_DrawInstance, then
// draw_index() (render3d_common.slang), which adds the push constants' ids.w. Below GPU_MAX_INSTANCE_INDEX.
#define GPU_MAX_INSTANCE_INDEX 65536
typedef struct
{
    uint32_t index_count;
    uint32_t instance_count; // 0 : nothing drawn
    uint32_t first_index;
    int32_t vertex_offset;
    uint32_t first_instance;
} GpuIndirectDraw;

// `count` draws of ranges of one mesh, their arguments (GpuIndirectDraw) read from `commands` at byte `offset`.
void gpu_draw_indexed_indirect(Mesh* mesh, GpuBuffer* commands, size_t offset, int count);

// Copies the start of a storage buffer back to the CPU, without waiting : once per frame at most, outside
// passes ; the buffer then needs a gpu_buffer_barrier() again. gpu_readback() is the last copy that
// arrived, a frame or two late ; NULL before the first one.
#define GPU_MAX_READBACK 256 // bytes
void gpu_request_readback(GpuBuffer* buffer, size_t size);
const void* gpu_readback(void);

// --- Compute work outside frames -------------------------------------------------------------------
//
// For long computations that no frame depends on (the lightmapper) : lists of dispatches submitted and waited
// for on their own, between an end_frame() and the next begin_frame(), even if no frame is drawn (a minimized
// window). Where gpu_compute_supported() says so ; it takes what GPU-driven rendering does.

int gpu_compute_supported(void);

// Until gpu_end_compute(), gpu_buffer_barrier() and gpu_dispatch() are recorded there ; nothing else of this
// header may be called in between. 0 on failure.
int gpu_begin_compute(void);

// Runs what was recorded and waits for it. Keep each list well under a second : systems reset a GPU that
// doesn't answer for two. Returns how long it took, in milliseconds ; < 0 if the GPU was lost.
float gpu_end_compute(void);

// Copies `size` bytes of a storage buffer, from byte `offset` (both multiples of 4), and waits for them.
int gpu_read_buffer(GpuBuffer* buffer, size_t offset, void* out_data, size_t size);

// A ray scene of its own for such work, apart from the frames' and there until it's destroyed : shaders trace
// against g_tlas[GPU_STATIC_RAY_SCENE], and find a hit's place by its InstanceID. One at a time.
#define GPU_STATIC_RAY_SCENE GPU_MAX_FRAMES_IN_FLIGHT
#define GPU_MAX_STATIC_RAY_GEOMETRIES 1024
#define GPU_MAX_STATIC_RAY_PLACES (1 << 24)

typedef struct
{
    const float* positions; // 3 vertices of 3 floats per triangle, only read by the call
    int triangle_count;     // 0 : nothing there
} GpuRayTriangles;

// Where some of these triangles are : the same ones can be in many places.
typedef struct
{
    float transform[12];    // 3 rows of a row-major matrix
    int geometry;
    uint32_t id;            // InstanceID, 24 bits
    uint32_t mask;          // 8 bits : a ray whose mask has none of them goes through
} GpuRayPlace;

int gpu_create_static_ray_scene(const GpuRayTriangles* geometries, int geometry_count, const GpuRayPlace* places, int place_count); // 0 on failure
void gpu_destroy_static_ray_scene(void);

#ifdef __cplusplus
}
#endif

#endif // _GPU_H_
