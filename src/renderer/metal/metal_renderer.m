// The Metal backend (macOS) : renderer.h and the bindless GPU layer of gpu.h, on Metal 3.
//
// Objective-C without ARC : the Metal objects live in plain C structs and statics, retained and released
// explicitly, the way the other backends hold their COM / Vulkan handles. Every entry point that makes
// Objective-C objects runs inside an @autoreleasepool : the engine's main loop has none of its own.
//
// How gpu.h maps onto Metal :
// - The bindless tables are argument buffers written by the CPU (Metal 3) : a texture is its
//   gpuResourceID, a buffer its gpuAddress. One table per kind (textures, multisampled textures, buffers,
//   and the two ray tracing scenes), bound at the buffer indices Slang gives them (see the top of
//   render3d_common.slang), the push constants after them. A texture or a buffer has one index, valid in
//   whichever table holds its kind.
// - Resources only referenced through those tables must be made resident explicitly : a residency set
//   attached to the queue (macOS 15), else useResources: on every render encoder.
// - Metal doesn't order passes that only read each other's results through argument buffers : every
//   encoder waits for the previous one's fragment stage on a fence, which plays the part of D3D12's
//   transition barriers between passes.
// - The shaders are the Slang sources compiled to Metal Shading Language (cmake/pireneus_shaders.cmake),
//   compiled by the driver when a pipeline first needs them, then kept.

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_metal.h>

#include <stdio.h>
#include <stdint.h>
#include <float.h>

#include "renderer/renderer.h"
#include "renderer/ortho.h"
#include "renderer/metal/metal_renderer.h"
#include "debug.h"

#define FRAME_COUNT GPU_MAX_FRAMES_IN_FLIGHT
#define VERTEX_BUFFER_SIZE (8 * 1024 * 1024) // per frame in flight : 262144 vertices
#define GPU_FRAME_BUFFER_SIZE (32 * 1024 * 1024)
#define METAL_BINDLESS_CAPACITY 65536        // the tables' size : METAL_BINDLESS_CAPACITY in render3d_common.slang
#define MAX_RAY_INSTANCES 4096
#define MAX_CACHED_FUNCTIONS 64
#define NO_INDEX UINT32_MAX

// Buffer indices, as Slang assigns them (see render3d_common.slang and realtime_gi.slang).
enum
{
    BIND_TEXTURES = 0,
    BIND_BUFFERS = 1,
    BIND_TEXTURES_MS = 2,
    BIND_PUSH = 3,
    BIND_TLAS = 4
};

// sprite.slang : its push constants (the ScreenTransform) at vertex buffer 0, its texture and sampler at 0.
#define SPRITE_TRANSFORM_INDEX 0
#define SPRITE_VERTICES_INDEX 30 // the vertex buffer, out of the way of the shader's own buffers

struct Texture
{
    id<MTLTexture> texture;
    uint32_t index;   // in the bindless tables
    int width, height;
    GpuFormat format;
    int samples;
};

struct GpuBuffer
{
    id<MTLBuffer> buffer;
    uint32_t index;
};

struct GpuPipeline
{
    id<MTLRenderPipelineState> state;
    id<MTLDepthStencilState> depth_state;
    MTLCullMode cull_mode;
    float depth_bias_constant;
    float depth_bias_slope;
};

struct RenderTarget
{
    Texture texture; // same shape as a regular texture, so it can be sampled the same way
};

// A bottom-level acceleration structure : one range of a mesh's triangles.
typedef struct
{
    uint32_t first_index;
    uint32_t index_count;
    id<MTLAccelerationStructure> structure;
    uint64_t scene_stamp;   // the last ray scene that listed it...
    uint32_t scene_slot;    // ...and where, in that scene's instancedAccelerationStructures
} Blas;

struct Mesh
{
    id<MTLBuffer> vertex_buffer;
    id<MTLBuffer> index_buffer;
    uint32_t vertices_index;
    uint32_t indices_index;
    Blas* blas;
    int blas_count;
    int blas_hint;          // where the next lookup looks first
};

typedef enum
{
    PASS_NONE,
    PASS_WINDOW,        // draw_vertices() into the drawable
    PASS_RENDER_TARGET, // draw_vertices() into a RenderTarget (begin_render_target_pass)
    PASS_GPU            // gpu_begin_pass()
} PassKind;

static SDL_Window* window;
static SDL_MetalView metal_view;
static CAMetalLayer* layer;
static int drawable_width;
static int drawable_height;

static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static char gpu_name[128];

static id<MTLRenderPipelineState> sprite_pipeline;        // the window : BGRA8
static id<MTLRenderPipelineState> sprite_target_pipeline; // render targets : RGBA8
static id<MTLDepthStencilState> no_depth_state;
static id<MTLSamplerState> samplers[GPU_SAMPLER_COUNT];
static id<MTLFence> pass_fence;

// The bindless tables (argument buffers), and their shared index allocator. Indices freed by
// destroy_texture() & co are reused once the GPU is done with what they held.
static id<MTLBuffer> texture_table;
static id<MTLBuffer> texture_ms_table;
static id<MTLBuffer> buffer_table;
static id<MTLBuffer> tlas_table;
static uint32_t next_index;
static uint32_t free_indices[METAL_BINDLESS_CAPACITY];
static uint32_t free_index_count;
static int tables_full_reported; // since an index was last freed

// Residency of everything the tables reference : a residency set where the OS has them (macOS 15), else
// the list of every resource, declared to each render encoder.
static id residency_set; // id<MTLResidencySet>
static int residency_dirty;
static id<MTLResource>* residents;
static int resident_count;
static int resident_capacity;

// Objects destroyed while the GPU may still use them : released once every command buffer committed
// before their destruction has completed (and the one being recorded, hence + 1).
typedef struct
{
    id<MTLResource> object;
    uint32_t index; // its slot in the bindless tables, NO_INDEX if none
    uint64_t serial;
} PendingRelease;

static PendingRelease* pending_releases;
static int pending_release_count;
static int pending_release_capacity;
static uint64_t committed_serial; // frame command buffers committed so far
static uint64_t completed_serial; // ... and known to have completed

// The frame being recorded, and what's in flight.
static int frame_index;
static int in_frame;
static id<MTLCommandBuffer> command_buffer;
static id<MTLCommandBuffer> frame_command_buffers[FRAME_COUNT]; // the last one committed from each slot
static uint64_t frame_serials[FRAME_COUNT];
static id<CAMetalDrawable> drawable;
static int window_pass_started; // the drawable was cleared this frame : later window passes keep it
static float last_gpu_frame_ms = -1.0f;

static id<MTLBuffer> vertex_buffers[FRAME_COUNT];
static uint32_t vertex_write_offset; // in Vertex units, within the current frame's buffer
static int vertex_buffer_full_reported;

// Render target passes are synchronous (see end_render_target_pass), so one buffer is enough.
static id<MTLCommandBuffer> render_target_command_buffer;
static id<MTLBuffer> render_target_vertex_buffer;
static uint32_t render_target_vertex_write_offset;

// The open render encoder, whichever pass it belongs to.
static id<MTLRenderCommandEncoder> encoder;
static PassKind pass_kind;
static int pass_width;
static int pass_height;

// set_scissor()'s rectangle, kept to apply it to a window pass that hasn't started yet. Metal refuses a
// rectangle outside the attachments, and an empty one : those skip the draws instead.
static int scissor_x, scissor_y, scissor_width, scissor_height;
static int scissor_empty;

static Texture* built_in_white_texture;

static id<MTLBuffer> gpu_frame_buffers[FRAME_COUNT];
static uint32_t gpu_frame_buffer_indices[FRAME_COUNT];
static uint32_t gpu_frame_offset;
static uint8_t push_constants[GPU_MAX_PUSH_CONSTANTS];

// Hardware ray tracing : one top-level structure per frame in flight, of a fixed capacity.
static int raytracing;
static id<MTLAccelerationStructure> tlas[FRAME_COUNT];
static id<MTLBuffer> tlas_scratch[FRAME_COUNT];
static id<MTLBuffer> tlas_instances[FRAME_COUNT];
static uint64_t ray_scene_stamp;

typedef struct
{
    char name[64];
    id<MTLFunction> function;
} CachedFunction;

static CachedFunction cached_functions[MAX_CACHED_FUNCTIONS];
static int cached_function_count;

void metal_wait_renderer_idle(void);
void metal_destroy_texture(Texture* texture);

// --- Bindless tables, residency, deferred releases ----------------------------------------------

static uint32_t allocate_index(void)
{
    if (free_index_count > 0)
    {
        return free_indices[--free_index_count];
    }

    if (next_index >= METAL_BINDLESS_CAPACITY)
    {
        if (!tables_full_reported)
        {
            printf("The Metal bindless tables are full (%d entries) : textures and buffers can't be created.\n", METAL_BINDLESS_CAPACITY);
            tables_full_reported = 1;
        }

        return NO_INDEX;
    }

    return next_index++;
}

static void write_texture_entry(uint32_t index, id<MTLTexture> texture, int multisampled)
{
    MTLResourceID* table = (MTLResourceID*)(multisampled ? texture_ms_table : texture_table).contents;
    table[index] = texture.gpuResourceID;
}

static void write_buffer_entry(uint32_t index, id<MTLBuffer> buffer)
{
    uint64_t* table = (uint64_t*)buffer_table.contents;
    table[index] = buffer.gpuAddress;
}

static void make_resident(id<MTLResource> resource)
{
    if (residency_set)
    {
        if (@available(macOS 15.0, *))
        {
            [(id<MTLResidencySet>)residency_set addAllocation:resource];
            residency_dirty = 1;
        }

        return;
    }

    if (resident_count == resident_capacity)
    {
        resident_capacity = resident_capacity ? resident_capacity * 2 : 256;
        residents = SDL_realloc(residents, sizeof(id<MTLResource>) * (size_t)resident_capacity);
    }

    residents[resident_count++] = resource;
}

static void evict(id<MTLResource> resource)
{
    if (residency_set)
    {
        if (@available(macOS 15.0, *))
        {
            [(id<MTLResidencySet>)residency_set removeAllocation:resource];
            residency_dirty = 1;
        }

        return;
    }

    for (int i = 0; i < resident_count; i++)
    {
        if (residents[i] == resource)
        {
            residents[i] = residents[--resident_count];
            return;
        }
    }
}

// Before committing a command buffer : what it references must be in the set by then.
static void commit_residency(void)
{
    if (residency_set && residency_dirty)
    {
        if (@available(macOS 15.0, *))
        {
            [(id<MTLResidencySet>)residency_set commit];
        }

        residency_dirty = 0;
    }
}

static void declare_residents(id<MTLRenderCommandEncoder> render_encoder)
{
    if (!residency_set && resident_count > 0)
    {
        [render_encoder useResources:residents count:(NSUInteger)resident_count usage:MTLResourceUsageRead
                              stages:MTLRenderStageVertex | MTLRenderStageFragment];
    }
}

// Releases `object`, a resource made resident, and frees `index` once the GPU can't be using them.
static void release_later(id<MTLResource> object, uint32_t index)
{
    if (pending_release_count == pending_release_capacity)
    {
        pending_release_capacity = pending_release_capacity ? pending_release_capacity * 2 : 64;
        pending_releases = SDL_realloc(pending_releases, sizeof(PendingRelease) * (size_t)pending_release_capacity);
    }

    PendingRelease* release = &pending_releases[pending_release_count++];
    release->object = object;
    release->index = index;
    release->serial = committed_serial + 1; // the frame being recorded (or the next) may use it too
}

static void collect_releases(int everything)
{
    int kept = 0;

    for (int i = 0; i < pending_release_count; i++)
    {
        PendingRelease release = pending_releases[i];

        if (!everything && release.serial > completed_serial)
        {
            pending_releases[kept++] = release;
            continue;
        }

        if (release.object)
        {
            evict(release.object);
            [release.object release];
        }

        if (release.index != NO_INDEX)
        {
            free_indices[free_index_count++] = release.index;
            tables_full_reported = 0;
        }
    }

    pending_release_count = kept;
}

// --- Command buffers -----------------------------------------------------------------------------

static id<MTLCommandBuffer> new_command_buffer(void)
{
    return [[queue commandBuffer] retain];
}

// Submits a command buffer of its own and waits for it : uploads, readbacks, render target passes.
static int submit_and_wait(id<MTLCommandBuffer> buffer)
{
    commit_residency();
    [buffer commit];
    [buffer waitUntilCompleted];

    int ok = buffer.status == MTLCommandBufferStatusCompleted;

    if (!ok)
    {
        printf("A Metal command buffer failed: %s\n", buffer.error ? buffer.error.localizedDescription.UTF8String : "unknown error");
    }

    [buffer release];
    return ok;
}

// Ends the open render encoder : later passes wait for what it wrote.
static void end_encoder(void)
{
    if (!encoder)
    {
        return;
    }

    [encoder updateFence:pass_fence afterStages:MTLRenderStageFragment];
    [encoder endEncoding];
    [encoder release];
    encoder = nil;
    pass_kind = PASS_NONE;
}

static void begin_encoder(id<MTLCommandBuffer> buffer, MTLRenderPassDescriptor* descriptor, PassKind kind, int width, int height)
{
    encoder = [[buffer renderCommandEncoderWithDescriptor:descriptor] retain];
    pass_kind = kind;
    pass_width = width;
    pass_height = height;

    [encoder waitForFence:pass_fence beforeStages:MTLRenderStageVertex];
    declare_residents(encoder);

    MTLViewport viewport = { 0.0, 0.0, (double)width, (double)height, 0.0, 1.0 };
    [encoder setViewport:viewport];
}

static void apply_scissor(void)
{
    int x = SDL_min(scissor_x, pass_width);
    int y = SDL_min(scissor_y, pass_height);
    int width = SDL_min(scissor_width, pass_width - x);
    int height = SDL_min(scissor_height, pass_height - y);

    scissor_empty = width <= 0 || height <= 0;

    if (encoder && !scissor_empty)
    {
        MTLScissorRect rect = { (NSUInteger)x, (NSUInteger)y, (NSUInteger)width, (NSUInteger)height };
        [encoder setScissorRect:rect];
    }
}

static void reset_scissor(void)
{
    scissor_x = 0;
    scissor_y = 0;
    scissor_width = INT32_MAX / 2;
    scissor_height = INT32_MAX / 2;
}

// What draw_vertices() needs, on a pass that just started.
static void bind_sprite_state(id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vertex_buffer, int width, int height)
{
    [encoder setRenderPipelineState:pipeline];
    [encoder setDepthStencilState:no_depth_state];
    [encoder setCullMode:MTLCullModeNone];

    ScreenTransform transform = screen_transform_for_size((float)width, (float)height);
    [encoder setVertexBytes:&transform length:sizeof(transform) atIndex:SPRITE_TRANSFORM_INDEX];
    [encoder setVertexBuffer:vertex_buffer offset:0 atIndex:SPRITE_VERTICES_INDEX];
    [encoder setFragmentSamplerState:samplers[GPU_SAMPLER_POINT_CLAMP] atIndex:0];

    apply_scissor();
}

// The window's pass starts with its first draw, after the frame's GPU passes : it clears the drawable the
// first time, and keeps its contents if a GPU pass interrupted it.
static int ensure_window_pass(void)
{
    if (pass_kind == PASS_WINDOW)
    {
        return 1;
    }

    end_encoder();

    if (!drawable)
    {
        drawable = [[layer nextDrawable] retain];

        if (!drawable)
        {
            return 0;
        }
    }

    MTLRenderPassDescriptor* descriptor = [MTLRenderPassDescriptor renderPassDescriptor];
    descriptor.colorAttachments[0].texture = drawable.texture;
    descriptor.colorAttachments[0].loadAction = window_pass_started ? MTLLoadActionLoad : MTLLoadActionClear;
    descriptor.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    descriptor.colorAttachments[0].storeAction = MTLStoreActionStore;

    begin_encoder(command_buffer, descriptor, PASS_WINDOW, (int)drawable.texture.width, (int)drawable.texture.height);
    bind_sprite_state(sprite_pipeline, vertex_buffers[frame_index], pass_width, pass_height);
    window_pass_started = 1;

    return 1;
}

// --- Shaders ------------------------------------------------------------------------------------

// The only entry point of shaders/<name>.metal, compiled the first time it's asked for.
static id<MTLFunction> load_function(const char* name)
{
    for (int i = 0; i < cached_function_count; i++)
    {
        if (SDL_strcmp(cached_functions[i].name, name) == 0)
        {
            return cached_functions[i].function;
        }
    }

    size_t size = 0;
    void* data = renderer_load_shader(name, ".metal", &size);

    if (!data)
    {
        printf("Could not load the Metal shader '%s': %s\n", name, SDL_GetError());
        return nil;
    }

    NSString* source = [[NSString alloc] initWithBytes:data length:size encoding:NSUTF8StringEncoding];
    SDL_free(data);

    // IEEE floating point, as the shaders get from dxc and in SPIR-V : Metal's default fast math assumes
    // no NaN nor infinity, which the shaders rely on here and there (sky, TAA).
    MTLCompileOptions* options = [[MTLCompileOptions alloc] init];
    options.languageVersion = MTLLanguageVersion3_0;

    if (@available(macOS 15.0, *))
    {
        options.mathMode = MTLMathModeSafe;
    }
    else
    {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations" // mathMode's predecessor, for macOS 13 and 14
        options.fastMathEnabled = NO;
#pragma clang diagnostic pop
    }

    NSError* error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:options error:&error];
    [options release];
    [source release];

    if (!library)
    {
        printf("Could not compile the Metal shader '%s':\n%s\n", name, error ? error.localizedDescription.UTF8String : "unknown error");
        return nil;
    }

    NSArray<NSString*>* names = library.functionNames;
    id<MTLFunction> function = names.count > 0 ? [library newFunctionWithName:names[0]] : nil;
    [library release];

    if (!function)
    {
        printf("The Metal shader '%s' has no entry point.\n", name);
        return nil;
    }

    if (cached_function_count < MAX_CACHED_FUNCTIONS)
    {
        SDL_strlcpy(cached_functions[cached_function_count].name, name, sizeof(cached_functions[0].name));
        cached_functions[cached_function_count].function = function;
        cached_function_count++;
    }
    else
    {
        [function autorelease]; // not kept : the caller makes its pipeline with it, then it's gone
    }

    DEBUG_LOG("[metal] shader compiled: %s\n", name);

    return function;
}

static MTLPixelFormat to_pixel_format(GpuFormat format)
{
    switch (format)
    {
    case GPU_FORMAT_RGBA8: return MTLPixelFormatRGBA8Unorm;
    case GPU_FORMAT_RGBA8_SRGB: return MTLPixelFormatRGBA8Unorm_sRGB;
    case GPU_FORMAT_RGBA16F: return MTLPixelFormatRGBA16Float;
    case GPU_FORMAT_RGBA32F: return MTLPixelFormatRGBA32Float;
    case GPU_FORMAT_RG16F: return MTLPixelFormatRG16Float;
    case GPU_FORMAT_R16F: return MTLPixelFormatR16Float;
    case GPU_FORMAT_R32F: return MTLPixelFormatR32Float;
    case GPU_FORMAT_RG32F: return MTLPixelFormatRG32Float;
    case GPU_FORMAT_R8: return MTLPixelFormatR8Unorm;
    case GPU_FORMAT_D32: return MTLPixelFormatDepth32Float;
    case GPU_FORMAT_BC1: return MTLPixelFormatBC1_RGBA;
    case GPU_FORMAT_BC1_SRGB: return MTLPixelFormatBC1_RGBA_sRGB;
    case GPU_FORMAT_BC3: return MTLPixelFormatBC3_RGBA;
    case GPU_FORMAT_BC3_SRGB: return MTLPixelFormatBC3_RGBA_sRGB;
    case GPU_FORMAT_BC5: return MTLPixelFormatBC5_RGUnorm;
    default: return MTLPixelFormatInvalid;
    }
}

static id<MTLRenderPipelineState> create_sprite_pipeline(MTLPixelFormat format)
{
    id<MTLFunction> vertex_function = load_function("sprite.vert");
    id<MTLFunction> fragment_function = load_function("sprite.frag");

    if (!vertex_function || !fragment_function)
    {
        return nil;
    }

    MTLVertexDescriptor* vertex_descriptor = [MTLVertexDescriptor vertexDescriptor];
    vertex_descriptor.attributes[0].format = MTLVertexFormatFloat2;
    vertex_descriptor.attributes[0].offset = offsetof(Vertex, x);
    vertex_descriptor.attributes[0].bufferIndex = SPRITE_VERTICES_INDEX;
    vertex_descriptor.attributes[1].format = MTLVertexFormatFloat2;
    vertex_descriptor.attributes[1].offset = offsetof(Vertex, u);
    vertex_descriptor.attributes[1].bufferIndex = SPRITE_VERTICES_INDEX;
    vertex_descriptor.attributes[2].format = MTLVertexFormatFloat4;
    vertex_descriptor.attributes[2].offset = offsetof(Vertex, r);
    vertex_descriptor.attributes[2].bufferIndex = SPRITE_VERTICES_INDEX;
    vertex_descriptor.layouts[SPRITE_VERTICES_INDEX].stride = sizeof(Vertex);

    MTLRenderPipelineDescriptor* descriptor = [[MTLRenderPipelineDescriptor alloc] init];
    descriptor.vertexFunction = vertex_function;
    descriptor.fragmentFunction = fragment_function;
    descriptor.vertexDescriptor = vertex_descriptor;

    MTLRenderPipelineColorAttachmentDescriptor* color = descriptor.colorAttachments[0];
    color.pixelFormat = format;
    color.blendingEnabled = YES;
    color.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    color.rgbBlendOperation = MTLBlendOperationAdd;
    color.sourceAlphaBlendFactor = MTLBlendFactorOne;
    color.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    color.alphaBlendOperation = MTLBlendOperationAdd;

    NSError* error = nil;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    [descriptor release];

    if (!pipeline)
    {
        printf("Could not create the Metal sprite pipeline: %s\n", error ? error.localizedDescription.UTF8String : "unknown error");
    }

    return pipeline;
}

// --- Textures -----------------------------------------------------------------------------------

// Copies every level of `desc` into `texture`, through a staging buffer : rows of blocks for compressed
// formats, tightly packed, as gpu.h describes them.
static int upload_levels(id<MTLTexture> texture, const GpuTextureDesc* desc)
{
    size_t total = 0;

    for (int mip = 0; mip < desc->mip_count; mip++)
    {
        total += gpu_format_level_size(desc->format, SDL_max(1, desc->width >> mip), SDL_max(1, desc->height >> mip));
    }

    id<MTLBuffer> staging = [device newBufferWithLength:total options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];

    if (!staging)
    {
        printf("Could not create a Metal staging buffer (%zu bytes).\n", total);
        return 0;
    }

    id<MTLCommandBuffer> buffer = new_command_buffer();
    id<MTLBlitCommandEncoder> blit = [buffer blitCommandEncoder];
    size_t offset = 0;

    for (int mip = 0; mip < desc->mip_count; mip++)
    {
        int width = SDL_max(1, desc->width >> mip);
        int height = SDL_max(1, desc->height >> mip);
        size_t size = gpu_format_level_size(desc->format, width, height);

        SDL_memcpy((uint8_t*)staging.contents + offset, desc->mips[mip] ? desc->mips[mip] : desc->mips[0], size);

        [blit copyFromBuffer:staging
                sourceOffset:offset
           sourceBytesPerRow:gpu_format_level_size(desc->format, width, 1)
         sourceBytesPerImage:size
                  sourceSize:MTLSizeMake((NSUInteger)width, (NSUInteger)height, 1)
                   toTexture:texture
            destinationSlice:0
            destinationLevel:(NSUInteger)mip
           destinationOrigin:MTLOriginMake(0, 0, 0)];

        offset += size;
    }

    [blit endEncoding];
    int ok = submit_and_wait(buffer);
    [staging release];

    return ok;
}

static int init_texture(Texture* texture, const GpuTextureDesc* desc)
{
    MTLPixelFormat format = to_pixel_format(desc->format);

    if (format == MTLPixelFormatInvalid)
    {
        return 0;
    }

    texture->width = desc->width;
    texture->height = desc->height;
    texture->format = desc->format;
    texture->samples = SDL_max(1, desc->samples);
    texture->index = NO_INDEX;

    MTLTextureDescriptor* descriptor = [[MTLTextureDescriptor alloc] init];
    descriptor.textureType = texture->samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
    descriptor.pixelFormat = format;
    descriptor.width = (NSUInteger)desc->width;
    descriptor.height = (NSUInteger)desc->height;
    descriptor.mipmapLevelCount = texture->samples > 1 ? 1 : (NSUInteger)desc->mip_count;
    descriptor.sampleCount = (NSUInteger)texture->samples;
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.usage = MTLTextureUsageShaderRead;

    if (desc->usage & (GPU_USAGE_RENDER_TARGET | GPU_USAGE_DEPTH_TARGET))
    {
        descriptor.usage |= MTLTextureUsageRenderTarget;
    }

    texture->texture = [device newTextureWithDescriptor:descriptor];
    [descriptor release];

    if (!texture->texture)
    {
        printf("Could not create a Metal texture (%dx%d).\n", desc->width, desc->height);
        return 0;
    }

    if (desc->mips[0] && !upload_levels(texture->texture, desc))
    {
        [texture->texture release];
        texture->texture = nil;
        return 0;
    }

    texture->index = allocate_index();

    if (texture->index == NO_INDEX)
    {
        [texture->texture release];
        texture->texture = nil;
        return 0;
    }

    write_texture_entry(texture->index, texture->texture, texture->samples > 1);
    make_resident(texture->texture);

    return 1;
}

static Texture* create_rgba8_texture(const void* pixels, int width, int height)
{
    GpuTextureDesc desc;
    SDL_zero(desc);
    desc.width = width;
    desc.height = height;
    desc.mip_count = 1;
    desc.format = GPU_FORMAT_RGBA8;
    desc.usage = GPU_USAGE_SAMPLED;
    desc.mips[0] = pixels;

    Texture* texture = SDL_calloc(1, sizeof(Texture));

    @autoreleasepool
    {
        if (!init_texture(texture, &desc))
        {
            SDL_free(texture);
            return NULL;
        }
    }

    return texture;
}

void metal_destroy_texture(Texture* texture)
{
    if (!texture || texture == built_in_white_texture)
    {
        return;
    }

    release_later(texture->texture, texture->index);
    SDL_free(texture);
}

Texture* metal_create_texture_from_pixels(const void* rgba_pixels, int width, int height)
{
    return create_rgba8_texture(rgba_pixels, width, height);
}

void metal_texture_get_size(Texture* texture, int* out_width, int* out_height)
{
    *out_width = texture->width;
    *out_height = texture->height;
}

Texture* metal_white_texture(void)
{
    return built_in_white_texture;
}

// --- Render targets (renderer.h) ----------------------------------------------------------------

RenderTarget* metal_create_render_target(int width, int height)
{
    GpuTextureDesc desc;
    SDL_zero(desc);
    desc.width = width;
    desc.height = height;
    desc.mip_count = 1;
    desc.format = GPU_FORMAT_RGBA8;
    desc.usage = GPU_USAGE_SAMPLED | GPU_USAGE_RENDER_TARGET;

    RenderTarget* target = SDL_calloc(1, sizeof(RenderTarget));

    @autoreleasepool
    {
        if (!init_texture(&target->texture, &desc))
        {
            SDL_free(target);
            return NULL;
        }
    }

    DEBUG_LOG("[metal] render target created: %dx%d\n", width, height);

    return target;
}

void metal_destroy_render_target(RenderTarget* target)
{
    if (!target)
    {
        return;
    }

    release_later(target->texture.texture, target->texture.index);
    SDL_free(target);

    DEBUG_LOG("[metal] render target destroyed\n");
}

Texture* metal_render_target_texture(RenderTarget* target)
{
    return &target->texture;
}

int metal_begin_render_target_pass(RenderTarget* target)
{
    if (!target)
    {
        return 0;
    }

    @autoreleasepool
    {
        render_target_command_buffer = new_command_buffer();

        MTLRenderPassDescriptor* descriptor = [MTLRenderPassDescriptor renderPassDescriptor];
        descriptor.colorAttachments[0].texture = target->texture.texture;
        descriptor.colorAttachments[0].loadAction = MTLLoadActionClear;
        descriptor.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        descriptor.colorAttachments[0].storeAction = MTLStoreActionStore;

        render_target_vertex_write_offset = 0;
        reset_scissor();
        begin_encoder(render_target_command_buffer, descriptor, PASS_RENDER_TARGET, target->texture.width, target->texture.height);
        bind_sprite_state(sprite_target_pipeline, render_target_vertex_buffer, target->texture.width, target->texture.height);
    }

    return 1;
}

void metal_end_render_target_pass(void)
{
    @autoreleasepool
    {
        end_encoder();
        submit_and_wait(render_target_command_buffer);
        render_target_command_buffer = nil;
        reset_scissor();
    }
}

// --- Frames -------------------------------------------------------------------------------------

int metal_begin_frame(void)
{
    @autoreleasepool
    {
        // The slot's previous frame : done before its buffers are written again.
        id<MTLCommandBuffer> previous = frame_command_buffers[frame_index];

        if (previous)
        {
            [previous waitUntilCompleted];

            if (previous.GPUEndTime > previous.GPUStartTime)
            {
                last_gpu_frame_ms = (float)((previous.GPUEndTime - previous.GPUStartTime) * 1000.0);
            }

            completed_serial = SDL_max(completed_serial, frame_serials[frame_index]);
            [previous release];
            frame_command_buffers[frame_index] = nil;
        }

        collect_releases(0);

        int width = 0;
        int height = 0;
        SDL_GetWindowSizeInPixels(window, &width, &height);

        if (width <= 0 || height <= 0)
        {
            return 0; // minimized
        }

        if (width != drawable_width || height != drawable_height)
        {
            layer.drawableSize = CGSizeMake((CGFloat)width, (CGFloat)height);
            drawable_width = width;
            drawable_height = height;
            DEBUG_LOG("[metal] drawable resized: %dx%d\n", width, height);
        }

        command_buffer = new_command_buffer();
        vertex_write_offset = 0;
        vertex_buffer_full_reported = 0;
        gpu_frame_offset = 0;
        window_pass_started = 0;
        reset_scissor();
        in_frame = 1;
    }

    return 1;
}

void metal_draw_vertices(const Vertex* vertices, int vertex_count, Texture* texture)
{
    if (vertex_count <= 0 || !texture)
    {
        return;
    }

    int to_target = pass_kind == PASS_RENDER_TARGET;

    if (!to_target)
    {
        if (!in_frame)
        {
            return;
        }

        @autoreleasepool
        {
            if (!ensure_window_pass())
            {
                return;
            }
        }
    }

    if (scissor_empty)
    {
        return;
    }

    id<MTLBuffer> vertex_buffer = to_target ? render_target_vertex_buffer : vertex_buffers[frame_index];
    uint32_t* write_offset = to_target ? &render_target_vertex_write_offset : &vertex_write_offset;

    if (*write_offset + (uint32_t)vertex_count > VERTEX_BUFFER_SIZE / sizeof(Vertex))
    {
        // Once per frame : a full buffer usually drops many draws in a row.
        if (!vertex_buffer_full_reported)
        {
            printf("Metal vertex buffer is full this frame : draw calls are dropped.\n");
            vertex_buffer_full_reported = 1;
        }

        return;
    }

    SDL_memcpy((Vertex*)vertex_buffer.contents + *write_offset, vertices, sizeof(Vertex) * (size_t)vertex_count);

    [encoder setVertexBufferOffset:(NSUInteger)*write_offset * sizeof(Vertex) atIndex:SPRITE_VERTICES_INDEX];
    [encoder setFragmentTexture:texture->texture atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:(NSUInteger)vertex_count];

    *write_offset += (uint32_t)vertex_count;
}

void metal_set_scissor(int x, int y, int width, int height)
{
    scissor_x = x;
    scissor_y = y;
    scissor_width = width;
    scissor_height = height;

    if (pass_kind == PASS_WINDOW || pass_kind == PASS_RENDER_TARGET)
    {
        apply_scissor();
    }
}

void metal_end_frame(void)
{
    if (!in_frame)
    {
        return;
    }

    @autoreleasepool
    {
        ensure_window_pass(); // clears the drawable if nothing was drawn
        end_encoder();

        if (drawable)
        {
            [command_buffer presentDrawable:drawable];
            [drawable release];
            drawable = nil;
        }

        commit_residency();
        [command_buffer commit];

        committed_serial++;
        frame_serials[frame_index] = committed_serial;
        frame_command_buffers[frame_index] = command_buffer;
        command_buffer = nil;

        frame_index = (frame_index + 1) % FRAME_COUNT;
        in_frame = 0;
    }
}

void metal_wait_renderer_idle(void)
{
    if (!queue)
    {
        return;
    }

    @autoreleasepool
    {
        // The queue runs command buffers in order : once an empty one completes, all those before have.
        id<MTLCommandBuffer> buffer = new_command_buffer();
        submit_and_wait(buffer);
        completed_serial = committed_serial;
    }
}

static void metal_get_stats(RendererStats* stats)
{
    stats->backend = "Metal";
    SDL_strlcpy(stats->gpu_name, gpu_name, sizeof(stats->gpu_name));
    stats->gpu_frame_ms = last_gpu_frame_ms;

    if (device)
    {
        stats->vram_used = (unsigned long long)device.currentAllocatedSize;
        stats->vram_budget = (unsigned long long)device.recommendedMaxWorkingSetSize;
    }
}

// --- Meshes and buffers -------------------------------------------------------------------------

// Device memory is the system's on Apple silicon : a shared buffer is read by the GPU at full speed.
static id<MTLBuffer> create_table_buffer(const void* data, size_t size, uint32_t* out_index)
{
    id<MTLBuffer> buffer = [device newBufferWithBytes:data length:size options:MTLResourceStorageModeShared];

    if (!buffer)
    {
        return nil;
    }

    *out_index = allocate_index();

    if (*out_index == NO_INDEX)
    {
        [buffer release];
        return nil;
    }

    write_buffer_entry(*out_index, buffer);
    make_resident(buffer);

    return buffer;
}

Mesh* metal_create_mesh(const MeshVertex* vertices, int vertex_count, const uint32_t* indices, int index_count)
{
    Mesh* mesh = SDL_calloc(1, sizeof(Mesh));
    mesh->vertices_index = NO_INDEX;
    mesh->indices_index = NO_INDEX;

    mesh->vertex_buffer = create_table_buffer(vertices, sizeof(MeshVertex) * (size_t)vertex_count, &mesh->vertices_index);
    mesh->index_buffer = create_table_buffer(indices, sizeof(uint32_t) * (size_t)index_count, &mesh->indices_index);

    if (!mesh->vertex_buffer || !mesh->index_buffer)
    {
        printf("Could not create the Metal mesh buffers.\n");

        if (mesh->vertex_buffer)
        {
            release_later(mesh->vertex_buffer, mesh->vertices_index);
        }

        if (mesh->index_buffer)
        {
            release_later(mesh->index_buffer, mesh->indices_index);
        }

        SDL_free(mesh);
        return NULL;
    }

    return mesh;
}

void metal_destroy_mesh(Mesh* mesh)
{
    for (int i = 0; i < mesh->blas_count; i++)
    {
        release_later(mesh->blas[i].structure, NO_INDEX);
    }

    SDL_free(mesh->blas);
    release_later(mesh->vertex_buffer, mesh->vertices_index);
    release_later(mesh->index_buffer, mesh->indices_index);
    SDL_free(mesh);
}

// --- GPU layer (gpu.h) --------------------------------------------------------------------------

// Metal 3 (argument buffers written by the CPU, gpuResourceID / gpuAddress) : every Apple silicon Mac,
// and the recent AMD and Intel GPUs of Intel Macs.
int metal_gpu_supported(void)
{
    return [device supportsFamily:MTLGPUFamilyMetal3] && device.argumentBuffersSupport == MTLArgumentBuffersTier2;
}

int metal_gpu_format_supported(GpuFormat format)
{
    if (gpu_format_is_compressed(format))
    {
        return device.supportsBCTextureCompression;
    }

    return to_pixel_format(format) != MTLPixelFormatInvalid;
}

Texture* metal_gpu_create_texture(const GpuTextureDesc* desc)
{
    Texture* texture = SDL_calloc(1, sizeof(Texture));

    @autoreleasepool
    {
        if (!init_texture(texture, desc))
        {
            SDL_free(texture);
            return NULL;
        }
    }

    return texture;
}

uint32_t metal_gpu_texture_index(Texture* texture)
{
    return texture->index;
}

int metal_gpu_texture_level_count(Texture* texture)
{
    return (int)texture->texture.mipmapLevelCount;
}

Texture* metal_gpu_resize_texture(Texture* source, int added)
{
    GpuTextureDesc desc;
    SDL_zero(desc);
    desc.width = added > 0 ? source->width << added : SDL_max(1, source->width >> -added);
    desc.height = added > 0 ? source->height << added : SDL_max(1, source->height >> -added);
    desc.mip_count = metal_gpu_texture_level_count(source) + added;
    desc.format = source->format;
    desc.usage = GPU_USAGE_SAMPLED;
    Texture* texture = metal_gpu_create_texture(&desc);

    if (!texture)
    {
        return NULL;
    }

    @autoreleasepool
    {
        id<MTLCommandBuffer> buffer = new_command_buffer();
        id<MTLBlitCommandEncoder> blit = [buffer blitCommandEncoder];

        for (int level = SDL_max(0, added); level < desc.mip_count; level++)
        {
            [blit copyFromTexture:source->texture
                      sourceSlice:0
                      sourceLevel:(NSUInteger)(level - added)
                     sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake((NSUInteger)SDL_max(1, desc.width >> level), (NSUInteger)SDL_max(1, desc.height >> level), 1)
                        toTexture:texture->texture
                 destinationSlice:0
                 destinationLevel:(NSUInteger)level
                destinationOrigin:MTLOriginMake(0, 0, 0)];
        }

        [blit endEncoding];
        submit_and_wait(buffer);
    }

    return texture;
}

int metal_gpu_write_texture(Texture* texture, int level, int first_row, int row_count, const void* rows)
{
    int width = SDL_max(1, texture->width >> level);
    int height = SDL_max(1, texture->height >> level);
    int block = gpu_format_is_compressed(texture->format) ? 4 : 1;
    size_t row_size = gpu_format_level_size(texture->format, width, block);
    int ok = 0;

    if (first_row < 0 || first_row + row_count > (height + block - 1) / block)
    {
        return 0;
    }

    @autoreleasepool
    {
        id<MTLBuffer> staging = [device newBufferWithBytes:rows length:row_size * (size_t)row_count options:MTLResourceStorageModeShared];

        if (staging)
        {
            id<MTLCommandBuffer> buffer = new_command_buffer();
            id<MTLBlitCommandEncoder> blit = [buffer blitCommandEncoder];

            [blit copyFromBuffer:staging
                    sourceOffset:0
               sourceBytesPerRow:row_size
             sourceBytesPerImage:row_size * (size_t)row_count
                      sourceSize:MTLSizeMake((NSUInteger)width, (NSUInteger)SDL_min(row_count * block, height - first_row * block), 1)
                       toTexture:texture->texture
                destinationSlice:0
                destinationLevel:(NSUInteger)level
               destinationOrigin:MTLOriginMake(0, (NSUInteger)(first_row * block), 0)];

            [blit endEncoding];
            ok = submit_and_wait(buffer);
            [staging release];
        }
    }

    return ok;
}

void metal_gpu_swap_textures(Texture* a, Texture* b)
{
    Texture held = *a;
    *a = *b;
    *b = held;
}

// Shared memory : the CPU copies what's there, and writes the rest where it goes.
static id<MTLBuffer> resize_table_buffer(id<MTLBuffer> source, size_t size, uint32_t* out_index)
{
    id<MTLBuffer> buffer = [device newBufferWithLength:size options:MTLResourceStorageModeShared];
    *out_index = buffer ? allocate_index() : NO_INDEX;

    if (*out_index == NO_INDEX)
    {
        [buffer release];
        return nil;
    }

    SDL_memcpy(buffer.contents, source.contents, SDL_min(size, (size_t)source.length));
    write_buffer_entry(*out_index, buffer);
    make_resident(buffer);
    return buffer;
}

Mesh* metal_gpu_resize_mesh(Mesh* source, int vertex_count, int index_count)
{
    Mesh* mesh = SDL_calloc(1, sizeof(Mesh));
    mesh->vertex_buffer = resize_table_buffer(source->vertex_buffer, sizeof(MeshVertex) * (size_t)vertex_count, &mesh->vertices_index);
    mesh->index_buffer = mesh->vertex_buffer ? resize_table_buffer(source->index_buffer, sizeof(uint32_t) * (size_t)index_count, &mesh->indices_index) : nil;

    if (!mesh->index_buffer)
    {
        printf("Could not create the Metal mesh buffers.\n");

        if (mesh->vertex_buffer)
        {
            release_later(mesh->vertex_buffer, mesh->vertices_index);
        }

        SDL_free(mesh);
        return NULL;
    }

    return mesh;
}

int metal_gpu_write_mesh(Mesh* mesh, int first_vertex, const MeshVertex* vertices, int vertex_count, int first_index, const uint32_t* indices,
    int index_count)
{
    SDL_memcpy((MeshVertex*)mesh->vertex_buffer.contents + first_vertex, vertices, sizeof(MeshVertex) * (size_t)vertex_count);
    SDL_memcpy((uint32_t*)mesh->index_buffer.contents + first_index, indices, sizeof(uint32_t) * (size_t)index_count);
    return 1;
}

void metal_gpu_swap_meshes(Mesh* a, Mesh* b)
{
    Mesh held = *a;
    *a = *b;
    *b = held;
}

int metal_gpu_read_texture(Texture* texture, void* out_pixels, size_t size)
{
    if (texture->format == GPU_FORMAT_D32 || texture->samples > 1 || gpu_format_is_compressed(texture->format))
    {
        return 0;
    }

    size_t row_size = gpu_format_level_size(texture->format, texture->width, 1);
    size_t total = row_size * (size_t)texture->height;

    if (size < total)
    {
        return 0;
    }

    int ok = 0;

    @autoreleasepool
    {
        metal_wait_renderer_idle();

        id<MTLBuffer> readback = [device newBufferWithLength:total options:MTLResourceStorageModeShared];

        if (!readback)
        {
            return 0;
        }

        id<MTLCommandBuffer> buffer = new_command_buffer();
        id<MTLBlitCommandEncoder> blit = [buffer blitCommandEncoder];
        [blit copyFromTexture:texture->texture
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake((NSUInteger)texture->width, (NSUInteger)texture->height, 1)
                     toBuffer:readback
            destinationOffset:0
       destinationBytesPerRow:row_size
     destinationBytesPerImage:total];
        [blit endEncoding];

        ok = submit_and_wait(buffer);

        if (ok)
        {
            SDL_memcpy(out_pixels, readback.contents, total);
        }

        [readback release];
    }

    return ok;
}

GpuBuffer* metal_gpu_create_buffer(const void* data, size_t size)
{
    GpuBuffer* buffer = SDL_calloc(1, sizeof(GpuBuffer));
    buffer->buffer = create_table_buffer(data, size, &buffer->index);

    if (!buffer->buffer)
    {
        printf("Could not create a Metal GPU buffer.\n");
        SDL_free(buffer);
        return NULL;
    }

    return buffer;
}

GpuBuffer* metal_gpu_create_dynamic_buffer(size_t size, void** out_mapped)
{
    id<MTLBuffer> memory = [device newBufferWithLength:size options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
    uint32_t index = memory ? allocate_index() : NO_INDEX;

    if (index == NO_INDEX)
    {
        printf("Could not create a Metal dynamic buffer.\n");
        [memory release];
        return NULL;
    }

    write_buffer_entry(index, memory);
    make_resident(memory);

    GpuBuffer* buffer = SDL_calloc(1, sizeof(GpuBuffer));
    buffer->buffer = memory;
    buffer->index = index;
    *out_mapped = memory.contents;

    return buffer;
}

void metal_gpu_destroy_buffer(GpuBuffer* buffer)
{
    release_later(buffer->buffer, buffer->index);
    SDL_free(buffer);
}

uint32_t metal_gpu_buffer_index(GpuBuffer* buffer)
{
    return buffer->index;
}

uint32_t metal_gpu_mesh_vertices_index(Mesh* mesh)
{
    return mesh->vertices_index;
}

uint32_t metal_gpu_mesh_indices_index(Mesh* mesh)
{
    return mesh->indices_index;
}

GpuFrameAllocation metal_gpu_frame_alloc(size_t size)
{
    GpuFrameAllocation allocation = { NULL, 0, 0 };
    uint32_t aligned = (gpu_frame_offset + 255u) & ~255u;

    if (aligned + size > GPU_FRAME_BUFFER_SIZE)
    {
        return allocation;
    }

    allocation.mapped = (uint8_t*)gpu_frame_buffers[frame_index].contents + aligned;
    allocation.buffer_index = gpu_frame_buffer_indices[frame_index];
    allocation.offset = aligned;
    gpu_frame_offset = aligned + (uint32_t)size;

    return allocation;
}

static void set_blend(MTLRenderPipelineColorAttachmentDescriptor* color, GpuBlend blend)
{
    color.blendingEnabled = blend != GPU_BLEND_NONE;
    color.sourceRGBBlendFactor = blend == GPU_BLEND_ALPHA ? MTLBlendFactorSourceAlpha : MTLBlendFactorOne;
    color.destinationRGBBlendFactor = blend == GPU_BLEND_ADD ? MTLBlendFactorOne :
        blend == GPU_BLEND_ATTENUATE ? MTLBlendFactorSourceAlpha : MTLBlendFactorOneMinusSourceAlpha;
    color.rgbBlendOperation = MTLBlendOperationAdd;
    color.sourceAlphaBlendFactor = MTLBlendFactorOne;
    color.destinationAlphaBlendFactor = MTLBlendFactorOne;
    color.alphaBlendOperation = MTLBlendOperationAdd;
}

GpuPipeline* metal_gpu_create_pipeline(const GpuPipelineDesc* desc)
{
    GpuPipeline* pipeline = NULL;

    @autoreleasepool
    {
        id<MTLFunction> vertex_function = load_function(desc->vertex_shader);
        id<MTLFunction> fragment_function = desc->fragment_shader ? load_function(desc->fragment_shader) : nil;

        if (!vertex_function || (desc->fragment_shader && !fragment_function))
        {
            printf("Could not load the '%s' / '%s' shaders.\n", desc->vertex_shader, desc->fragment_shader ? desc->fragment_shader : "");
            return NULL;
        }

        MTLRenderPipelineDescriptor* descriptor = [[MTLRenderPipelineDescriptor alloc] init];
        descriptor.vertexFunction = vertex_function;
        descriptor.fragmentFunction = fragment_function;
        descriptor.rasterSampleCount = (NSUInteger)SDL_max(1, desc->samples);
        descriptor.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        descriptor.depthAttachmentPixelFormat = to_pixel_format(desc->depth_format);

        for (int i = 0; i < desc->color_count; i++)
        {
            descriptor.colorAttachments[i].pixelFormat = to_pixel_format(desc->color_formats[i]);
            set_blend(descriptor.colorAttachments[i], desc->blend);
        }

        NSError* error = nil;
        id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
        [descriptor release];

        if (!state)
        {
            printf("Could not create the Metal '%s' / '%s' pipeline: %s\n", desc->vertex_shader, desc->fragment_shader ? desc->fragment_shader : "",
                   error ? error.localizedDescription.UTF8String : "unknown error");
            return NULL;
        }

        MTLDepthStencilDescriptor* depth = [[MTLDepthStencilDescriptor alloc] init];
        depth.depthCompareFunction = desc->depth_test && !desc->depth_always ? MTLCompareFunctionLessEqual : MTLCompareFunctionAlways;
        depth.depthWriteEnabled = desc->depth_write ? YES : NO;

        pipeline = SDL_calloc(1, sizeof(GpuPipeline));
        pipeline->state = state;
        pipeline->depth_state = [device newDepthStencilStateWithDescriptor:depth];
        pipeline->cull_mode = desc->cull_back ? MTLCullModeBack : MTLCullModeNone;
        pipeline->depth_bias_constant = desc->depth_bias_constant;
        pipeline->depth_bias_slope = desc->depth_bias_slope;
        [depth release];
    }

    return pipeline;
}

// Right away : a command buffer keeps what was bound on its encoders until it completes.
void metal_gpu_destroy_pipeline(GpuPipeline* pipeline)
{
    [pipeline->state release];
    [pipeline->depth_state release];
    SDL_free(pipeline);
}

static MTLLoadAction to_load_action(GpuLoad load)
{
    switch (load)
    {
    case GPU_LOAD_CLEAR: return MTLLoadActionClear;
    case GPU_LOAD_KEEP: return MTLLoadActionLoad;
    default: return MTLLoadActionDontCare;
    }
}

void metal_gpu_begin_pass(const GpuPassDesc* pass)
{
    @autoreleasepool
    {
        end_encoder(); // the window pass, if anything was drawn into it already

        MTLRenderPassDescriptor* descriptor = [MTLRenderPassDescriptor renderPassDescriptor];
        int width = 0;
        int height = 0;

        for (int i = 0; i < pass->color_count; i++)
        {
            const GpuColorAttachment* color = &pass->colors[i];
            MTLRenderPassColorAttachmentDescriptor* attachment = descriptor.colorAttachments[i];

            attachment.texture = color->texture->texture;
            attachment.loadAction = to_load_action(color->load);
            attachment.clearColor = MTLClearColorMake(color->clear[0], color->clear[1], color->clear[2], color->clear[3]);
            attachment.storeAction = MTLStoreActionStore;
            width = color->texture->width;
            height = color->texture->height;
        }

        if (pass->depth)
        {
            descriptor.depthAttachment.texture = pass->depth->texture;
            descriptor.depthAttachment.loadAction = to_load_action(pass->depth_load);
            descriptor.depthAttachment.clearDepth = pass->depth_clear;
            descriptor.depthAttachment.storeAction = MTLStoreActionStore;
            width = pass->depth->width;
            height = pass->depth->height;
        }

        begin_encoder(command_buffer, descriptor, PASS_GPU, width, height);

        // Clockwise in screen space is the back, as with D3D12 : both have +Y up in clip space.
        [encoder setFrontFacingWinding:MTLWindingCounterClockwise];

        id<MTLBuffer> tables[] = { texture_table, buffer_table, texture_ms_table };
        NSUInteger offsets[] = { 0, 0, 0 };
        [encoder setVertexBuffers:tables offsets:offsets withRange:NSMakeRange(BIND_TEXTURES, 3)];
        [encoder setFragmentBuffers:tables offsets:offsets withRange:NSMakeRange(BIND_TEXTURES, 3)];

        if (raytracing)
        {
            [encoder setFragmentBuffer:tlas_table offset:0 atIndex:BIND_TLAS];
        }

        [encoder setVertexSamplerStates:samplers withRange:NSMakeRange(0, GPU_SAMPLER_COUNT)];
        [encoder setFragmentSamplerStates:samplers withRange:NSMakeRange(0, GPU_SAMPLER_COUNT)];
    }
}

void metal_gpu_end_pass(void)
{
    @autoreleasepool
    {
        end_encoder();
    }
}

void metal_gpu_bind_pipeline(GpuPipeline* pipeline)
{
    [encoder setRenderPipelineState:pipeline->state];
    [encoder setDepthStencilState:pipeline->depth_state];
    [encoder setCullMode:pipeline->cull_mode];
    [encoder setDepthBias:pipeline->depth_bias_constant slopeScale:pipeline->depth_bias_slope clamp:0.0f];
}

void metal_gpu_set_viewport(int x, int y, int width, int height)
{
    MTLViewport viewport = { (double)x, (double)y, (double)width, (double)height, 0.0, 1.0 };
    [encoder setViewport:viewport];

    int right = SDL_min(x + width, pass_width);
    int bottom = SDL_min(y + height, pass_height);
    x = SDL_max(0, x);
    y = SDL_max(0, y);

    if (right > x && bottom > y)
    {
        MTLScissorRect rect = { (NSUInteger)x, (NSUInteger)y, (NSUInteger)(right - x), (NSUInteger)(bottom - y) };
        [encoder setScissorRect:rect];
    }
}

// The whole block every time : the shaders' push constant struct may be larger than what was written.
void metal_gpu_push_constants(const void* data, int size)
{
    SDL_memcpy(push_constants, data, (size_t)SDL_min(size, GPU_MAX_PUSH_CONSTANTS));
    [encoder setVertexBytes:push_constants length:sizeof(push_constants) atIndex:BIND_PUSH];
    [encoder setFragmentBytes:push_constants length:sizeof(push_constants) atIndex:BIND_PUSH];
}

void metal_gpu_draw(int vertex_count)
{
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:(NSUInteger)vertex_count];
}

// [[vertex_id]] is the index's value, as SV_VertexID is with D3D12.
void metal_gpu_draw_indexed_instanced(Mesh* mesh, int first_index, int index_count, int instance_count)
{
    [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                        indexCount:(NSUInteger)index_count
                         indexType:MTLIndexTypeUInt32
                       indexBuffer:mesh->index_buffer
                 indexBufferOffset:(NSUInteger)first_index * sizeof(uint32_t)
                     instanceCount:(NSUInteger)instance_count];
}

// --- Ray tracing --------------------------------------------------------------------------------

int metal_gpu_raytracing_supported(void)
{
    return raytracing;
}

static void create_ray_tracing_resources(void)
{
    if (!device.supportsRaytracing || !device.supportsRaytracingFromRender)
    {
        return;
    }

    MTLInstanceAccelerationStructureDescriptor* descriptor = [MTLInstanceAccelerationStructureDescriptor descriptor];
    descriptor.instanceCount = MAX_RAY_INSTANCES;
    descriptor.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeUserID;

    MTLAccelerationStructureSizes sizes = [device accelerationStructureSizesWithDescriptor:descriptor];
    tlas_table = [device newBufferWithLength:sizeof(MTLResourceID) * FRAME_COUNT options:MTLResourceStorageModeShared];

    for (int i = 0; i < FRAME_COUNT; i++)
    {
        tlas[i] = [device newAccelerationStructureWithSize:sizes.accelerationStructureSize];
        tlas_scratch[i] = [device newBufferWithLength:SDL_max(sizes.buildScratchBufferSize, 16) options:MTLResourceStorageModePrivate];
        tlas_instances[i] = [device newBufferWithLength:sizeof(MTLAccelerationStructureUserIDInstanceDescriptor) * MAX_RAY_INSTANCES
                                                options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];

        if (!tlas[i] || !tlas_scratch[i] || !tlas_instances[i] || !tlas_table)
        {
            printf("Could not create the Metal ray tracing resources : no hardware ray tracing.\n");
            return;
        }

        ((MTLResourceID*)tlas_table.contents)[i] = tlas[i].gpuResourceID;
        make_resident(tlas[i]);
    }

    raytracing = 1;
}

// The structure for this range of the mesh's triangles, built the first time it's needed.
static Blas* ensure_blas(Mesh* mesh, uint32_t first_index, uint32_t index_count)
{
    // The same ranges come in the same order every frame : the one after the last found first.
    int hint = mesh->blas_hint;

    if (hint < mesh->blas_count && mesh->blas[hint].first_index == first_index && mesh->blas[hint].index_count == index_count)
    {
        mesh->blas_hint = hint + 1;
        return &mesh->blas[hint];
    }

    for (int i = 0; i < mesh->blas_count; i++)
    {
        if (mesh->blas[i].first_index == first_index && mesh->blas[i].index_count == index_count)
        {
            mesh->blas_hint = i + 1;
            return &mesh->blas[i];
        }
    }

    mesh->blas_hint = mesh->blas_count + 1; // where the one built now will be

    MTLAccelerationStructureTriangleGeometryDescriptor* geometry = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
    geometry.vertexBuffer = mesh->vertex_buffer;
    geometry.vertexStride = sizeof(MeshVertex);
    geometry.vertexFormat = MTLAttributeFormatFloat3;
    geometry.indexBuffer = mesh->index_buffer;
    geometry.indexBufferOffset = (NSUInteger)first_index * sizeof(uint32_t);
    geometry.indexType = MTLIndexTypeUInt32;
    geometry.triangleCount = index_count / 3;
    geometry.opaque = YES;

    MTLPrimitiveAccelerationStructureDescriptor* descriptor = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    descriptor.geometryDescriptors = @[ geometry ];

    MTLAccelerationStructureSizes sizes = [device accelerationStructureSizesWithDescriptor:descriptor];
    id<MTLAccelerationStructure> structure = [device newAccelerationStructureWithSize:sizes.accelerationStructureSize];
    id<MTLBuffer> scratch = [device newBufferWithLength:SDL_max(sizes.buildScratchBufferSize, 16) options:MTLResourceStorageModePrivate];

    if (!structure || !scratch)
    {
        printf("Could not allocate a Metal acceleration structure.\n");
        [structure release];
        [scratch release];
        return NULL;
    }

    id<MTLCommandBuffer> buffer = new_command_buffer();
    id<MTLAccelerationStructureCommandEncoder> build = [buffer accelerationStructureCommandEncoder];
    [build buildAccelerationStructure:structure descriptor:descriptor scratchBuffer:scratch scratchBufferOffset:0];
    [build endEncoding];
    submit_and_wait(buffer);
    [scratch release];

    make_resident(structure);

    mesh->blas = SDL_realloc(mesh->blas, sizeof(Blas) * (size_t)(mesh->blas_count + 1));
    Blas* blas = &mesh->blas[mesh->blas_count++];
    SDL_zerop(blas);
    blas->first_index = first_index;
    blas->index_count = index_count;
    blas->structure = structure;

    return blas;
}

uint32_t metal_gpu_build_ray_scene(const GpuRayInstance* instances, int count)
{
    if (!raytracing || !in_frame)
    {
        return 0;
    }

    @autoreleasepool
    {
        end_encoder(); // the structure is built between passes, by an encoder of its own

        count = SDL_min(count, MAX_RAY_INSTANCES);
        ray_scene_stamp++;

        NSMutableArray* structures = [NSMutableArray arrayWithCapacity:256];
        MTLAccelerationStructureUserIDInstanceDescriptor* out = (MTLAccelerationStructureUserIDInstanceDescriptor*)tlas_instances[frame_index].contents;
        uint32_t written = 0;

        for (int i = 0; i < count; i++)
        {
            Blas* blas = ensure_blas(instances[i].mesh, (uint32_t)instances[i].first_index, (uint32_t)instances[i].index_count);

            if (!blas)
            {
                continue; // the instance is missing, but the others keep their IDs
            }

            if (blas->scene_stamp != ray_scene_stamp)
            {
                blas->scene_stamp = ray_scene_stamp;
                blas->scene_slot = (uint32_t)structures.count;
                [structures addObject:blas->structure];
            }

            MTLAccelerationStructureUserIDInstanceDescriptor* instance = &out[written++];

            // 3 rows of a row-major matrix -> 4 columns of 3.
            for (int column = 0; column < 4; column++)
            {
                for (int row = 0; row < 3; row++)
                {
                    instance->transformationMatrix.columns[column].elements[row] = instances[i].transform[row * 4 + column];
                }
            }

            instance->options = MTLAccelerationStructureInstanceOptionDisableTriangleCulling |
                (instances[i].alpha_tested ? MTLAccelerationStructureInstanceOptionNonOpaque : MTLAccelerationStructureInstanceOptionOpaque);
            instance->mask = 0xFF;
            instance->intersectionFunctionTableOffset = 0;
            instance->accelerationStructureIndex = blas->scene_slot;
            instance->userID = (uint32_t)i; // InstanceID() in the shaders : the draw's index
        }

        MTLInstanceAccelerationStructureDescriptor* descriptor = [MTLInstanceAccelerationStructureDescriptor descriptor];
        descriptor.instanceDescriptorBuffer = tlas_instances[frame_index];
        descriptor.instanceDescriptorStride = sizeof(MTLAccelerationStructureUserIDInstanceDescriptor);
        descriptor.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeUserID;
        descriptor.instanceCount = written;
        descriptor.instancedAccelerationStructures = structures;

        id<MTLAccelerationStructureCommandEncoder> build = [command_buffer accelerationStructureCommandEncoder];
        [build waitForFence:pass_fence];
        [build buildAccelerationStructure:tlas[frame_index] descriptor:descriptor scratchBuffer:tlas_scratch[frame_index] scratchBufferOffset:0];
        [build updateFence:pass_fence];
        [build endEncoding];
    }

    return (uint32_t)frame_index;
}

// --- Creation and destruction -------------------------------------------------------------------

static int create_samplers(void)
{
    for (int i = 0; i < GPU_SAMPLER_COUNT; i++)
    {
        MTLSamplerDescriptor* descriptor = [[MTLSamplerDescriptor alloc] init];
        descriptor.minFilter = MTLSamplerMinMagFilterLinear;
        descriptor.magFilter = MTLSamplerMinMagFilterLinear;
        descriptor.mipFilter = MTLSamplerMipFilterLinear;
        descriptor.sAddressMode = MTLSamplerAddressModeClampToEdge;
        descriptor.tAddressMode = MTLSamplerAddressModeClampToEdge;
        descriptor.rAddressMode = MTLSamplerAddressModeClampToEdge;
        descriptor.lodMaxClamp = FLT_MAX;

        if (i == GPU_SAMPLER_POINT_CLAMP)
        {
            descriptor.minFilter = MTLSamplerMinMagFilterNearest;
            descriptor.magFilter = MTLSamplerMinMagFilterNearest;
            descriptor.mipFilter = MTLSamplerMipFilterNearest;
        }
        else if (i == GPU_SAMPLER_ANISOTROPIC_WRAP)
        {
            descriptor.maxAnisotropy = 16;
            descriptor.sAddressMode = MTLSamplerAddressModeRepeat;
            descriptor.tAddressMode = MTLSamplerAddressModeRepeat;
            descriptor.rAddressMode = MTLSamplerAddressModeRepeat;
        }
        else if (i == GPU_SAMPLER_PANORAMA)
        {
            descriptor.sAddressMode = MTLSamplerAddressModeRepeat; // around the horizon ; clamped at the poles
        }

        samplers[i] = [device newSamplerStateWithDescriptor:descriptor];
        [descriptor release];

        if (!samplers[i])
        {
            return 0;
        }
    }

    return 1;
}

static void create_residency(void)
{
    if (@available(macOS 15.0, *))
    {
        MTLResidencySetDescriptor* descriptor = [[MTLResidencySetDescriptor alloc] init];
        descriptor.label = @"Pireneus bindless resources";
        descriptor.initialCapacity = 1024;

        NSError* error = nil;
        id<MTLResidencySet> set = [device newResidencySetWithDescriptor:descriptor error:&error];
        [descriptor release];

        if (set)
        {
            [queue addResidencySet:set];
            residency_set = set;
        }
    }
}

int metal_create_renderer(Window* target_window)
{
    window = (SDL_Window*)target_window;

    @autoreleasepool
    {
        device = MTLCreateSystemDefaultDevice();

        if (!device)
        {
            printf("No Metal device.\n");
            return 0;
        }

        SDL_strlcpy(gpu_name, device.name.UTF8String, sizeof(gpu_name));
        printf("Metal device: %s\n", gpu_name);

        metal_view = SDL_Metal_CreateView(window);

        if (!metal_view)
        {
            printf("Could not create the Metal view: %s\n", SDL_GetError());
            return 0;
        }

        layer = (CAMetalLayer*)SDL_Metal_GetLayer(metal_view);
        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm; // not sRGB, as the other backends (see the Vulkan swapchain)
        layer.framebufferOnly = YES;

        queue = [device newCommandQueue];
        pass_fence = [device newFence];

        MTLDepthStencilDescriptor* depth = [[MTLDepthStencilDescriptor alloc] init];
        no_depth_state = [device newDepthStencilStateWithDescriptor:depth];
        [depth release];

        size_t table_size = sizeof(uint64_t) * METAL_BINDLESS_CAPACITY;
        texture_table = [device newBufferWithLength:table_size options:MTLResourceStorageModeShared];
        texture_ms_table = [device newBufferWithLength:table_size options:MTLResourceStorageModeShared];
        buffer_table = [device newBufferWithLength:table_size options:MTLResourceStorageModeShared];

        if (!queue || !pass_fence || !texture_table || !texture_ms_table || !buffer_table || !create_samplers())
        {
            printf("Could not create the Metal device objects.\n");
            return 0;
        }

        create_residency();

        sprite_pipeline = create_sprite_pipeline(MTLPixelFormatBGRA8Unorm);
        sprite_target_pipeline = create_sprite_pipeline(MTLPixelFormatRGBA8Unorm);

        if (!sprite_pipeline || !sprite_target_pipeline)
        {
            return 0;
        }

        for (int i = 0; i < FRAME_COUNT; i++)
        {
            vertex_buffers[i] = [device newBufferWithLength:VERTEX_BUFFER_SIZE options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
            gpu_frame_buffers[i] = [device newBufferWithLength:GPU_FRAME_BUFFER_SIZE options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];

            if (!vertex_buffers[i] || !gpu_frame_buffers[i])
            {
                printf("Could not create the Metal frame buffers.\n");
                return 0;
            }

            gpu_frame_buffer_indices[i] = allocate_index();
            write_buffer_entry(gpu_frame_buffer_indices[i], gpu_frame_buffers[i]);
            make_resident(gpu_frame_buffers[i]);
        }

        render_target_vertex_buffer = [device newBufferWithLength:VERTEX_BUFFER_SIZE options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];

        if (!render_target_vertex_buffer)
        {
            return 0;
        }

        create_ray_tracing_resources();
    }

    uint8_t white[4] = { 255, 255, 255, 255 };
    built_in_white_texture = create_rgba8_texture(white, 1, 1);

    if (!built_in_white_texture)
    {
        return 0;
    }

    DEBUG_LOG("[metal] renderer ready (bindless: %s, ray tracing: %s, residency sets: %s)\n", metal_gpu_supported() ? "yes" : "no",
              raytracing ? "yes" : "no", residency_set ? "yes" : "no");

    return 1;
}

void metal_destroy_renderer(void)
{
    if (!device)
    {
        return;
    }

    @autoreleasepool
    {
        metal_wait_renderer_idle();

        for (int i = 0; i < FRAME_COUNT; i++)
        {
            [frame_command_buffers[i] release];
            frame_command_buffers[i] = nil;
        }

        if (built_in_white_texture)
        {
            release_later(built_in_white_texture->texture, built_in_white_texture->index);
            SDL_free(built_in_white_texture);
            built_in_white_texture = NULL;
        }

        collect_releases(1);
        SDL_free(pending_releases);
        pending_releases = NULL;
        pending_release_count = 0;
        pending_release_capacity = 0;

        for (int i = 0; i < cached_function_count; i++)
        {
            [cached_functions[i].function release];
        }

        cached_function_count = 0;

        for (int i = 0; i < FRAME_COUNT; i++)
        {
            [vertex_buffers[i] release];
            [gpu_frame_buffers[i] release];
            [tlas[i] release];
            [tlas_scratch[i] release];
            [tlas_instances[i] release];
            vertex_buffers[i] = nil;
            gpu_frame_buffers[i] = nil;
            tlas[i] = nil;
            tlas_scratch[i] = nil;
            tlas_instances[i] = nil;
        }

        for (int i = 0; i < GPU_SAMPLER_COUNT; i++)
        {
            [samplers[i] release];
            samplers[i] = nil;
        }

        [render_target_vertex_buffer release];
        [texture_table release];
        [texture_ms_table release];
        [buffer_table release];
        [tlas_table release];
        [sprite_pipeline release];
        [sprite_target_pipeline release];
        [no_depth_state release];
        [pass_fence release];
        [residency_set release];
        [queue release];
        [device release];

        render_target_vertex_buffer = nil;
        texture_table = nil;
        texture_ms_table = nil;
        buffer_table = nil;
        tlas_table = nil;
        sprite_pipeline = nil;
        sprite_target_pipeline = nil;
        no_depth_state = nil;
        pass_fence = nil;
        residency_set = nil;
        queue = nil;
        device = nil;
        raytracing = 0;

        SDL_free(residents);
        residents = NULL;
        resident_count = 0;
        resident_capacity = 0;
        next_index = 0;
        free_index_count = 0;
    }

    SDL_Metal_DestroyView(metal_view);
    metal_view = NULL;
    layer = nil;
    drawable_width = 0;
    drawable_height = 0;

    DEBUG_LOG("[metal] renderer destroyed\n");
}

static const RendererBackend metal_backend = {
    .create_renderer = metal_create_renderer,
    .destroy_renderer = metal_destroy_renderer,
    .wait_renderer_idle = metal_wait_renderer_idle,
    .get_stats = metal_get_stats,
    .begin_frame = metal_begin_frame,
    .end_frame = metal_end_frame,
    .destroy_texture = metal_destroy_texture,
    .white_texture = metal_white_texture,
    .texture_get_size = metal_texture_get_size,
    .create_texture_from_pixels = metal_create_texture_from_pixels,
    .create_render_target = metal_create_render_target,
    .destroy_render_target = metal_destroy_render_target,
    .render_target_texture = metal_render_target_texture,
    .begin_render_target_pass = metal_begin_render_target_pass,
    .end_render_target_pass = metal_end_render_target_pass,
    .draw_vertices = metal_draw_vertices,
    .set_scissor = metal_set_scissor,
    .create_mesh = metal_create_mesh,
    .destroy_mesh = metal_destroy_mesh,
    .gpu_supported = metal_gpu_supported,
    .gpu_create_texture = metal_gpu_create_texture,
    .gpu_texture_index = metal_gpu_texture_index,
    .gpu_resize_texture = metal_gpu_resize_texture,
    .gpu_write_texture = metal_gpu_write_texture,
    .gpu_texture_level_count = metal_gpu_texture_level_count,
    .gpu_swap_textures = metal_gpu_swap_textures,
    .gpu_resize_mesh = metal_gpu_resize_mesh,
    .gpu_write_mesh = metal_gpu_write_mesh,
    .gpu_swap_meshes = metal_gpu_swap_meshes,
    .gpu_read_texture = metal_gpu_read_texture,
    .gpu_create_buffer = metal_gpu_create_buffer,
    .gpu_create_dynamic_buffer = metal_gpu_create_dynamic_buffer,
    .gpu_destroy_buffer = metal_gpu_destroy_buffer,
    .gpu_buffer_index = metal_gpu_buffer_index,
    .gpu_mesh_vertices_index = metal_gpu_mesh_vertices_index,
    .gpu_mesh_indices_index = metal_gpu_mesh_indices_index,
    .gpu_frame_alloc = metal_gpu_frame_alloc,
    .gpu_create_pipeline = metal_gpu_create_pipeline,
    .gpu_destroy_pipeline = metal_gpu_destroy_pipeline,
    .gpu_begin_pass = metal_gpu_begin_pass,
    .gpu_end_pass = metal_gpu_end_pass,
    .gpu_bind_pipeline = metal_gpu_bind_pipeline,
    .gpu_push_constants = metal_gpu_push_constants,
    .gpu_set_viewport = metal_gpu_set_viewport,
    .gpu_draw = metal_gpu_draw,
    .gpu_draw_indexed_instanced = metal_gpu_draw_indexed_instanced,
    .gpu_raytracing_supported = metal_gpu_raytracing_supported,
    .gpu_format_supported = metal_gpu_format_supported,
    .gpu_build_ray_scene = metal_gpu_build_ray_scene
};

const RendererBackend* metal_get_backend(void)
{
    return &metal_backend;
}
