#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

// C (not C++) vtable-struct bindings for the D3D12/DXGI COM interfaces, so we can call
// e.g. ID3D12Device_CreateCommandQueue(device, ...) instead of device->lpVtbl->CreateCommandQueue(...).
#define COBJMACROS
#include <d3d12.h>
#include <dxgi1_6.h>

#include <SDL3/SDL.h>

#include <stdio.h>
#include <stdint.h>
#include <limits.h>
#include <stddef.h>

#include "renderer/renderer.h"
#include "renderer/ortho.h"
#include "renderer/dx12/dx12_pool.h"
#include "renderer/dx12/dx12_renderer.h"
#include "debug.h"

// Forward declaration : called internally (resize_if_needed, upload_texture_pixels,
// end_render_target_pass) before its own definition further down this file.
void dx12_wait_renderer_idle(void);

#define FRAME_COUNT GPU_MAX_FRAMES_IN_FLIGHT
static int vertex_buffer_full_reported; // the overflow message was printed this frame

#define VERTEX_BUFFER_SIZE (8 * 1024 * 1024) // per frame in flight : 262144 vertices
#define MAX_TEXTURES 65536 // the shader-visible heap : textures and buffers alike (the bindless table, see gpu.h)
#define GPU_FRAME_BUFFER_SIZE (32 * 1024 * 1024)
#define SHADER_READ_STATE (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)

struct Texture
{
    ID3D12Resource* resource;
    UINT srv_index;
    UINT width, height;
    int is_depth;
    UINT samples;
    ID3D12DescriptorHeap* target_heap;            // gpu_create_texture() targets : a dedicated 1-entry RTV/DSV heap
    D3D12_CPU_DESCRIPTOR_HANDLE target_handle;
};

// D3D12_HEAP_TYPE_GPU_UPLOAD and D3D12_FEATURE_D3D12_OPTIONS16, which Windows SDKs older than 10.0.26100 don't have.
#define GPU_UPLOAD_HEAP ((D3D12_HEAP_TYPE)5)
#define FEATURE_GPU_UPLOAD ((D3D12_FEATURE)45)
typedef struct
{
    BOOL DynamicDepthBiasSupported;
    BOOL GPUUploadHeapSupported;
} D3D12_FEATURE_DATA_GPU_UPLOAD;

struct GpuBuffer
{
    ID3D12Resource* resource;
    UINT srv_index;

    // Storage buffers only : their slot in g_rw_buffers, and the state they're in. Buffers go back to
    // COMMON when a command list is done : `state` only holds for the frame it was set in.
    int is_storage;
    UINT storage_index;
    D3D12_RESOURCE_STATES state;
    UINT64 state_frame;
};

struct GpuPipeline
{
    ID3D12PipelineState* state;
};

struct RenderTarget
{
    Texture texture; // same shape as a regular texture, so it can be sampled the same way
    ID3D12DescriptorHeap* rtv_heap; // dedicated 1-entry heap
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle;
    int width, height;
};

// A bottom-level acceleration structure : one range of a mesh's triangles.
typedef struct
{
    UINT first_index;
    UINT index_count;
    ID3D12Resource* buffer;
} Blas;

struct Mesh
{
    // Default heap : Deferred+'s shading pass reads vertices for every pixel.
    ID3D12Resource* vertex_buffer;
    ID3D12Resource* index_buffer;
    D3D12_VERTEX_BUFFER_VIEW vertex_view;
    D3D12_INDEX_BUFFER_VIEW index_view;
    UINT vertices_srv;
    UINT indices_srv;
    UINT index_count;
    UINT vertex_count;
    Blas* blas;
    int blas_count;
    int blas_hint;          // where the next lookup looks first

    // The upload command list (upload_serial) that left them in GENERIC_READ. In any other, they're back in COMMON.
    UINT64 vertices_serial;
    UINT64 indices_serial;
};

#ifdef PIRENEUS_UWP
static IUnknown* core_window; // the CoreWindow, as its COM interface
#else
static SDL_Window* window;
static HWND hwnd;
#endif

static ID3D12Device* device;
static ID3D12CommandQueue* command_queue;
static IDXGISwapChain3* swapchain;
static UINT swapchain_width;
static UINT swapchain_height;

static ID3D12DescriptorHeap* rtv_heap;
static UINT rtv_descriptor_size;
static ID3D12Resource* render_targets[FRAME_COUNT];

static ID3D12DescriptorHeap* srv_heap;
static UINT srv_descriptor_size;
static UINT next_srv_index;
// Indices freed by destroy_texture()/destroy_render_target(), reused before growing next_srv_index :
// without this, a render target recreated on every resize (see pixel-perfect's update_render_target())
// would permanently burn through the srv_heap's MAX_TEXTURES slots within a single resize drag.
static UINT free_srv_indices[MAX_TEXTURES];
static UINT free_srv_index_count;
static int srv_heap_full_reported; // since an index was last freed

static ID3D12CommandAllocator* command_allocators[FRAME_COUNT];
static ID3D12GraphicsCommandList* command_list;
static int frame_recording;

// Nothing waits for the GPU when a resource is created or destroyed : a world is streamed in while it's being played.
//
// What new resources are filled with is copied into upload memory, and the copies are recorded in an upload batch,
// executed ahead of the next frame (upload_commands(), submit_uploads()). What's destroyed is kept until the frames that
// may still use it are done (retire()).
#define UPLOAD_BATCH_COUNT 4                      // it waits for the oldest one only when they're all on their way
#define UPLOAD_BATCH_SIZE (16u * 1024u * 1024u)   // upload memory of each

typedef struct
{
    ID3D12CommandAllocator* command_allocator;
    UINT64 fence_value;         // reached once it's done
    ID3D12Resource* staging;    // UPLOAD_BATCH_SIZE, created the first time it's needed, always mapped
    uint8_t* staging_mapped;
    UINT64 staging_used;
    ID3D12Resource** large;     // what doesn't fit in there has its own, until the copy is done
    int large_count;
} UploadBatch;

static ID3D12GraphicsCommandList* upload_command_list; // the current batch's
static UploadBatch upload_batches[UPLOAD_BATCH_COUNT];
static int current_upload_batch;
static int uploads_recording;
static UINT64 upload_serial; // which command list is being recorded, or was last

typedef struct
{
    IUnknown* objects[2];
    UINT srv_index;     // MAX_TEXTURES : none
    int storage_slot;   // -1 : none
} Retired;

typedef struct
{
    Retired* items;
    int count;
    int capacity;
} RetiredList;

static RetiredList retired_now;          // since the last frame was executed : the next one may use them
static RetiredList retired[FRAME_COUNT]; // released once that frame is done

// Whichever command list draw_vertices() currently records into: `command_list` (the window
// pass) or `render_target_command_list` (a render-target pass).
static ID3D12GraphicsCommandList* active_command_list;

static ID3D12RootSignature* root_signature;
static ID3D12PipelineState* pipeline_state;

static ID3D12Resource* vertex_buffers[FRAME_COUNT];
static void* vertex_buffer_mapped[FRAME_COUNT];
static UINT vertex_write_offset; // in Vertex units, within the current frame's buffer

// Render-target passes are fully synchronous (submitted and waited on before returning, see
// end_render_target_pass), so a single, non-double-buffered vertex buffer is enough : by the time
// it's reused next frame, the GPU has long finished reading it.
static ID3D12CommandAllocator* render_target_allocator;
static ID3D12GraphicsCommandList* render_target_command_list;
static ID3D12Resource* render_target_vertex_buffer;
static void* render_target_vertex_buffer_mapped;
static UINT render_target_vertex_write_offset;
static int rendering_to_target;
static RenderTarget* active_render_target;

// A single fence, signaled with one strictly increasing counter : next_fence_value is always greater
// than every value signaled so far, so a wait on any recorded value can never be satisfied early by
// an older (or repeated) signal. frame_fence_values[i] is the value signaled right after the last
// submission that used command_allocators[i] (0 = never used, trivially complete), i.e. what must be
// reached before that allocator can be reset again.
static ID3D12Fence* fence;
static UINT64 next_fence_value = 1;
static UINT64 frame_fence_values[FRAME_COUNT];
static HANDLE fence_event;

static UINT frame_index;

// Statistics (renderer_get_stats) : the adapter's name and video memory (DXGI), and the GPU time of each
// frame's command list from two timestamps, resolved into a readback buffer and read when that back
// buffer's slot comes round again (move_to_next_frame() has waited for it by then).
static char gpu_name[128];
static IDXGIAdapter3* stats_adapter;       // NULL if the adapter doesn't expose IDXGIAdapter3
static ID3D12QueryHeap* timestamp_heap;    // two timestamps per frame ; NULL if unavailable
static ID3D12Resource* timestamp_readback;
static UINT64 timestamp_frequency;
static int timestamp_pending[FRAME_COUNT];
static float last_gpu_frame_ms = -1.0f;

static Texture built_in_white_texture;

// --- Bindless GPU layer (see gpu.h) ---
static ID3D12RootSignature* gpu_root_signature;
static ID3D12Resource* gpu_frame_buffers[FRAME_COUNT];
static void* gpu_frame_mapped[FRAME_COUNT];
static UINT gpu_frame_srv[FRAME_COUNT];
static UINT gpu_frame_offset;

// 0, 1, 2... read once per instance : HLSL's SV_InstanceID leaves the draw's first instance out, an
// instance-rate vertex attribute doesn't (SV_DrawInstance in render3d_common.slang).
static ID3D12Resource* instance_indices;

// GPU-driven rendering : compute, storage buffers, indirect draws (the end of gpu.h).
static int driven_available;
static UINT storage_uav_base;                   // GPU_MAX_STORAGE_BUFFERS consecutive descriptors
static int storage_used[GPU_MAX_STORAGE_BUFFERS];
static ID3D12CommandSignature* draw_signature;  // GpuIndirectDraw
static UINT64 recorded_frames;
static ID3D12Resource* readback_buffer;         // GPU_MAX_READBACK bytes per frame in flight
static size_t readback_pending[FRAME_COUNT];
static uint8_t readback_data[GPU_MAX_READBACK]; // the last copy that arrived
static int readback_arrived;

// Hardware ray tracing : one top-level structure per frame in flight, of a fixed capacity.
#define MAX_RAY_INSTANCES 4096

// Built in a frame, at most : what comes with a new part of the world is spread over the next ones, where rays miss it.
#define MAX_BUILT_TRIANGLES (1024 * 1024)
static UINT built_triangles; // this frame

static ID3D12Device5* rt_device;  // NULL without DXR 1.1
static ID3D12Resource* tlas_buffers[FRAME_COUNT];
static ID3D12Resource* tlas_instances[FRAME_COUNT];
static void* tlas_instances_mapped[FRAME_COUNT];
static ID3D12Resource* tlas_scratch;
static UINT tlas_srv_base;        // FRAME_COUNT consecutive descriptors, then the static scene's

// Compute work outside frames (the end of gpu.h) : the list gpu_dispatch() and gpu_buffer_barrier() record
// into, NULL for the frame's.
static ID3D12GraphicsCommandList* compute_list;
static ID3D12Resource* static_structures[GPU_MAX_STATIC_RAY_GEOMETRIES + 1]; // the ray scene's, its top level last

// The attachments of the current gpu_begin_pass(), transitioned back by gpu_end_pass().
static Texture* gpu_pass_colors[GPU_MAX_COLOR_TARGETS];
static int gpu_pass_color_count;
static Texture* gpu_pass_depth;

#ifndef PIRENEUS_UWP
static int get_hwnd(void)
{
    SDL_PropertiesID props = SDL_GetWindowProperties(window);
    hwnd = (HWND)SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);

    if (!hwnd)
    {
        printf("Could not get the native Win32 window handle from SDL: %s\n", SDL_GetError());
        return 0;
    }

    return 1;
}
#endif

static int create_device(void)
{
    UINT factory_flags = 0;

#ifndef NDEBUG
    // Free debugging: unlike the Vulkan validation layers, the D3D12 debug layer ships with
    // the Windows SDK, so enabling it costs no extra dependency. It silently no-ops if the
    // optional "Graphics Tools" Windows feature isn't installed.
    ID3D12Debug* debug_controller = NULL;

    if (SUCCEEDED(D3D12GetDebugInterface(&IID_ID3D12Debug, (void**)&debug_controller)))
    {
        ID3D12Debug_EnableDebugLayer(debug_controller);
        ID3D12Debug_Release(debug_controller);
        factory_flags |= DXGI_CREATE_FACTORY_DEBUG;
    }
#endif

    IDXGIFactory6* factory = NULL;

    if (FAILED(CreateDXGIFactory2(factory_flags, &IID_IDXGIFactory6, (void**)&factory)))
    {
        printf("Could not create the DXGI factory.\n");
        return 0;
    }

    IDXGIAdapter1* adapter = NULL;
    DXGI_ADAPTER_DESC1 chosen_adapter_desc = { 0 };

    for (UINT i = 0; SUCCEEDED(IDXGIFactory6_EnumAdapterByGpuPreference(factory, i,
        DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, &IID_IDXGIAdapter1, (void**)&adapter)); i++)
    {
        DXGI_ADAPTER_DESC1 desc;
        IDXGIAdapter1_GetDesc1(adapter, &desc);

        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            SUCCEEDED(D3D12CreateDevice((IUnknown*)adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&device)))
        {
            chosen_adapter_desc = desc;
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, gpu_name, (int)sizeof(gpu_name), NULL, NULL);

            if (FAILED(IDXGIAdapter1_QueryInterface(adapter, &IID_IDXGIAdapter3, (void**)&stats_adapter)))
            {
                stats_adapter = NULL;
            }

            IDXGIAdapter1_Release(adapter);
            adapter = NULL;
            break;
        }

        IDXGIAdapter1_Release(adapter);
        adapter = NULL;
    }

    IDXGIFactory6_Release(factory);

    if (!device)
    {
        printf("No Direct3D 12 capable GPU found.\n");
        return 0;
    }

    DEBUG_LOG("[dx12] using adapter: %ls\n", chosen_adapter_desc.Description);

    // Feature level 12_2 is the official shorthand for "meets every DirectX 12 Ultimate
    // requirement" (raytracing tier 1.1, mesh shaders, sampler feedback, variable rate
    // shading tier 2): checking it is simpler and more future-proof than querying each
    // D3D12_FEATURE_DATA_D3D12_OPTIONS* tier by hand.
    static const D3D_FEATURE_LEVEL candidate_levels[] = {
        D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_2
    };

    D3D12_FEATURE_DATA_FEATURE_LEVELS feature_levels = {
        .NumFeatureLevels = ARRAYSIZE(candidate_levels),
        .pFeatureLevelsRequested = candidate_levels
    };

    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_FEATURE_LEVELS, &feature_levels, sizeof(feature_levels))))
    {
        if (feature_levels.MaxSupportedFeatureLevel >= D3D_FEATURE_LEVEL_12_2)
        {
            printf("DirectX 12 Ultimate is supported by this GPU/driver.\n");
        }
        else
        {
            printf("This GPU/driver does not meet the DirectX 12 Ultimate feature bar (running plain DirectX 12).\n");
        }
    }

    return 1;
}

static int create_command_queue(void)
{
    D3D12_COMMAND_QUEUE_DESC desc = {
        .Type = D3D12_COMMAND_LIST_TYPE_DIRECT
    };

    if (FAILED(ID3D12Device_CreateCommandQueue(device, &desc, &IID_ID3D12CommandQueue, (void**)&command_queue)))
    {
        printf("Could not create the Direct3D 12 command queue.\n");
        return 0;
    }

    return 1;
}

static int create_swapchain(void)
{
    int width = 0;
    int height = 0;
    get_window_size(&width, &height);
    swapchain_width = (UINT)width;
    swapchain_height = (UINT)height;

    IDXGIFactory6* factory = NULL;

    if (FAILED(CreateDXGIFactory2(0, &IID_IDXGIFactory6, (void**)&factory)))
    {
        printf("Could not create the DXGI factory for the swapchain.\n");
        return 0;
    }

    DXGI_SWAP_CHAIN_DESC1 desc = {
        .Width = swapchain_width,
        .Height = swapchain_height,
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .SampleDesc.Count = 1,
        .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
        .BufferCount = FRAME_COUNT,
        .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD
    };

    IDXGISwapChain1* swapchain1 = NULL;

#ifdef PIRENEUS_UWP
    desc.Scaling = DXGI_SCALING_STRETCH;

    if (FAILED(IDXGIFactory6_CreateSwapChainForCoreWindow(factory, (IUnknown*)command_queue, core_window, &desc, NULL, &swapchain1)))
    {
        printf("Could not create the DXGI swapchain.\n");
        IDXGIFactory6_Release(factory);
        return 0;
    }
#else
    if (FAILED(IDXGIFactory6_CreateSwapChainForHwnd(factory, (IUnknown*)command_queue, hwnd, &desc, NULL, NULL, &swapchain1)))
    {
        printf("Could not create the DXGI swapchain.\n");
        IDXGIFactory6_Release(factory);
        return 0;
    }

    IDXGIFactory6_MakeWindowAssociation(factory, hwnd, DXGI_MWA_NO_ALT_ENTER);
#endif

    IDXGIFactory6_Release(factory);

    if (FAILED(IDXGISwapChain1_QueryInterface(swapchain1, &IID_IDXGISwapChain3, (void**)&swapchain)))
    {
        printf("Could not query the IDXGISwapChain3 interface.\n");
        IDXGISwapChain1_Release(swapchain1);
        return 0;
    }

    IDXGISwapChain1_Release(swapchain1);

    frame_index = IDXGISwapChain3_GetCurrentBackBufferIndex(swapchain);

    return 1;
}

static int create_render_targets(void)
{
    if (!rtv_heap)
    {
        D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {
            .Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
            .NumDescriptors = FRAME_COUNT
        };

        if (FAILED(ID3D12Device_CreateDescriptorHeap(device, &heap_desc, &IID_ID3D12DescriptorHeap, (void**)&rtv_heap)))
        {
            printf("Could not create the RTV descriptor heap.\n");
            return 0;
        }

        rtv_descriptor_size = ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle;
    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(rtv_heap, &rtv_handle);

    for (UINT i = 0; i < FRAME_COUNT; i++)
    {
        if (FAILED(IDXGISwapChain3_GetBuffer(swapchain, i, &IID_ID3D12Resource, (void**)&render_targets[i])))
        {
            printf("Could not get swapchain buffer %u.\n", i);
            return 0;
        }

        ID3D12Device_CreateRenderTargetView(device, render_targets[i], NULL, rtv_handle);
        rtv_handle.ptr += rtv_descriptor_size;
    }

    return 1;
}

static int create_srv_heap(void)
{
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {
        .Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        .NumDescriptors = MAX_TEXTURES,
        .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
    };

    if (FAILED(ID3D12Device_CreateDescriptorHeap(device, &heap_desc, &IID_ID3D12DescriptorHeap, (void**)&srv_heap)))
    {
        printf("Could not create the SRV descriptor heap.\n");
        return 0;
    }

    srv_descriptor_size = ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    return 1;
}

static D3D12_CPU_DESCRIPTOR_HANDLE srv_cpu_handle(UINT index)
{
    D3D12_CPU_DESCRIPTOR_HANDLE handle;
    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(srv_heap, &handle);
    handle.ptr += (SIZE_T)index * srv_descriptor_size;
    return handle;
}

static D3D12_GPU_DESCRIPTOR_HANDLE srv_gpu_handle(UINT index)
{
    D3D12_GPU_DESCRIPTOR_HANDLE handle;
    ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(srv_heap, &handle);
    handle.ptr += (UINT64)index * srv_descriptor_size;
    return handle;
}

// MAX_TEXTURES if the heap is full : what it was for can't be used then, and its creation must fail.
static UINT allocate_srv_index(void)
{
    if (free_srv_index_count > 0)
    {
        return free_srv_indices[--free_srv_index_count];
    }

    if (next_srv_index >= MAX_TEXTURES)
    {
        if (!srv_heap_full_reported)
        {
            printf("The Direct3D 12 SRV heap is full (%u entries) : textures and buffers can't be created.\n", MAX_TEXTURES);
            srv_heap_full_reported = 1;
        }

        return MAX_TEXTURES;
    }

    return next_srv_index++;
}

static void release_srv_index(UINT index)
{
    if (index < MAX_TEXTURES)
    {
        free_srv_indices[free_srv_index_count++] = index;
        srv_heap_full_reported = 0;
    }
}

// The view of a resource in the heap. 0 if it's full.
static int create_srv(ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, UINT* out_index)
{
    *out_index = allocate_srv_index();

    if (*out_index == MAX_TEXTURES)
    {
        return 0;
    }

    ID3D12Device_CreateShaderResourceView(device, resource, desc, srv_cpu_handle(*out_index));
    return 1;
}

static int create_commands(void)
{
    for (UINT i = 0; i < FRAME_COUNT; i++)
    {
        if (FAILED(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void**)&command_allocators[i])))
        {
            printf("Could not create a Direct3D 12 command allocator.\n");
            return 0;
        }
    }

    if (FAILED(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
        command_allocators[frame_index], NULL, &IID_ID3D12GraphicsCommandList, (void**)&command_list)))
    {
        printf("Could not create the Direct3D 12 command list.\n");
        return 0;
    }

    if (FAILED(ID3D12GraphicsCommandList_Close(command_list)))
    {
        printf("Could not close the initial Direct3D 12 command list.\n");
        return 0;
    }

    return 1;
}

// The sprite root signature : root constants at b0 (parameter 0), one SRV table at t0 (parameter 1,
// pixel shader) and a static point/clamp sampler at s0, the layout Slang generates for sprite.slang.
static int create_root_signature_with(UINT constant_count, D3D12_SHADER_VISIBILITY constants_visibility, ID3D12RootSignature** out_signature)
{
    D3D12_ROOT_PARAMETER parameters[2] = { 0 };

    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants.ShaderRegister = 0;
    parameters[0].Constants.Num32BitValues = constant_count;
    parameters[0].ShaderVisibility = constants_visibility;

    D3D12_DESCRIPTOR_RANGE srv_range = {
        .RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
        .NumDescriptors = 1,
        .BaseShaderRegister = 0,
        .OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND
    };

    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[1].DescriptorTable.NumDescriptorRanges = 1;
    parameters[1].DescriptorTable.pDescriptorRanges = &srv_range;
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC sampler = {
        // Point/nearest filtering: the tileset is a pixel-art atlas, and linear filtering
        // would bleed adjacent tiles into each other at their edges. Shadow maps are sampled
        // point-wise too (mesh.slang does its own depth comparison and PCF).
        .Filter = D3D12_FILTER_MIN_MAG_MIP_POINT,
        .AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        .AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        .AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        .ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS,
        .ShaderRegister = 0,
        .ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL
    };

    D3D12_ROOT_SIGNATURE_DESC desc = {
        .NumParameters = 2,
        .pParameters = parameters,
        .NumStaticSamplers = 1,
        .pStaticSamplers = &sampler,
        .Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
    };

    ID3DBlob* signature_blob = NULL;
    ID3DBlob* error_blob = NULL;

    if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature_blob, &error_blob)))
    {
        if (error_blob)
        {
            printf("Could not serialize a root signature: %s\n", (const char*)ID3D10Blob_GetBufferPointer(error_blob));
            ID3D10Blob_Release(error_blob);
        }
        else
        {
            printf("Could not serialize a root signature.\n");
        }

        return 0;
    }

    HRESULT hr = ID3D12Device_CreateRootSignature(device, 0,
        ID3D10Blob_GetBufferPointer(signature_blob), ID3D10Blob_GetBufferSize(signature_blob),
        &IID_ID3D12RootSignature, (void**)out_signature);

    ID3D10Blob_Release(signature_blob);

    if (FAILED(hr))
    {
        printf("Could not create a root signature.\n");
        return 0;
    }

    return 1;
}

// The bindless layout (gpu.h) : push constants, then two unbounded tables over the whole heap (one per
// resource kind, at t0 of their own register space, see render3d_common.slang), and the fixed samplers.
static int create_gpu_root_signature(void)
{
    D3D12_DESCRIPTOR_RANGE texture_range = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 1, 0 };
    D3D12_DESCRIPTOR_RANGE buffer_range = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 2, 0 };
    D3D12_DESCRIPTOR_RANGE tlas_range = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, FRAME_COUNT + 1, 0, 3, 0 }; // GPU_STATIC_RAY_SCENE last
    D3D12_DESCRIPTOR_RANGE ms_texture_range = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 4, 0 };

    D3D12_DESCRIPTOR_RANGE storage_range = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, GPU_MAX_STORAGE_BUFFERS, 0, 5, 0 };

    D3D12_ROOT_PARAMETER parameters[6] = { 0 };

    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants.Num32BitValues = GPU_MAX_PUSH_CONSTANTS / 4;
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[1].DescriptorTable.NumDescriptorRanges = 1;
    parameters[1].DescriptorTable.pDescriptorRanges = &texture_range;
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[2].DescriptorTable.NumDescriptorRanges = 1;
    parameters[2].DescriptorTable.pDescriptorRanges = &buffer_range;
    parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[3].DescriptorTable.NumDescriptorRanges = 1;
    parameters[3].DescriptorTable.pDescriptorRanges = &tlas_range;
    parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    // The same heap again, seen as multisampled textures.
    parameters[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[4].DescriptorTable.NumDescriptorRanges = 1;
    parameters[4].DescriptorTable.pDescriptorRanges = &ms_texture_range;
    parameters[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    // The storage buffers compute shaders write (gpu_culling.slang).
    parameters[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[5].DescriptorTable.NumDescriptorRanges = 1;
    parameters[5].DescriptorTable.pDescriptorRanges = &storage_range;
    parameters[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC samplers[GPU_SAMPLER_COUNT];

    for (int i = 0; i < GPU_SAMPLER_COUNT; i++)
    {
        D3D12_STATIC_SAMPLER_DESC sampler = {
            .Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR,
            .AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            .AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            .AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            .MaxAnisotropy = 1,
            .ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS,
            .MaxLOD = D3D12_FLOAT32_MAX,
            .ShaderRegister = (UINT)i,
            .RegisterSpace = 1,
            .ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL
        };

        samplers[i] = sampler;
    }

    samplers[GPU_SAMPLER_POINT_CLAMP].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    samplers[GPU_SAMPLER_ANISOTROPIC_WRAP].Filter = D3D12_FILTER_ANISOTROPIC;
    samplers[GPU_SAMPLER_ANISOTROPIC_WRAP].MaxAnisotropy = 16;
    samplers[GPU_SAMPLER_ANISOTROPIC_WRAP].AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samplers[GPU_SAMPLER_ANISOTROPIC_WRAP].AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samplers[GPU_SAMPLER_ANISOTROPIC_WRAP].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samplers[GPU_SAMPLER_PANORAMA].AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;

    D3D12_ROOT_SIGNATURE_DESC desc = {
        .NumParameters = 6,
        .pParameters = parameters,
        .NumStaticSamplers = GPU_SAMPLER_COUNT,
        .pStaticSamplers = samplers,
        .Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
    };

    ID3DBlob* signature_blob = NULL;
    ID3DBlob* error_blob = NULL;

    if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature_blob, &error_blob)))
    {
        printf("Could not serialize the bindless root signature: %s\n", error_blob ? (const char*)ID3D10Blob_GetBufferPointer(error_blob) : "");

        if (error_blob)
        {
            ID3D10Blob_Release(error_blob);
        }

        return 0;
    }

    HRESULT hr = ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(signature_blob),
        ID3D10Blob_GetBufferSize(signature_blob), &IID_ID3D12RootSignature, (void**)&gpu_root_signature);

    ID3D10Blob_Release(signature_blob);

    if (FAILED(hr))
    {
        printf("Could not create the bindless root signature.\n");
        return 0;
    }

    return 1;
}

static int create_root_signature(void)
{
    return create_root_signature_with(sizeof(ScreenTransform) / sizeof(float), D3D12_SHADER_VISIBILITY_VERTEX, &root_signature) &&
        create_gpu_root_signature();
}

static int create_pipeline_state(void)
{
    size_t vs_size = 0;
    size_t ps_size = 0;

    uint8_t* vs_code = renderer_load_shader("sprite_vs", ".cso", &vs_size);
    uint8_t* ps_code = renderer_load_shader("sprite_ps", ".cso", &ps_size);

    if (!vs_code || !ps_code)
    {
        printf("Could not load the sprite shaders.\n");
        SDL_free(vs_code);
        SDL_free(ps_code);
        return 0;
    }

    D3D12_INPUT_ELEMENT_DESC input_elements[3] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, (UINT)offsetof(Vertex, x), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, (UINT)offsetof(Vertex, u), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, (UINT)offsetof(Vertex, r), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 }
    };

    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = { 0 };
    desc.pRootSignature = root_signature;
    desc.VS.pShaderBytecode = vs_code;
    desc.VS.BytecodeLength = vs_size;
    desc.PS.pShaderBytecode = ps_code;
    desc.PS.BytecodeLength = ps_size;
    desc.InputLayout.pInputElementDescs = input_elements;
    desc.InputLayout.NumElements = 3;
    // 2D sprites are always axis-aligned quads facing the camera: no backface culling needed.
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.BlendState.RenderTarget[0].BlendEnable = TRUE;
    desc.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
    desc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    desc.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
    desc.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
    desc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    desc.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = UINT_MAX;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;

    HRESULT hr = ID3D12Device_CreateGraphicsPipelineState(device, &desc, &IID_ID3D12PipelineState, (void**)&pipeline_state);

    SDL_free(vs_code);
    SDL_free(ps_code);

    if (FAILED(hr))
    {
        printf("Could not create the Direct3D 12 graphics pipeline state.\n");
        return 0;
    }

    return 1;
}

static D3D12_CPU_DESCRIPTOR_HANDLE current_rtv_handle(void)
{
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle;
    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(rtv_heap, &rtv_handle);
    rtv_handle.ptr += (SIZE_T)frame_index * rtv_descriptor_size;
    return rtv_handle;
}

static int create_fence(void)
{
    if (FAILED(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&fence)))
    {
        printf("Could not create the Direct3D 12 fence.\n");
        return 0;
    }

    fence_event = CreateEventW(NULL, FALSE, FALSE, NULL);

    if (!fence_event)
    {
        printf("Could not create the fence event.\n");
        return 0;
    }

    return 1;
}

static void wait_for_fence_value(UINT64 value)
{
    if (ID3D12Fence_GetCompletedValue(fence) < value)
    {
        ID3D12Fence_SetEventOnCompletion(fence, value, fence_event);
        WaitForSingleObject(fence_event, INFINITE);
    }
}

// Signals the fence with a fresh value once everything submitted so far has executed, and returns
// that value (0 on failure, which any wait treats as already complete).
static UINT64 signal_fence(void)
{
    UINT64 value = next_fence_value;

    if (FAILED(ID3D12CommandQueue_Signal(command_queue, fence, value)))
    {
        return 0;
    }

    next_fence_value++;

    return value;
}

static void release_list(RetiredList* list);

static int move_to_next_frame(void)
{
    UINT64 submitted_value = signal_fence();

    if (submitted_value == 0)
    {
        return 0;
    }

    frame_fence_values[frame_index] = submitted_value;

    // What was destroyed until now waits for that frame (the slot's own list was released when it began).
    RetiredList released = retired[frame_index];
    retired[frame_index] = retired_now;
    retired_now = released;

    // The next back buffer's allocator is reset by the next record_commands() : wait until the GPU
    // is done with the last frame that used it.
    frame_index = IDXGISwapChain3_GetCurrentBackBufferIndex(swapchain);
    wait_for_fence_value(frame_fence_values[frame_index]);
    release_list(&retired[frame_index]);

    return 1;
}

static int create_vertex_buffers(void)
{
    D3D12_HEAP_PROPERTIES heap_properties = { .Type = D3D12_HEAP_TYPE_UPLOAD };

    D3D12_RESOURCE_DESC resource_desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
        .Width = VERTEX_BUFFER_SIZE,
        .Height = 1,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .Format = DXGI_FORMAT_UNKNOWN,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR
    };

    D3D12_RANGE no_read_range = { 0, 0 };

    for (UINT i = 0; i < FRAME_COUNT; i++)
    {
        if (FAILED(ID3D12Device_CreateCommittedResource(device, &heap_properties, D3D12_HEAP_FLAG_NONE,
            &resource_desc, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&vertex_buffers[i])))
        {
            printf("Could not create a Direct3D 12 vertex buffer.\n");
            return 0;
        }

        if (FAILED(ID3D12Resource_Map(vertex_buffers[i], 0, &no_read_range, &vertex_buffer_mapped[i])))
        {
            printf("Could not map a Direct3D 12 vertex buffer.\n");
            return 0;
        }
    }

    if (FAILED(ID3D12Device_CreateCommittedResource(device, &heap_properties, D3D12_HEAP_FLAG_NONE,
        &resource_desc, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&render_target_vertex_buffer)))
    {
        printf("Could not create the Direct3D 12 render-target vertex buffer.\n");
        return 0;
    }

    if (FAILED(ID3D12Resource_Map(render_target_vertex_buffer, 0, &no_read_range, &render_target_vertex_buffer_mapped)))
    {
        printf("Could not map the Direct3D 12 render-target vertex buffer.\n");
        return 0;
    }

    return 1;
}

static void release_render_targets(void)
{
    for (UINT i = 0; i < FRAME_COUNT; i++)
    {
        if (render_targets[i])
        {
            ID3D12Resource_Release(render_targets[i]);
            render_targets[i] = NULL;
        }
    }
}

// Minimum time between actual IDXGISwapChain3_ResizeBuffers calls. A fast interactive resize
// drag can fire far more WM_SIZE events than there are frames to render (each one synchronously
// draining the GPU and reallocating every swapchain buffer/RTV) ; that churn rate is what was
// crashing the DX12 backend under a fast drag (Vulkan's simpler recreate-swapchain path doesn't
// show the same fragility). Throttling to roughly one actual resize per frame keeps that churn
// bounded without limiting how often the window otherwise redraws : between resizes, begin_frame()
// just renders at the still-current swapchain size (briefly stale by at most one throttle window,
// imperceptible during a drag, and it always catches up to the final size once the drag settles).
#define SWAPCHAIN_RESIZE_MIN_INTERVAL_MS 16

static int resize_if_needed(void)
{
    int width = 0;
    int height = 0;
    get_window_size(&width, &height);

    while (width == 0 || height == 0)
    {
        get_window_size(&width, &height);
#ifndef PIRENEUS_UWP
        SDL_PumpEvents();
#endif
        SDL_Delay(10);
    }

    if ((UINT)width == swapchain_width && (UINT)height == swapchain_height)
    {
        return 1;
    }

    static Uint64 last_resize_ticks;
    Uint64 now = SDL_GetTicks();

    if (now - last_resize_ticks < SWAPCHAIN_RESIZE_MIN_INTERVAL_MS)
    {
        return 1; // too soon ; render this frame at the still-current size and try again next frame
    }

    last_resize_ticks = now;

    dx12_wait_renderer_idle();

    release_render_targets();

    if (FAILED(IDXGISwapChain3_ResizeBuffers(swapchain, FRAME_COUNT, (UINT)width, (UINT)height, DXGI_FORMAT_R8G8B8A8_UNORM, 0)))
    {
        printf("Could not resize the Direct3D 12 swapchain buffers.\n");
        return 0;
    }

    swapchain_width = (UINT)width;
    swapchain_height = (UINT)height;
    frame_index = IDXGISwapChain3_GetCurrentBackBufferIndex(swapchain);

    DEBUG_LOG("[dx12] swapchain resized: %ux%u\n", swapchain_width, swapchain_height);

    return create_render_targets();
}

// --- Uploads, and what's released later ---

static int create_upload_commands(void)
{
    for (int i = 0; i < UPLOAD_BATCH_COUNT; i++)
    {
        if (FAILED(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void**)&upload_batches[i].command_allocator)))
        {
            printf("Could not create a Direct3D 12 upload command allocator.\n");
            return 0;
        }
    }

    if (FAILED(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
        upload_batches[0].command_allocator, NULL, &IID_ID3D12GraphicsCommandList, (void**)&upload_command_list)))
    {
        printf("Could not create the Direct3D 12 upload command list.\n");
        return 0;
    }

    ID3D12GraphicsCommandList_Close(upload_command_list);

    return 1;
}

static void free_large_staging(UploadBatch* batch)
{
    for (int i = 0; i < batch->large_count; i++)
    {
        ID3D12Resource_Release(batch->large[i]);
    }

    batch->large_count = 0;
}

// Where to record a copy, or anything to be done before the next frame.
static ID3D12GraphicsCommandList* upload_commands(void)
{
    if (!uploads_recording)
    {
        UploadBatch* batch = &upload_batches[current_upload_batch];
        wait_for_fence_value(batch->fence_value);
        free_large_staging(batch);
        ID3D12CommandAllocator_Reset(batch->command_allocator);
        ID3D12GraphicsCommandList_Reset(upload_command_list, batch->command_allocator, NULL);
        batch->staging_used = 0;
        uploads_recording = 1;
        upload_serial++;
    }

    return upload_command_list;
}

static void print_debug_messages(void);

// 0 : what was recorded isn't valid, nothing was submitted.
static int submit_uploads(void)
{
    if (!uploads_recording)
    {
        return 1;
    }

    if (FAILED(ID3D12GraphicsCommandList_Close(upload_command_list)))
    {
        print_debug_messages();
        uploads_recording = 0;
        return 0;
    }

    ID3D12CommandList* lists[] = { (ID3D12CommandList*)upload_command_list };
    ID3D12CommandQueue_ExecuteCommandLists(command_queue, 1, lists);

    upload_batches[current_upload_batch].fence_value = signal_fence();
    current_upload_batch = (current_upload_batch + 1) % UPLOAD_BATCH_COUNT;
    uploads_recording = 0;
    return 1;
}

static ID3D12Resource* create_upload_buffer(D3D12_HEAP_TYPE heap, UINT64 size, void** out_mapped);

// Memory to copy from, with what upload_commands() gives right after. NULL : there's none left.
static uint8_t* allocate_staging(UINT64 size, ID3D12Resource** out_buffer, UINT64* out_offset)
{
    upload_commands();

    UploadBatch* batch = &upload_batches[current_upload_batch];
    const UINT64 alignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    UINT64 offset = (batch->staging_used + alignment - 1) & ~(alignment - 1);
    void* mapped = NULL;

    if (offset > 0 && offset + size > UPLOAD_BATCH_SIZE)
    {
        submit_uploads();
        upload_commands();
        batch = &upload_batches[current_upload_batch];
        offset = 0;
    }

    if (size > UPLOAD_BATCH_SIZE)
    {
        ID3D12Resource** large = SDL_realloc(batch->large, sizeof(ID3D12Resource*) * (size_t)(batch->large_count + 1));

        if (!large)
        {
            return NULL;
        }

        batch->large = large;
        large[batch->large_count] = create_upload_buffer(D3D12_HEAP_TYPE_UPLOAD, size, &mapped);

        if (!large[batch->large_count])
        {
            return NULL;
        }

        batch->staging_used = UPLOAD_BATCH_SIZE; // the next one goes with the next batch : they don't add up
        *out_buffer = large[batch->large_count++];
        *out_offset = 0;
        return mapped;
    }

    if (!batch->staging)
    {
        batch->staging = create_upload_buffer(D3D12_HEAP_TYPE_UPLOAD, UPLOAD_BATCH_SIZE, &mapped);
        batch->staging_mapped = mapped;
    }

    if (!batch->staging)
    {
        return NULL;
    }

    batch->staging_used = offset + size;
    *out_buffer = batch->staging;
    *out_offset = offset;
    return batch->staging_mapped + offset;
}

// Released once the GPU can't be using them anymore : up to two objects, and what's theirs in the tables.
static void retire(void* object, void* other, UINT srv_index, int storage_slot)
{
    if (retired_now.count == retired_now.capacity)
    {
        int capacity = SDL_max(256, retired_now.capacity * 2);
        Retired* items = SDL_realloc(retired_now.items, sizeof(Retired) * (size_t)capacity);

        if (!items)
        {
            return; // lost, rather than released under the GPU's feet
        }

        retired_now.items = items;
        retired_now.capacity = capacity;
    }

    Retired item = { { (IUnknown*)object, (IUnknown*)other }, srv_index, storage_slot };
    retired_now.items[retired_now.count++] = item;
}

static void destroy_uploads(void)
{
    for (int i = 0; i < UPLOAD_BATCH_COUNT; i++)
    {
        UploadBatch* batch = &upload_batches[i];
        free_large_staging(batch);

        if (batch->staging)
        {
            ID3D12Resource_Release(batch->staging);
        }

        if (batch->command_allocator)
        {
            ID3D12CommandAllocator_Release(batch->command_allocator);
        }

        SDL_free(batch->large);
        SDL_zerop(batch);
    }

    if (upload_command_list)
    {
        ID3D12GraphicsCommandList_Release(upload_command_list);
        upload_command_list = NULL;
    }

    for (UINT i = 0; i < FRAME_COUNT; i++)
    {
        SDL_free(retired[i].items);
        SDL_zero(retired[i]);
    }

    SDL_free(retired_now.items);
    SDL_zero(retired_now);
    current_upload_batch = 0;
}

static int create_render_target_commands(void)
{
    if (FAILED(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
        &IID_ID3D12CommandAllocator, (void**)&render_target_allocator)))
    {
        printf("Could not create the Direct3D 12 render-target command allocator.\n");
        return 0;
    }

    if (FAILED(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
        render_target_allocator, NULL, &IID_ID3D12GraphicsCommandList, (void**)&render_target_command_list)))
    {
        printf("Could not create the Direct3D 12 render-target command list.\n");
        return 0;
    }

    ID3D12GraphicsCommandList_Close(render_target_command_list);

    return 1;
}

static int upload_texture_pixels(Texture* texture, const uint8_t* pixels, UINT width, UINT height)
{
    D3D12_HEAP_PROPERTIES default_heap = { .Type = D3D12_HEAP_TYPE_DEFAULT };

    D3D12_RESOURCE_DESC texture_desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Width = width,
        .Height = height,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN
    };

    if (FAILED(ID3D12Device_CreateCommittedResource(device, &default_heap, D3D12_HEAP_FLAG_NONE,
        &texture_desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&texture->resource)))
    {
        printf("Could not create a Direct3D 12 texture resource.\n");
        return 0;
    }

    // CopyTextureRegion requires the source buffer's row pitch to be a multiple of
    // D3D12_TEXTURE_DATA_PITCH_ALIGNMENT (256 bytes), which is usually wider than the tight
    // width*4 rows the pixel data arrives in, hence the row-by-row copy into a padded buffer.
    UINT row_pitch = (width * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    ID3D12Resource* staging = NULL;
    UINT64 staging_offset = 0;
    uint8_t* mapped = allocate_staging((UINT64)row_pitch * height, &staging, &staging_offset);

    if (!mapped)
    {
        printf("Could not create a Direct3D 12 texture upload buffer.\n");
        ID3D12Resource_Release(texture->resource);
        return 0;
    }

    for (UINT row = 0; row < height; row++)
    {
        SDL_memcpy(mapped + (size_t)row * row_pitch, pixels + (size_t)row * width * 4, width * 4);
    }

    D3D12_TEXTURE_COPY_LOCATION destination = {
        .pResource = texture->resource,
        .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
        .SubresourceIndex = 0
    };

    D3D12_TEXTURE_COPY_LOCATION source = {
        .pResource = staging,
        .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
        .PlacedFootprint = {
            .Offset = staging_offset,
            .Footprint = {
                .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
                .Width = width,
                .Height = height,
                .Depth = 1,
                .RowPitch = row_pitch
            }
        }
    };

    ID3D12GraphicsCommandList* list = upload_commands();
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &destination, 0, 0, 0, &source, NULL);

    D3D12_RESOURCE_BARRIER barrier = { 0 };
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = texture->resource;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);

    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
        .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
        .Texture2D.MipLevels = 1
    };

    if (!create_srv(texture->resource, &srv_desc, &texture->srv_index))
    {
        retire(texture->resource, NULL, MAX_TEXTURES, -1); // its upload is recorded
        return 0;
    }

    texture->width = width;
    texture->height = height;

    return 1;
}

static int create_white_texture(void)
{
    uint8_t pixel[4] = { 255, 255, 255, 255 };
    return upload_texture_pixels(&built_in_white_texture, pixel, 1, 1);
}

// Optional : without them, the GPU time is reported as unknown.
static void create_timestamp_queries(void)
{
    if (FAILED(ID3D12CommandQueue_GetTimestampFrequency(command_queue, &timestamp_frequency)) || timestamp_frequency == 0)
    {
        return;
    }

    D3D12_QUERY_HEAP_DESC heap_desc = { .Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = 2 * FRAME_COUNT };

    if (FAILED(ID3D12Device_CreateQueryHeap(device, &heap_desc, &IID_ID3D12QueryHeap, (void**)&timestamp_heap)))
    {
        timestamp_heap = NULL;
        return;
    }

    D3D12_HEAP_PROPERTIES heap_properties = { .Type = D3D12_HEAP_TYPE_READBACK };
    D3D12_RESOURCE_DESC buffer_desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
        .Width = sizeof(UINT64) * 2 * FRAME_COUNT,
        .Height = 1,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .SampleDesc = { 1, 0 },
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR
    };

    if (FAILED(ID3D12Device_CreateCommittedResource(device, &heap_properties, D3D12_HEAP_FLAG_NONE, &buffer_desc,
        D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&timestamp_readback)))
    {
        ID3D12QueryHeap_Release(timestamp_heap);
        timestamp_heap = NULL;
        timestamp_readback = NULL;
    }
}

static void dx12_get_stats(RendererStats* stats)
{
    stats->backend = "DirectX 12";
    SDL_strlcpy(stats->gpu_name, gpu_name, sizeof(stats->gpu_name));
    stats->gpu_frame_ms = last_gpu_frame_ms;

    DXGI_QUERY_VIDEO_MEMORY_INFO memory;

    if (stats_adapter && SUCCEEDED(IDXGIAdapter3_QueryVideoMemoryInfo(stats_adapter, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory)))
    {
        stats->vram_used = memory.CurrentUsage;
        stats->vram_budget = memory.Budget;
    }
}

static int record_commands(void)
{
    if (FAILED(ID3D12CommandAllocator_Reset(command_allocators[frame_index])))
    {
        return 0;
    }

    if (FAILED(ID3D12GraphicsCommandList_Reset(command_list, command_allocators[frame_index], pipeline_state)))
    {
        return 0;
    }

    active_command_list = command_list;
    frame_recording = 1;
    gpu_frame_offset = 0;
    recorded_frames++;

    if (readback_pending[frame_index])
    {
        D3D12_RANGE range = { GPU_MAX_READBACK * frame_index, GPU_MAX_READBACK * frame_index + readback_pending[frame_index] };
        D3D12_RANGE nothing_written = { 0, 0 };
        void* mapped = NULL;

        if (SUCCEEDED(ID3D12Resource_Map(readback_buffer, 0, &range, &mapped)))
        {
            SDL_memcpy(readback_data, (const uint8_t*)mapped + range.Begin, readback_pending[frame_index]);
            ID3D12Resource_Unmap(readback_buffer, 0, &nothing_written);
            readback_arrived = 1;
        }

        readback_pending[frame_index] = 0;
    }

    if (timestamp_heap)
    {
        if (timestamp_pending[frame_index])
        {
            D3D12_RANGE range = { sizeof(UINT64) * 2 * frame_index, sizeof(UINT64) * 2 * (frame_index + 1) };
            void* mapped = NULL;

            if (SUCCEEDED(ID3D12Resource_Map(timestamp_readback, 0, &range, &mapped)))
            {
                const UINT64* times = (const UINT64*)mapped + 2 * frame_index;
                last_gpu_frame_ms = (float)((double)(times[1] - times[0]) * 1000.0 / (double)timestamp_frequency);
                D3D12_RANGE nothing_written = { 0, 0 };
                ID3D12Resource_Unmap(timestamp_readback, 0, &nothing_written);
            }

            timestamp_pending[frame_index] = 0;
        }

        ID3D12GraphicsCommandList_EndQuery(command_list, timestamp_heap, D3D12_QUERY_TYPE_TIMESTAMP, frame_index * 2);
    }

    ID3D12DescriptorHeap* heaps[] = { srv_heap };
    ID3D12GraphicsCommandList_SetDescriptorHeaps(command_list, 1, heaps);

    ID3D12GraphicsCommandList_SetGraphicsRootSignature(command_list, root_signature);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(command_list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    ScreenTransform transform = screen_transform_for_size((float)swapchain_width, (float)swapchain_height);
    ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(command_list, 0,
        sizeof(transform) / sizeof(float), &transform, 0);

    D3D12_VIEWPORT viewport = {
        .Width = (float)swapchain_width,
        .Height = (float)swapchain_height,
        .MinDepth = 0.0f,
        .MaxDepth = 1.0f
    };
    ID3D12GraphicsCommandList_RSSetViewports(command_list, 1, &viewport);

    D3D12_RECT scissor_rect = { 0, 0, (LONG)swapchain_width, (LONG)swapchain_height };
    ID3D12GraphicsCommandList_RSSetScissorRects(command_list, 1, &scissor_rect);

    D3D12_RESOURCE_BARRIER barrier = { 0 };
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = render_targets[frame_index];
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    ID3D12GraphicsCommandList_ResourceBarrier(command_list, 1, &barrier);

    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle;
    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(rtv_heap, &rtv_handle);
    rtv_handle.ptr += (SIZE_T)frame_index * rtv_descriptor_size;

    ID3D12GraphicsCommandList_OMSetRenderTargets(command_list, 1, &rtv_handle, FALSE, NULL);

    static const float clear_color[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    ID3D12GraphicsCommandList_ClearRenderTargetView(command_list, rtv_handle, clear_color, 0, NULL);

    vertex_write_offset = 0;
    vertex_buffer_full_reported = 0;

    return 1;
}

// A raw (ByteAddressBuffer) view of `resource` in the bindless table. 0 if it's full.
static int create_raw_buffer_srv(ID3D12Resource* resource, UINT64 size, UINT* out_index)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {
        .Format = DXGI_FORMAT_R32_TYPELESS,
        .ViewDimension = D3D12_SRV_DIMENSION_BUFFER,
        .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
        .Buffer = { .FirstElement = 0, .NumElements = (UINT)(size / 4), .Flags = D3D12_BUFFER_SRV_FLAG_RAW }
    };

    return create_srv(resource, &srv_desc, out_index);
}

// A buffer the CPU writes and shaders read, mapped for good : in the upload heap (D3D12_HEAP_TYPE_UPLOAD), which
// a graphics card reads through the PCIe bus, or in its own memory (GPU_UPLOAD_HEAP).
static ID3D12Resource* create_upload_buffer(D3D12_HEAP_TYPE heap, UINT64 size, void** out_mapped)
{
    D3D12_HEAP_PROPERTIES upload_heap = { .Type = heap };
    D3D12_RESOURCE_STATES state = heap == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON;

    D3D12_RESOURCE_DESC desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
        .Width = size,
        .Height = 1,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .Format = DXGI_FORMAT_UNKNOWN,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR
    };

    D3D12_RANGE no_read_range = { 0, 0 };
    ID3D12Resource* resource = NULL;

    if (FAILED(ID3D12Device_CreateCommittedResource(device, &upload_heap, D3D12_HEAP_FLAG_NONE,
        &desc, state, NULL, &IID_ID3D12Resource, (void**)&resource)))
    {
        return NULL;
    }

    if (FAILED(ID3D12Resource_Map(resource, 0, &no_read_range, out_mapped)))
    {
        ID3D12Resource_Release(resource);
        return NULL;
    }

    return resource;
}

static int create_gpu_frame_buffers(void)
{
    for (UINT i = 0; i < FRAME_COUNT; i++)
    {
        gpu_frame_buffers[i] = create_upload_buffer(D3D12_HEAP_TYPE_UPLOAD, GPU_FRAME_BUFFER_SIZE, &gpu_frame_mapped[i]);

        if (!gpu_frame_buffers[i])
        {
            printf("Could not create a Direct3D 12 frame buffer.\n");
            return 0;
        }

        if (!create_raw_buffer_srv(gpu_frame_buffers[i], GPU_FRAME_BUFFER_SIZE, &gpu_frame_srv[i]))
        {
            return 0;
        }
    }

    return 1;
}

static D3D12_RESOURCE_DESC describe_uav_buffer(UINT64 size)
{
    return (D3D12_RESOURCE_DESC){
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
        .Width = size,
        .Height = 1,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .Format = DXGI_FORMAT_UNKNOWN,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
    };
}

// A buffer the GPU writes, in the default heap : zeros at first.
static ID3D12Resource* create_uav_buffer(UINT64 size, D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES default_heap = { .Type = D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC desc = describe_uav_buffer(size);
    ID3D12Resource* buffer = NULL;

    if (FAILED(ID3D12Device_CreateCommittedResource(device, &default_heap, D3D12_HEAP_FLAG_NONE, &desc, state, NULL, &IID_ID3D12Resource, (void**)&buffer)))
    {
        return NULL;
    }

    return buffer;
}

// Writes a slot of g_rw_buffers. A NULL resource makes an empty view : binding tier 2 wants a valid
// descriptor in every slot of the table, used or not.
static void write_storage_uav(UINT slot, ID3D12Resource* resource, UINT64 size)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {
        .Format = DXGI_FORMAT_R32_TYPELESS,
        .ViewDimension = D3D12_UAV_DIMENSION_BUFFER,
        .Buffer = { .NumElements = (UINT)(size / 4), .Flags = D3D12_BUFFER_UAV_FLAG_RAW }
    };

    ID3D12Device_CreateUnorderedAccessView(device, resource, NULL, &uav_desc, srv_cpu_handle(storage_uav_base + slot));
}

static void release_list(RetiredList* list)
{
    for (int i = 0; i < list->count; i++)
    {
        const Retired* item = &list->items[i];
        release_srv_index(item->srv_index);

        if (item->storage_slot >= 0)
        {
            storage_used[item->storage_slot] = 0;
            write_storage_uav((UINT)item->storage_slot, NULL, 4);
        }

        for (int k = 0; k < 2; k++)
        {
            if (item->objects[k])
            {
                dx12_pool_release(item->objects[k]);
            }
        }
    }

    list->count = 0;
}

static ID3D12Resource* create_device_buffer(const void* data, UINT64 size);

// Without it, the attribute reads 0 : enough for everything but indirect draws.
static int create_instance_indices(void)
{
    uint32_t* indices = SDL_malloc(sizeof(uint32_t) * GPU_MAX_INSTANCE_INDEX);

    if (!indices)
    {
        return 0;
    }

    for (uint32_t i = 0; i < GPU_MAX_INSTANCE_INDEX; i++)
    {
        indices[i] = i;
    }

    instance_indices = create_device_buffer(indices, sizeof(uint32_t) * GPU_MAX_INSTANCE_INDEX);
    SDL_free(indices);

    return instance_indices != NULL;
}

static void create_driven_resources(void)
{
    // A contiguous block of the heap, reserved for good.
    storage_uav_base = next_srv_index;
    next_srv_index += GPU_MAX_STORAGE_BUFFERS;

    for (UINT i = 0; i < GPU_MAX_STORAGE_BUFFERS; i++)
    {
        write_storage_uav(i, NULL, 4);
    }

    // GpuIndirectDraw : a draw and nothing else. Drivers hand such a signature to the GPU's own multi-draw ;
    // a root constant written before each draw costs several times more, even for the draws of no instance.
    D3D12_INDIRECT_ARGUMENT_DESC argument = { .Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED };

    D3D12_COMMAND_SIGNATURE_DESC signature_desc = {
        .ByteStride = sizeof(GpuIndirectDraw),
        .NumArgumentDescs = 1,
        .pArgumentDescs = &argument
    };

    D3D12_HEAP_PROPERTIES readback_heap = { .Type = D3D12_HEAP_TYPE_READBACK };

    D3D12_RESOURCE_DESC readback_desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
        .Width = GPU_MAX_READBACK * FRAME_COUNT,
        .Height = 1,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR
    };

    driven_available =
        create_instance_indices() &&
        SUCCEEDED(ID3D12Device_CreateCommandSignature(device, &signature_desc, NULL, &IID_ID3D12CommandSignature, (void**)&draw_signature)) &&
        SUCCEEDED(ID3D12Device_CreateCommittedResource(device, &readback_heap, D3D12_HEAP_FLAG_NONE, &readback_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&readback_buffer));

    if (!driven_available)
    {
        printf("Could not create the Direct3D 12 indirect drawing objects : GPU-driven rendering is unavailable.\n");
    }
}

// Where shaders find a top-level structure, g_tlas[slot]. NULL : a scene without anything.
static void write_tlas_srv(UINT slot, ID3D12Resource* structure)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {
        .Format = DXGI_FORMAT_UNKNOWN,
        .ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE,
        .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
        .RaytracingAccelerationStructure.Location = structure ? ID3D12Resource_GetGPUVirtualAddress(structure) : 0
    };

    ID3D12Device_CreateShaderResourceView(device, NULL, &srv_desc, srv_cpu_handle(tlas_srv_base + slot));
}

static void create_ray_tracing_resources(void)
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options = { 0 };

    if (FAILED(ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options))) ||
        options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1 ||
        FAILED(ID3D12Device_QueryInterface(device, &IID_ID3D12Device5, (void**)&rt_device)))
    {
        return;
    }

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {
        .Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL,
        .Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD,
        .NumDescs = MAX_RAY_INSTANCES,
        .DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY
    };

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = { 0 };
    ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(rt_device, &inputs, &info);

    tlas_scratch = create_uav_buffer(info.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_COMMON);

    D3D12_HEAP_PROPERTIES upload_heap = { .Type = D3D12_HEAP_TYPE_UPLOAD };

    D3D12_RESOURCE_DESC instances_desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
        .Width = sizeof(D3D12_RAYTRACING_INSTANCE_DESC) * MAX_RAY_INSTANCES,
        .Height = 1,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .Format = DXGI_FORMAT_UNKNOWN,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR
    };

    D3D12_RANGE no_read_range = { 0, 0 };

    for (UINT i = 0; i < FRAME_COUNT; i++)
    {
        tlas_buffers[i] = create_uav_buffer(info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);

        if (!tlas_buffers[i] || FAILED(ID3D12Device_CreateCommittedResource(device, &upload_heap, D3D12_HEAP_FLAG_NONE, &instances_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&tlas_instances[i])) ||
            FAILED(ID3D12Resource_Map(tlas_instances[i], 0, &no_read_range, &tlas_instances_mapped[i])))
        {
            printf("Could not create the Direct3D 12 ray tracing resources : ray tracing is unavailable.\n");
            ID3D12Device5_Release(rt_device);
            rt_device = NULL;
            return;
        }

    }

    // Consecutive in the heap, reserved for good : the root signature's table covers them all.
    tlas_srv_base = next_srv_index;
    next_srv_index += FRAME_COUNT + 1;

    for (UINT i = 0; i < FRAME_COUNT; i++)
    {
        write_tlas_srv(i, tlas_buffers[i]);
    }

    write_tlas_srv(GPU_STATIC_RAY_SCENE, NULL);
}

int dx12_create_renderer(Window* target_window)
{
#ifdef PIRENEUS_UWP
    core_window = (IUnknown*)target_window;
#else
    window = (SDL_Window*)target_window;

    if (!get_hwnd())
    {
        return 0;
    }
#endif

    if (!create_device())
    {
        return 0;
    }

    dx12_pool_open(device);

    if (!create_command_queue())
    {
        return 0;
    }

    if (!create_swapchain())
    {
        return 0;
    }

    if (!create_render_targets())
    {
        return 0;
    }

    if (!create_srv_heap())
    {
        return 0;
    }

    if (!create_commands())
    {
        return 0;
    }

    if (!create_upload_commands())
    {
        return 0;
    }

    if (!create_render_target_commands())
    {
        return 0;
    }

    if (!create_root_signature())
    {
        return 0;
    }

    if (!create_pipeline_state())
    {
        return 0;
    }

    if (!create_vertex_buffers())
    {
        return 0;
    }

    if (!create_fence())
    {
        return 0;
    }

    if (!create_white_texture())
    {
        return 0;
    }

    if (!create_gpu_frame_buffers())
    {
        return 0;
    }

    create_driven_resources();
    create_ray_tracing_resources();
    create_timestamp_queries();

    DEBUG_LOG("[dx12] renderer ready (swapchain %ux%u)\n", swapchain_width, swapchain_height);

    return 1;
}

void dx12_destroy_texture(Texture* texture)
{
    if (!texture || texture == &built_in_white_texture)
    {
        return;
    }

    retire(texture->resource, texture->target_heap, texture->srv_index, -1);
    SDL_free(texture);

    DEBUG_LOG("[dx12] texture destroyed\n");
}

Texture* dx12_create_texture_from_pixels(const void* rgba_pixels, int width, int height)
{
    Texture* texture = SDL_calloc(1, sizeof(Texture));

    if (!upload_texture_pixels(texture, (const uint8_t*)rgba_pixels, (UINT)width, (UINT)height))
    {
        SDL_free(texture);
        return NULL;
    }

    DEBUG_LOG("[dx12] texture created from pixels (%dx%d)\n", width, height);

    return texture;
}

void dx12_texture_get_size(Texture* texture, int* out_width, int* out_height)
{
    *out_width = (int)texture->width;
    *out_height = (int)texture->height;
}

Texture* dx12_white_texture(void)
{
    return &built_in_white_texture;
}

void dx12_destroy_render_target(RenderTarget* target);

RenderTarget* dx12_create_render_target(int width, int height)
{
    RenderTarget* target = SDL_calloc(1, sizeof(RenderTarget));
    target->width = width;
    target->height = height;

    D3D12_HEAP_PROPERTIES default_heap = { .Type = D3D12_HEAP_TYPE_DEFAULT };

    D3D12_RESOURCE_DESC desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Width = (UINT64)width,
        .Height = (UINT)height,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
        .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
    };

    D3D12_CLEAR_VALUE clear_value = {
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .Color = { 0.0f, 0.0f, 0.0f, 1.0f }
    };

    // Created directly in PIXEL_SHADER_RESOURCE : begin_render_target_pass()/end_render_target_pass()
    // always barrier from/to that state, treating "readable like any other texture" as the target's
    // resting state between passes.
    if (FAILED(ID3D12Device_CreateCommittedResource(device, &default_heap, D3D12_HEAP_FLAG_NONE,
        &desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &clear_value, &IID_ID3D12Resource, (void**)&target->texture.resource)))
    {
        printf("Could not create a Direct3D 12 render target resource.\n");
        SDL_free(target);
        return NULL;
    }

    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc = { .Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1 };

    if (FAILED(ID3D12Device_CreateDescriptorHeap(device, &rtv_heap_desc, &IID_ID3D12DescriptorHeap, (void**)&target->rtv_heap)))
    {
        printf("Could not create a Direct3D 12 render target RTV heap.\n");
        ID3D12Resource_Release(target->texture.resource);
        SDL_free(target);
        return NULL;
    }

    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(target->rtv_heap, &target->rtv_handle);
    ID3D12Device_CreateRenderTargetView(device, target->texture.resource, NULL, target->rtv_handle);

    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
        .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
        .Texture2D.MipLevels = 1
    };

    if (!create_srv(target->texture.resource, &srv_desc, &target->texture.srv_index))
    {
        dx12_destroy_render_target(target);
        return NULL;
    }

    DEBUG_LOG("[dx12] render target created: %dx%d\n", width, height);

    return target;
}

void dx12_destroy_render_target(RenderTarget* target)
{
    if (!target)
    {
        return;
    }

    release_srv_index(target->texture.srv_index);
    ID3D12DescriptorHeap_Release(target->rtv_heap);
    ID3D12Resource_Release(target->texture.resource);
    SDL_free(target);

    DEBUG_LOG("[dx12] render target destroyed\n");
}

Texture* dx12_render_target_texture(RenderTarget* target)
{
    return &target->texture;
}

int dx12_begin_render_target_pass(RenderTarget* target)
{
    if (!target)
    {
        return 0;
    }

    if (FAILED(ID3D12CommandAllocator_Reset(render_target_allocator)))
    {
        return 0;
    }

    if (FAILED(ID3D12GraphicsCommandList_Reset(render_target_command_list, render_target_allocator, pipeline_state)))
    {
        return 0;
    }

    active_command_list = render_target_command_list;
    rendering_to_target = 1;
    render_target_vertex_write_offset = 0;
    active_render_target = target;

    ID3D12DescriptorHeap* heaps[] = { srv_heap };
    ID3D12GraphicsCommandList_SetDescriptorHeaps(active_command_list, 1, heaps);
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(active_command_list, root_signature);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(active_command_list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    ScreenTransform transform = screen_transform_for_size((float)target->width, (float)target->height);
    ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(active_command_list, 0,
        sizeof(transform) / sizeof(float), &transform, 0);

    D3D12_VIEWPORT viewport = {
        .Width = (float)target->width,
        .Height = (float)target->height,
        .MinDepth = 0.0f,
        .MaxDepth = 1.0f
    };
    ID3D12GraphicsCommandList_RSSetViewports(active_command_list, 1, &viewport);

    D3D12_RECT scissor_rect = { 0, 0, (LONG)target->width, (LONG)target->height };
    ID3D12GraphicsCommandList_RSSetScissorRects(active_command_list, 1, &scissor_rect);

    D3D12_RESOURCE_BARRIER barrier = { 0 };
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = target->texture.resource;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    ID3D12GraphicsCommandList_ResourceBarrier(active_command_list, 1, &barrier);

    ID3D12GraphicsCommandList_OMSetRenderTargets(active_command_list, 1, &target->rtv_handle, FALSE, NULL);

    static const float clear_color[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    ID3D12GraphicsCommandList_ClearRenderTargetView(active_command_list, target->rtv_handle, clear_color, 0, NULL);

    return 1;
}

void dx12_end_render_target_pass(void)
{
    D3D12_RESOURCE_BARRIER barrier = { 0 };
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = active_render_target->texture.resource;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    ID3D12GraphicsCommandList_ResourceBarrier(active_command_list, 1, &barrier);

    ID3D12GraphicsCommandList_Close(active_command_list);
    submit_uploads(); // what it uses may be in there

    ID3D12CommandList* lists[] = { (ID3D12CommandList*)active_command_list };
    ID3D12CommandQueue_ExecuteCommandLists(command_queue, 1, lists);

    dx12_wait_renderer_idle();

    rendering_to_target = 0;
    active_render_target = NULL;
}

int dx12_begin_frame(void)
{
    if (!resize_if_needed())
    {
        return 0;
    }

    if (!record_commands())
    {
        printf("Could not record the Direct3D 12 command list.\n");
        return 0;
    }

    return 1;
}

void dx12_draw_vertices(const Vertex* vertices, int vertex_count, Texture* texture)
{
    if (vertex_count <= 0 || !texture)
    {
        return;
    }

    ID3D12Resource* vertex_buffer = rendering_to_target ? render_target_vertex_buffer : vertex_buffers[frame_index];
    void* mapped = rendering_to_target ? render_target_vertex_buffer_mapped : vertex_buffer_mapped[frame_index];
    UINT* write_offset = rendering_to_target ? &render_target_vertex_write_offset : &vertex_write_offset;

    if (*write_offset + (UINT)vertex_count > VERTEX_BUFFER_SIZE / sizeof(Vertex))
    {
        // Once per frame : a full buffer usually drops many draws in a row.
        if (!vertex_buffer_full_reported)
        {
            printf("Direct3D 12 vertex buffer is full this frame : draw calls are dropped.\n");
            vertex_buffer_full_reported = 1;
        }

        return;
    }

    Vertex* destination = (Vertex*)mapped + *write_offset;
    SDL_memcpy(destination, vertices, sizeof(Vertex) * (size_t)vertex_count);

    D3D12_VERTEX_BUFFER_VIEW buffer_view = {
        .BufferLocation = ID3D12Resource_GetGPUVirtualAddress(vertex_buffer) + (UINT64)(*write_offset) * sizeof(Vertex),
        .SizeInBytes = (UINT)(sizeof(Vertex) * (size_t)vertex_count),
        .StrideInBytes = sizeof(Vertex)
    };
    ID3D12GraphicsCommandList_IASetVertexBuffers(active_command_list, 0, 1, &buffer_view);

    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(active_command_list, 1, srv_gpu_handle(texture->srv_index));

    ID3D12GraphicsCommandList_DrawInstanced(active_command_list, (UINT)vertex_count, 1, 0, 0);

    *write_offset += (UINT)vertex_count;
}

void dx12_set_scissor(int x, int y, int width, int height)
{
    D3D12_RECT scissor_rect = { (LONG)x, (LONG)y, (LONG)(x + width), (LONG)(y + height) };
    ID3D12GraphicsCommandList_RSSetScissorRects(active_command_list, 1, &scissor_rect);
}

void dx12_end_frame(void)
{
    D3D12_RESOURCE_BARRIER barrier = { 0 };
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = render_targets[frame_index];
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    ID3D12GraphicsCommandList_ResourceBarrier(command_list, 1, &barrier);

    if (timestamp_heap)
    {
        ID3D12GraphicsCommandList_EndQuery(command_list, timestamp_heap, D3D12_QUERY_TYPE_TIMESTAMP, frame_index * 2 + 1);
        ID3D12GraphicsCommandList_ResolveQueryData(command_list, timestamp_heap, D3D12_QUERY_TYPE_TIMESTAMP, frame_index * 2, 2,
            timestamp_readback, sizeof(UINT64) * 2 * frame_index);
        timestamp_pending[frame_index] = 1;
    }

    frame_recording = 0;

    if (FAILED(ID3D12GraphicsCommandList_Close(command_list)))
    {
        return;
    }

    submit_uploads(); // ahead of the frame, which uses them

    ID3D12CommandList* command_lists[] = { (ID3D12CommandList*)command_list };
    ID3D12CommandQueue_ExecuteCommandLists(command_queue, 1, command_lists);

    if (FAILED(IDXGISwapChain3_Present(swapchain, 1, 0)))
    {
        printf("Could not present the Direct3D 12 swapchain.\n");
        return;
    }

    if (!move_to_next_frame())
    {
        printf("Could not synchronize the Direct3D 12 frame.\n");
    }
}

void dx12_wait_renderer_idle(void)
{
    if (!command_queue || !fence)
    {
        return;
    }

    // Always a fresh fence value (see signal_fence()), never one already reached : re-signaling an old
    // value would let a later wait return while the GPU still runs that frame, and a command allocator
    // still in use would be reset (device removed).
    submit_uploads();
    wait_for_fence_value(signal_fence());

    for (int i = 0; i < UPLOAD_BATCH_COUNT; i++)
    {
        free_large_staging(&upload_batches[i]);
    }

    for (UINT i = 0; i < FRAME_COUNT; i++)
    {
        release_list(&retired[i]);
    }

    if (!frame_recording)
    {
        release_list(&retired_now);
    }
}

void dx12_gpu_destroy_static_ray_scene(void);

void dx12_destroy_renderer(void)
{
    print_debug_messages();

    frame_recording = 0;
    dx12_wait_renderer_idle();
    dx12_gpu_destroy_static_ray_scene();
    destroy_uploads();

    ID3D12Resource_Release(built_in_white_texture.resource);

    if (timestamp_readback)
    {
        ID3D12Resource_Release(timestamp_readback);
        timestamp_readback = NULL;
    }

    if (timestamp_heap)
    {
        ID3D12QueryHeap_Release(timestamp_heap);
        timestamp_heap = NULL;
    }

    if (stats_adapter)
    {
        IDXGIAdapter3_Release(stats_adapter);
        stats_adapter = NULL;
    }

    if (fence_event)
    {
        CloseHandle(fence_event);
    }

    if (fence)
    {
        ID3D12Fence_Release(fence);
    }

    for (UINT i = 0; i < FRAME_COUNT; i++)
    {
        if (vertex_buffers[i])
        {
            ID3D12Resource_Unmap(vertex_buffers[i], 0, NULL);
            ID3D12Resource_Release(vertex_buffers[i]);
        }
    }

    if (render_target_vertex_buffer)
    {
        ID3D12Resource_Unmap(render_target_vertex_buffer, 0, NULL);
        ID3D12Resource_Release(render_target_vertex_buffer);
    }

    if (render_target_command_list)
    {
        ID3D12GraphicsCommandList_Release(render_target_command_list);
    }

    if (render_target_allocator)
    {
        ID3D12CommandAllocator_Release(render_target_allocator);
    }

    if (pipeline_state)
    {
        ID3D12PipelineState_Release(pipeline_state);
    }

    if (instance_indices)
    {
        dx12_pool_release((IUnknown*)instance_indices);
        instance_indices = NULL;
    }

    if (draw_signature)
    {
        ID3D12CommandSignature_Release(draw_signature);
        draw_signature = NULL;
    }

    if (readback_buffer)
    {
        ID3D12Resource_Release(readback_buffer);
        readback_buffer = NULL;
    }

    if (gpu_root_signature)
    {
        ID3D12RootSignature_Release(gpu_root_signature);
    }

    for (UINT i = 0; i < FRAME_COUNT; i++)
    {
        if (tlas_buffers[i])
        {
            ID3D12Resource_Release(tlas_buffers[i]);
        }

        if (tlas_instances[i])
        {
            ID3D12Resource_Unmap(tlas_instances[i], 0, NULL);
            ID3D12Resource_Release(tlas_instances[i]);
        }
    }

    if (tlas_scratch)
    {
        ID3D12Resource_Release(tlas_scratch);
    }

    if (rt_device)
    {
        ID3D12Device5_Release(rt_device);
    }

    for (UINT i = 0; i < FRAME_COUNT; i++)
    {
        if (gpu_frame_buffers[i])
        {
            ID3D12Resource_Unmap(gpu_frame_buffers[i], 0, NULL);
            ID3D12Resource_Release(gpu_frame_buffers[i]);
        }
    }

    if (root_signature)
    {
        ID3D12RootSignature_Release(root_signature);
    }

    if (command_list)
    {
        ID3D12GraphicsCommandList_Release(command_list);
    }

    for (UINT i = 0; i < FRAME_COUNT; i++)
    {
        if (command_allocators[i])
        {
            ID3D12CommandAllocator_Release(command_allocators[i]);
        }
    }

    if (srv_heap)
    {
        ID3D12DescriptorHeap_Release(srv_heap);
    }

    release_render_targets();

    if (rtv_heap)
    {
        ID3D12DescriptorHeap_Release(rtv_heap);
    }

    if (swapchain)
    {
        IDXGISwapChain3_Release(swapchain);
    }

    if (command_queue)
    {
        ID3D12CommandQueue_Release(command_queue);
    }

    dx12_pool_close();

    if (device)
    {
        ID3D12Device_Release(device);
    }
}

// --- 3D ---------------------------------------------------------------------------------------

// Static data in the default heap, copied through an upload buffer, left readable by every stage.
static ID3D12Resource* create_device_buffer(const void* data, UINT64 size)
{
    ID3D12Resource* staging = NULL;
    UINT64 staging_offset = 0;
    uint8_t* mapped = allocate_staging(size, &staging, &staging_offset);

    if (!mapped)
    {
        return NULL;
    }

    SDL_memcpy(mapped, data, (size_t)size);

    D3D12_RESOURCE_DESC desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
        .Width = size,
        .Height = 1,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .Format = DXGI_FORMAT_UNKNOWN,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR
    };

    // Created in COMMON : buffers implicitly promote to COPY_DEST for the copy below.
    ID3D12Resource* buffer = dx12_pool_create(&desc, D3D12_RESOURCE_STATE_COMMON);

    if (!buffer)
    {
        return NULL;
    }

    ID3D12GraphicsCommandList* list = upload_commands();
    ID3D12GraphicsCommandList_CopyBufferRegion(list, buffer, 0, staging, staging_offset, size);

    D3D12_RESOURCE_BARRIER barrier = { 0 };
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = buffer;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_GENERIC_READ;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);

    return buffer;
}

void dx12_destroy_mesh(Mesh* mesh)
{
    for (int i = 0; i < mesh->blas_count; i++)
    {
        retire(mesh->blas[i].buffer, NULL, MAX_TEXTURES, -1);
    }

    retire(mesh->vertex_buffer, NULL, mesh->vertices_srv, -1);
    retire(mesh->index_buffer, NULL, mesh->indices_srv, -1);
    SDL_free(mesh->blas);
    SDL_free(mesh);

    DEBUG_LOG("[dx12] mesh destroyed\n");
}

// Takes the two buffers, even when it fails (NULL).
static Mesh* make_mesh(ID3D12Resource* vertex_buffer, int vertex_count, ID3D12Resource* index_buffer, int index_count)
{
    Mesh* mesh = SDL_calloc(1, sizeof(Mesh));
    UINT vertices_size = (UINT)(sizeof(MeshVertex) * (size_t)vertex_count);
    UINT indices_size = (UINT)(sizeof(uint32_t) * (size_t)index_count);
    mesh->vertex_buffer = vertex_buffer;
    mesh->index_buffer = index_buffer;

    mesh->vertex_view.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(mesh->vertex_buffer);
    mesh->vertex_view.SizeInBytes = vertices_size;
    mesh->vertex_view.StrideInBytes = sizeof(MeshVertex);

    mesh->index_view.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(mesh->index_buffer);
    mesh->index_view.SizeInBytes = indices_size;
    mesh->index_view.Format = DXGI_FORMAT_R32_UINT;

    mesh->index_count = (UINT)index_count;
    mesh->vertex_count = (UINT)vertex_count;
    mesh->indices_srv = MAX_TEXTURES;

    if (!create_raw_buffer_srv(mesh->vertex_buffer, vertices_size, &mesh->vertices_srv) ||
        !create_raw_buffer_srv(mesh->index_buffer, indices_size, &mesh->indices_srv))
    {
        dx12_destroy_mesh(mesh);
        return NULL;
    }

    DEBUG_LOG("[dx12] mesh created: %d vertices, %d indices\n", vertex_count, index_count);

    return mesh;
}

Mesh* dx12_create_mesh(const MeshVertex* vertices, int vertex_count, const uint32_t* indices, int index_count)
{
    ID3D12Resource* vertex_buffer = create_device_buffer(vertices, sizeof(MeshVertex) * (UINT64)vertex_count);
    ID3D12Resource* index_buffer = create_device_buffer(indices, sizeof(uint32_t) * (UINT64)index_count);

    if (!vertex_buffer || !index_buffer)
    {
        printf("Could not create the Direct3D 12 mesh buffers.\n");
        retire(vertex_buffer, index_buffer, MAX_TEXTURES, -1); // one of them may be being copied
        return NULL;
    }

    return make_mesh(vertex_buffer, vertex_count, index_buffer, index_count);
}

// --- GPU layer (gpu.h) -------------------------------------------------------------------------

// Depth textures are typeless so they can be both a depth target and sampled.
static DXGI_FORMAT to_dxgi_format(GpuFormat format)
{
    switch (format)
    {
    case GPU_FORMAT_RGBA8: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case GPU_FORMAT_RGBA8_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case GPU_FORMAT_RGBA16F: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case GPU_FORMAT_RGBA32F: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case GPU_FORMAT_RG16F: return DXGI_FORMAT_R16G16_FLOAT;
    case GPU_FORMAT_R16F: return DXGI_FORMAT_R16_FLOAT;
    case GPU_FORMAT_R32F: return DXGI_FORMAT_R32_FLOAT;
    case GPU_FORMAT_RG32F: return DXGI_FORMAT_R32G32_FLOAT;
    case GPU_FORMAT_R8: return DXGI_FORMAT_R8_UNORM;
    case GPU_FORMAT_D32: return DXGI_FORMAT_D32_FLOAT;
    case GPU_FORMAT_BC1: return DXGI_FORMAT_BC1_UNORM;
    case GPU_FORMAT_BC1_SRGB: return DXGI_FORMAT_BC1_UNORM_SRGB;
    case GPU_FORMAT_BC3: return DXGI_FORMAT_BC3_UNORM;
    case GPU_FORMAT_BC3_SRGB: return DXGI_FORMAT_BC3_UNORM_SRGB;
    case GPU_FORMAT_BC5: return DXGI_FORMAT_BC5_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

// Direct3D 12 always samples BC formats.
int dx12_gpu_format_supported(GpuFormat format)
{
    return to_dxgi_format(format) != DXGI_FORMAT_UNKNOWN;
}

int dx12_gpu_supported(void)
{
    // Unbounded descriptor tables need resource binding tier 2.
    D3D12_FEATURE_DATA_D3D12_OPTIONS options = { 0 };

    return SUCCEEDED(ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) &&
        options.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_2;
}

Texture* dx12_gpu_create_texture(const GpuTextureDesc* desc)
{
    Texture* texture = SDL_calloc(1, sizeof(Texture));
    texture->width = (UINT)desc->width;
    texture->height = (UINT)desc->height;
    texture->is_depth = desc->format == GPU_FORMAT_D32;
    texture->samples = (UINT)SDL_max(1, desc->samples);

    DXGI_FORMAT format = to_dxgi_format(desc->format);
    D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;

    if (desc->usage & GPU_USAGE_RENDER_TARGET)
    {
        flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    }

    if (desc->usage & GPU_USAGE_DEPTH_TARGET)
    {
        flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    }

    D3D12_HEAP_PROPERTIES default_heap = { .Type = D3D12_HEAP_TYPE_DEFAULT };

    D3D12_RESOURCE_DESC resource_desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Width = (UINT64)desc->width,
        .Height = (UINT)desc->height,
        .DepthOrArraySize = 1,
        .MipLevels = (UINT16)desc->mip_count,
        .Format = texture->is_depth ? DXGI_FORMAT_R32_TYPELESS : format,
        .SampleDesc.Count = texture->samples,
        .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
        .Flags = flags
    };

    D3D12_CLEAR_VALUE depth_clear = { .Format = DXGI_FORMAT_D32_FLOAT, .DepthStencil = { 1.0f, 0 } };
    int has_pixels = desc->mips[0] != NULL;

    if (has_pixels && flags == D3D12_RESOURCE_FLAG_NONE)
    {
        texture->resource = dx12_pool_create(&resource_desc, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    else if (FAILED(ID3D12Device_CreateCommittedResource(device, &default_heap, D3D12_HEAP_FLAG_NONE, &resource_desc,
        has_pixels ? D3D12_RESOURCE_STATE_COPY_DEST : SHADER_READ_STATE, texture->is_depth ? &depth_clear : NULL,
        &IID_ID3D12Resource, (void**)&texture->resource)))
    {
        texture->resource = NULL;
    }

    if (!texture->resource)
    {
        printf("Could not create a Direct3D 12 GPU texture (%dx%d).\n", desc->width, desc->height);
        SDL_free(texture);
        return NULL;
    }

    if (has_pixels)
    {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[GPU_MAX_MIPS];
        UINT row_counts[GPU_MAX_MIPS];
        UINT64 row_sizes[GPU_MAX_MIPS];
        UINT64 total_size = 0;

        ID3D12Device_GetCopyableFootprints(device, &resource_desc, 0, (UINT)desc->mip_count, 0, layouts, row_counts, row_sizes, &total_size);

        ID3D12Resource* staging = NULL;
        UINT64 staging_offset = 0;
        uint8_t* mapped = allocate_staging(total_size, &staging, &staging_offset);

        if (!mapped)
        {
            printf("Could not create a Direct3D 12 GPU texture upload buffer.\n");
            dx12_pool_release((IUnknown*)texture->resource);
            SDL_free(texture);
            return NULL;
        }

        // Row by row : rows of blocks for compressed formats (row_counts and row_sizes say so).
        for (int mip = 0; mip < desc->mip_count; mip++)
        {
            const uint8_t* source = (const uint8_t*)desc->mips[mip];

            for (UINT row = 0; row < row_counts[mip]; row++)
            {
                SDL_memcpy(mapped + layouts[mip].Offset + (size_t)row * layouts[mip].Footprint.RowPitch,
                    source + (size_t)row * (size_t)row_sizes[mip], (size_t)row_sizes[mip]);
            }
        }

        ID3D12GraphicsCommandList* list = upload_commands();

        for (int mip = 0; mip < desc->mip_count; mip++)
        {
            D3D12_TEXTURE_COPY_LOCATION destination = {
                .pResource = texture->resource,
                .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
                .SubresourceIndex = (UINT)mip
            };

            D3D12_TEXTURE_COPY_LOCATION source = {
                .pResource = staging,
                .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                .PlacedFootprint = layouts[mip]
            };

            source.PlacedFootprint.Offset += staging_offset;
            ID3D12GraphicsCommandList_CopyTextureRegion(list, &destination, 0, 0, 0, &source, NULL);
        }

        D3D12_RESOURCE_BARRIER barrier = { 0 };
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = texture->resource;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = SHADER_READ_STATE;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    }

    // Multisampled : a Texture2DMS view, read through g_textures_ms (t0 space4) rather than g_textures.
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {
        .Format = texture->is_depth ? DXGI_FORMAT_R32_FLOAT : format,
        .ViewDimension = texture->samples > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D,
        .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
        .Texture2D.MipLevels = texture->samples > 1 ? 0 : (UINT)desc->mip_count
    };

    if (!create_srv(texture->resource, &srv_desc, &texture->srv_index))
    {
        dx12_destroy_texture(texture);
        return NULL;
    }

    if (flags != D3D12_RESOURCE_FLAG_NONE)
    {
        D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {
            .Type = texture->is_depth ? D3D12_DESCRIPTOR_HEAP_TYPE_DSV : D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
            .NumDescriptors = 1
        };

        if (FAILED(ID3D12Device_CreateDescriptorHeap(device, &heap_desc, &IID_ID3D12DescriptorHeap, (void**)&texture->target_heap)))
        {
            printf("Could not create a Direct3D 12 GPU texture's target heap.\n");
            dx12_destroy_texture(texture);
            return NULL;
        }

        ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(texture->target_heap, &texture->target_handle);

        if (texture->is_depth)
        {
            D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc = {
                .Format = DXGI_FORMAT_D32_FLOAT,
                .ViewDimension = texture->samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D
            };
            ID3D12Device_CreateDepthStencilView(device, texture->resource, &dsv_desc, texture->target_handle);
        }
        else
        {
            ID3D12Device_CreateRenderTargetView(device, texture->resource, NULL, texture->target_handle);
        }
    }

    return texture;
}

uint32_t dx12_gpu_texture_index(Texture* texture)
{
    return texture->srv_index;
}

int dx12_gpu_texture_level_count(Texture* texture)
{
    D3D12_RESOURCE_DESC desc;
    ID3D12Resource_GetDesc(texture->resource, &desc);
    return (int)desc.MipLevels;
}

static void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, UINT subresource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = { 0 };
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    barrier.Transition.Subresource = subresource;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
}

Texture* dx12_gpu_resize_texture(Texture* source, int added)
{
    D3D12_RESOURCE_DESC desc;
    ID3D12Resource_GetDesc(source->resource, &desc);
    int source_levels = (int)desc.MipLevels;

    Texture* texture = SDL_calloc(1, sizeof(Texture));
    texture->width = added > 0 ? source->width << added : SDL_max(1u, source->width >> -added);
    texture->height = added > 0 ? source->height << added : SDL_max(1u, source->height >> -added);
    texture->samples = 1;
    desc.Width = texture->width;
    desc.Height = texture->height;
    desc.MipLevels = (UINT16)(source_levels + added);

    texture->resource = dx12_pool_create(&desc, D3D12_RESOURCE_STATE_COPY_DEST);

    if (!texture->resource)
    {
        printf("Could not create a Direct3D 12 GPU texture (%ux%u).\n", texture->width, texture->height);
        SDL_free(texture);
        return NULL;
    }

    ID3D12GraphicsCommandList* list = upload_commands();
    transition(list, source->resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, SHADER_READ_STATE, D3D12_RESOURCE_STATE_COPY_SOURCE);

    for (int level = SDL_max(0, added); level < source_levels + added; level++)
    {
        D3D12_TEXTURE_COPY_LOCATION to = { .pResource = texture->resource, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = (UINT)level };
        D3D12_TEXTURE_COPY_LOCATION from = { .pResource = source->resource, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
            .SubresourceIndex = (UINT)(level - added) };
        ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, 0, 0, 0, &from, NULL);
    }

    transition(list, source->resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, SHADER_READ_STATE);
    transition(list, texture->resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, SHADER_READ_STATE);

    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {
        .Format = desc.Format,
        .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
        .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
        .Texture2D.MipLevels = desc.MipLevels
    };


    if (!create_srv(texture->resource, &srv_desc, &texture->srv_index))
    {
        dx12_destroy_texture(texture);
        return NULL;
    }

    return texture;
}

int dx12_gpu_write_texture(Texture* texture, int level, int first_row, int row_count, const void* rows)
{
    D3D12_RESOURCE_DESC desc;
    ID3D12Resource_GetDesc(texture->resource, &desc);

    // The level's layout, then only that many of its rows.
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout;
    UINT level_rows = 0;
    UINT64 row_size = 0;
    ID3D12Device_GetCopyableFootprints(device, &desc, (UINT)level, 1, 0, &layout, &level_rows, &row_size, NULL);

    if (first_row < 0 || (UINT)(first_row + row_count) > level_rows)
    {
        return 0;
    }

    ID3D12Resource* staging = NULL;
    UINT64 staging_offset = 0;
    uint8_t* mapped = allocate_staging((UINT64)layout.Footprint.RowPitch * (UINT64)row_count, &staging, &staging_offset);

    if (!mapped)
    {
        return 0;
    }

    for (int row = 0; row < row_count; row++)
    {
        SDL_memcpy(mapped + (size_t)row * layout.Footprint.RowPitch, (const uint8_t*)rows + (size_t)row * (size_t)row_size, (size_t)row_size);
    }

    UINT block = layout.Footprint.Height / level_rows; // 4 for compressed formats
    layout.Offset = staging_offset;
    layout.Footprint.Height = (UINT)row_count * block;

    ID3D12GraphicsCommandList* list = upload_commands();
    D3D12_TEXTURE_COPY_LOCATION to = { .pResource = texture->resource, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = (UINT)level };
    D3D12_TEXTURE_COPY_LOCATION from = { .pResource = staging, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = layout };
    transition(list, texture->resource, (UINT)level, SHADER_READ_STATE, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, 0, (UINT)first_row * block, 0, &from, NULL);
    transition(list, texture->resource, (UINT)level, D3D12_RESOURCE_STATE_COPY_DEST, SHADER_READ_STATE);
    return 1;
}

void dx12_gpu_swap_textures(Texture* a, Texture* b)
{
    Texture held = *a;
    *a = *b;
    *b = held;
}

static ID3D12Resource* resize_device_buffer(ID3D12Resource* source, UINT64 kept, UINT64 size)
{
    D3D12_RESOURCE_DESC desc;
    ID3D12Resource_GetDesc(source, &desc);
    desc.Width = size;
    ID3D12Resource* buffer = dx12_pool_create(&desc, D3D12_RESOURCE_STATE_COMMON);

    if (!buffer)
    {
        return NULL;
    }

    // Both can be copied from or to as they are : in COMMON, which promotes by itself, or the source in GENERIC_READ.
    ID3D12GraphicsCommandList* list = upload_commands();
    ID3D12GraphicsCommandList_CopyBufferRegion(list, buffer, 0, source, 0, SDL_min(kept, size));
    transition(list, buffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_GENERIC_READ);
    return buffer;
}

Mesh* dx12_gpu_resize_mesh(Mesh* source, int vertex_count, int index_count)
{
    UINT64 vertices_size = sizeof(MeshVertex) * (UINT64)vertex_count;
    UINT64 indices_size = sizeof(uint32_t) * (UINT64)index_count;
    ID3D12Resource* vertices = resize_device_buffer(source->vertex_buffer, source->vertex_view.SizeInBytes, vertices_size);
    UINT64 vertices_serial = upload_serial;
    ID3D12Resource* indices = vertices ? resize_device_buffer(source->index_buffer, source->index_view.SizeInBytes, indices_size) : NULL;

    if (!indices)
    {
        printf("Could not create the Direct3D 12 mesh buffers.\n");

        if (vertices)
        {
            retire(vertices, NULL, MAX_TEXTURES, -1);
        }

        return NULL;
    }

    Mesh* mesh = make_mesh(vertices, vertex_count, indices, index_count);

    if (!mesh)
    {
        return NULL;
    }

    mesh->vertices_serial = vertices_serial;
    mesh->indices_serial = upload_serial;
    return mesh;
}

static int write_device_buffer(ID3D12Resource* buffer, UINT64* serial, UINT64 offset, const void* data, UINT64 size)
{
    ID3D12Resource* staging = NULL;
    UINT64 staging_offset = 0;
    uint8_t* mapped = size > 0 ? allocate_staging(size, &staging, &staging_offset) : NULL;

    if (!mapped)
    {
        return size == 0;
    }

    SDL_memcpy(mapped, data, (size_t)size);
    ID3D12GraphicsCommandList* list = upload_commands();

    if (*serial == upload_serial)
    {
        transition(list, buffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_STATE_COPY_DEST);
    }

    ID3D12GraphicsCommandList_CopyBufferRegion(list, buffer, offset, staging, staging_offset, size);
    transition(list, buffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_GENERIC_READ);
    *serial = upload_serial;
    return 1;
}

int dx12_gpu_write_mesh(Mesh* mesh, int first_vertex, const MeshVertex* vertices, int vertex_count, int first_index, const uint32_t* indices, int index_count)
{
    return write_device_buffer(mesh->vertex_buffer, &mesh->vertices_serial, sizeof(MeshVertex) * (UINT64)first_vertex, vertices,
            sizeof(MeshVertex) * (UINT64)vertex_count) &&
        write_device_buffer(mesh->index_buffer, &mesh->indices_serial, sizeof(uint32_t) * (UINT64)first_index, indices,
            sizeof(uint32_t) * (UINT64)index_count);
}

void dx12_gpu_swap_meshes(Mesh* a, Mesh* b)
{
    Mesh held = *a;
    *a = *b;
    *b = held;
}

int dx12_gpu_read_texture(Texture* texture, void* out_pixels, size_t size)
{
    if (texture->is_depth || texture->samples > 1)
    {
        return 0;
    }

    D3D12_RESOURCE_DESC desc;
    ID3D12Resource_GetDesc(texture->resource, &desc);

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    UINT rows = 0;
    UINT64 row_size = 0;
    UINT64 total = 0;
    ID3D12Device_GetCopyableFootprints(device, &desc, 0, 1, 0, &footprint, &rows, &row_size, &total);

    if (size < (size_t)row_size * rows)
    {
        return 0;
    }

    dx12_wait_renderer_idle();

    // Rows land 256-byte aligned in the readback buffer ; copied out tightly packed.
    D3D12_HEAP_PROPERTIES readback_heap = { .Type = D3D12_HEAP_TYPE_READBACK };
    D3D12_RESOURCE_DESC buffer_desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
        .Width = total,
        .Height = 1,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .Format = DXGI_FORMAT_UNKNOWN,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR
    };

    ID3D12Resource* readback = NULL;

    if (FAILED(ID3D12Device_CreateCommittedResource(device, &readback_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc,
        D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&readback)))
    {
        return 0;
    }

    ID3D12GraphicsCommandList* list = upload_commands();

    D3D12_RESOURCE_BARRIER barrier = { 0 };
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = texture->resource;
    barrier.Transition.StateBefore = SHADER_READ_STATE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);

    D3D12_TEXTURE_COPY_LOCATION destination = { .pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = footprint };
    D3D12_TEXTURE_COPY_LOCATION source = { .pResource = texture->resource, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &destination, 0, 0, 0, &source, NULL);

    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.StateAfter = SHADER_READ_STATE;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    dx12_wait_renderer_idle(); // submits it

    uint8_t* mapped = NULL;
    D3D12_RANGE read_range = { 0, (SIZE_T)total };

    if (FAILED(ID3D12Resource_Map(readback, 0, &read_range, (void**)&mapped)))
    {
        ID3D12Resource_Release(readback);
        return 0;
    }

    for (UINT row = 0; row < rows; row++)
    {
        SDL_memcpy((uint8_t*)out_pixels + (size_t)row * (size_t)row_size, mapped + footprint.Offset + (size_t)row * footprint.Footprint.RowPitch, (size_t)row_size);
    }

    D3D12_RANGE no_write = { 0, 0 };
    ID3D12Resource_Unmap(readback, 0, &no_write);
    ID3D12Resource_Release(readback);

    return 1;
}

void dx12_gpu_destroy_buffer(GpuBuffer* buffer)
{
    retire(buffer->resource, NULL, buffer->srv_index, buffer->is_storage ? (int)buffer->storage_index : -1);
    SDL_free(buffer);
}

GpuBuffer* dx12_gpu_create_buffer(const void* data, size_t size)
{
    GpuBuffer* buffer = SDL_calloc(1, sizeof(GpuBuffer));
    buffer->resource = create_device_buffer(data, size);

    if (!buffer->resource)
    {
        printf("Could not create a Direct3D 12 GPU buffer.\n");
        SDL_free(buffer);
        return NULL;
    }

    if (!create_raw_buffer_srv(buffer->resource, size, &buffer->srv_index))
    {
        dx12_gpu_destroy_buffer(buffer);
        return NULL;
    }

    return buffer;
}

GpuBuffer* dx12_gpu_create_dynamic_buffer(size_t size, void** out_mapped)
{
    GpuBuffer* buffer = SDL_calloc(1, sizeof(GpuBuffer));

    // Straight into the card's memory where the CPU sees all of it (resizable BAR, recent Windows 11) :
    // vertices are read by several passes, each time through the bus otherwise.
    D3D12_FEATURE_DATA_GPU_UPLOAD options = { 0 };

    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(device, FEATURE_GPU_UPLOAD, &options, sizeof(options))) && options.GPUUploadHeapSupported)
    {
        buffer->resource = create_upload_buffer(GPU_UPLOAD_HEAP, size, out_mapped);
    }

    if (!buffer->resource)
    {
        buffer->resource = create_upload_buffer(D3D12_HEAP_TYPE_UPLOAD, size, out_mapped);
    }

    if (!buffer->resource)
    {
        printf("Could not create a Direct3D 12 dynamic buffer.\n");
        SDL_free(buffer);
        return NULL;
    }

    if (!create_raw_buffer_srv(buffer->resource, size, &buffer->srv_index))
    {
        dx12_gpu_destroy_buffer(buffer);
        return NULL;
    }

    return buffer;
}

uint32_t dx12_gpu_buffer_index(GpuBuffer* buffer)
{
    return buffer->srv_index;
}

uint32_t dx12_gpu_mesh_vertices_index(Mesh* mesh)
{
    return mesh->vertices_srv;
}

uint32_t dx12_gpu_mesh_indices_index(Mesh* mesh)
{
    return mesh->indices_srv;
}

GpuFrameAllocation dx12_gpu_frame_alloc(size_t size)
{
    GpuFrameAllocation allocation = { NULL, 0, 0 };
    UINT aligned = (gpu_frame_offset + 255u) & ~255u;

    if (aligned + size > GPU_FRAME_BUFFER_SIZE)
    {
        return allocation;
    }

    allocation.mapped = (uint8_t*)gpu_frame_mapped[frame_index] + aligned;
    allocation.buffer_index = gpu_frame_srv[frame_index];
    allocation.offset = aligned;
    gpu_frame_offset = aligned + (UINT)size;

    return allocation;
}

// What the debug layer has to say, when it's installed (Debug builds).
static void print_debug_messages(void)
{
#ifndef NDEBUG
    ID3D12InfoQueue* queue = NULL;

    if (FAILED(ID3D12Device_QueryInterface(device, &IID_ID3D12InfoQueue, (void**)&queue)))
    {
        return;
    }

    UINT64 count = ID3D12InfoQueue_GetNumStoredMessages(queue);

    for (UINT64 i = 0; i < count; i++)
    {
        SIZE_T length = 0;
        ID3D12InfoQueue_GetMessage(queue, i, NULL, &length);

        D3D12_MESSAGE* message = SDL_malloc(length);

        if (message && SUCCEEDED(ID3D12InfoQueue_GetMessage(queue, i, message, &length)) && message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR)
        {
            printf("[d3d12] %s\n", message->pDescription);
        }

        SDL_free(message);
    }

    ID3D12InfoQueue_ClearStoredMessages(queue);
    ID3D12InfoQueue_Release(queue);
#endif
}

GpuPipeline* dx12_gpu_create_pipeline(const GpuPipelineDesc* desc)
{
    size_t vs_size = 0;
    size_t ps_size = 0;
    uint8_t* vs_code = renderer_load_shader(desc->vertex_shader, ".cso", &vs_size);
    uint8_t* ps_code = desc->fragment_shader ? renderer_load_shader(desc->fragment_shader, ".cso", &ps_size) : NULL;

    if (!vs_code || (desc->fragment_shader && !ps_code))
    {
        printf("Could not load the '%s' / '%s' shaders.\n", desc->vertex_shader, desc->fragment_shader ? desc->fragment_shader : "");
        SDL_free(vs_code);
        SDL_free(ps_code);
        return NULL;
    }

    // Shaders that don't read it ignore it.
    D3D12_INPUT_ELEMENT_DESC instance_index = { "DRAW_INSTANCE", 0, DXGI_FORMAT_R32_UINT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 };

    D3D12_GRAPHICS_PIPELINE_STATE_DESC state = { 0 };
    state.pRootSignature = gpu_root_signature;
    state.InputLayout.pInputElementDescs = &instance_index;
    state.InputLayout.NumElements = 1;
    state.VS.pShaderBytecode = vs_code;
    state.VS.BytecodeLength = vs_size;
    state.PS.pShaderBytecode = ps_code;
    state.PS.BytecodeLength = ps_size;
    state.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    state.RasterizerState.CullMode = desc->cull_back ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
    state.RasterizerState.FrontCounterClockwise = TRUE;
    state.RasterizerState.DepthClipEnable = TRUE;
    state.RasterizerState.DepthBias = (INT)desc->depth_bias_constant;
    state.RasterizerState.SlopeScaledDepthBias = desc->depth_bias_slope;
    state.DepthStencilState.DepthEnable = desc->depth_test || desc->depth_write;
    state.DepthStencilState.DepthWriteMask = desc->depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    state.DepthStencilState.DepthFunc = desc->depth_test && !desc->depth_always ? D3D12_COMPARISON_FUNC_LESS_EQUAL : D3D12_COMPARISON_FUNC_ALWAYS;
    state.DSVFormat = to_dxgi_format(desc->depth_format);
    state.SampleMask = UINT_MAX;
    state.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    state.NumRenderTargets = (UINT)desc->color_count;
    state.SampleDesc.Count = (UINT)SDL_max(1, desc->samples);

    for (int i = 0; i < desc->color_count; i++)
    {
        D3D12_RENDER_TARGET_BLEND_DESC* blend = &state.BlendState.RenderTarget[i];
        state.RTVFormats[i] = to_dxgi_format(desc->color_formats[i]);
        blend->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        blend->BlendEnable = desc->blend != GPU_BLEND_NONE;
        blend->SrcBlend = desc->blend == GPU_BLEND_ALPHA ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_ONE;
        blend->DestBlend = desc->blend == GPU_BLEND_ADD ? D3D12_BLEND_ONE :
            desc->blend == GPU_BLEND_ATTENUATE ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_INV_SRC_ALPHA;
        blend->BlendOp = D3D12_BLEND_OP_ADD;
        blend->SrcBlendAlpha = D3D12_BLEND_ONE;
        blend->DestBlendAlpha = D3D12_BLEND_ONE;
        blend->BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }

    state.BlendState.IndependentBlendEnable = FALSE;

    GpuPipeline* pipeline = SDL_calloc(1, sizeof(GpuPipeline));
    HRESULT hr = ID3D12Device_CreateGraphicsPipelineState(device, &state, &IID_ID3D12PipelineState, (void**)&pipeline->state);

    SDL_free(vs_code);
    SDL_free(ps_code);

    if (FAILED(hr))
    {
        print_debug_messages();
        printf("Could not create the Direct3D 12 '%s' / '%s' pipeline (0x%08lx).\n", desc->vertex_shader, desc->fragment_shader ? desc->fragment_shader : "", (unsigned long)hr);
        SDL_free(pipeline);
        return NULL;
    }

    return pipeline;
}

void dx12_gpu_destroy_pipeline(GpuPipeline* pipeline)
{
    ID3D12PipelineState_Release(pipeline->state);
    SDL_free(pipeline);
}

static void transition_texture(Texture* texture, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = { 0 };
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = texture->resource;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    ID3D12GraphicsCommandList_ResourceBarrier(command_list, 1, &barrier);
}

void dx12_gpu_begin_pass(const GpuPassDesc* pass)
{
    D3D12_CPU_DESCRIPTOR_HANDLE color_handles[GPU_MAX_COLOR_TARGETS];
    UINT width = 0;
    UINT height = 0;

    gpu_pass_color_count = pass->color_count;
    gpu_pass_depth = pass->depth;

    for (int i = 0; i < pass->color_count; i++)
    {
        Texture* texture = pass->colors[i].texture;

        gpu_pass_colors[i] = texture;
        color_handles[i] = texture->target_handle;
        width = texture->width;
        height = texture->height;
        transition_texture(texture, SHADER_READ_STATE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }

    if (pass->depth)
    {
        width = pass->depth->width;
        height = pass->depth->height;
        transition_texture(pass->depth, SHADER_READ_STATE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    }

    ID3D12GraphicsCommandList_OMSetRenderTargets(command_list, (UINT)pass->color_count, pass->color_count ? color_handles : NULL, FALSE,
        pass->depth ? &pass->depth->target_handle : NULL);

    for (int i = 0; i < pass->color_count; i++)
    {
        if (pass->colors[i].load == GPU_LOAD_CLEAR)
        {
            ID3D12GraphicsCommandList_ClearRenderTargetView(command_list, color_handles[i], pass->colors[i].clear, 0, NULL);
        }
    }

    if (pass->depth && pass->depth_load == GPU_LOAD_CLEAR)
    {
        ID3D12GraphicsCommandList_ClearDepthStencilView(command_list, pass->depth->target_handle, D3D12_CLEAR_FLAG_DEPTH, pass->depth_clear, 0, 0, NULL);
    }

    D3D12_VIEWPORT viewport = { 0.0f, 0.0f, (float)width, (float)height, 0.0f, 1.0f };
    ID3D12GraphicsCommandList_RSSetViewports(command_list, 1, &viewport);

    D3D12_RECT scissor_rect = { 0, 0, (LONG)width, (LONG)height };
    ID3D12GraphicsCommandList_RSSetScissorRects(command_list, 1, &scissor_rect);

    ID3D12GraphicsCommandList_SetGraphicsRootSignature(command_list, gpu_root_signature);
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(command_list, 1, srv_gpu_handle(0));
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(command_list, 2, srv_gpu_handle(0));
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(command_list, 4, srv_gpu_handle(0));

    if (rt_device)
    {
        ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(command_list, 3, srv_gpu_handle(tlas_srv_base));
    }

    ID3D12GraphicsCommandList_IASetPrimitiveTopology(command_list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // The 2D quads bind their own over it before each draw.
    D3D12_VERTEX_BUFFER_VIEW instance_view = { 0 };

    if (instance_indices)
    {
        instance_view.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(instance_indices);
        instance_view.SizeInBytes = sizeof(uint32_t) * GPU_MAX_INSTANCE_INDEX;
        instance_view.StrideInBytes = sizeof(uint32_t);
    }

    ID3D12GraphicsCommandList_IASetVertexBuffers(command_list, 0, 1, &instance_view);
}

void dx12_gpu_end_pass(void)
{
    for (int i = 0; i < gpu_pass_color_count; i++)
    {
        transition_texture(gpu_pass_colors[i], D3D12_RESOURCE_STATE_RENDER_TARGET, SHADER_READ_STATE);
    }

    if (gpu_pass_depth)
    {
        transition_texture(gpu_pass_depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, SHADER_READ_STATE);
    }

    gpu_pass_color_count = 0;
    gpu_pass_depth = NULL;

    // Back to the window's 2D state, as record_commands() set it up.
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle = current_rtv_handle();

    ID3D12GraphicsCommandList_SetPipelineState(command_list, pipeline_state);
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(command_list, root_signature);

    ScreenTransform transform = screen_transform_for_size((float)swapchain_width, (float)swapchain_height);
    ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(command_list, 0, sizeof(transform) / sizeof(float), &transform, 0);

    ID3D12GraphicsCommandList_OMSetRenderTargets(command_list, 1, &rtv_handle, FALSE, NULL);

    D3D12_VIEWPORT viewport = { 0.0f, 0.0f, (float)swapchain_width, (float)swapchain_height, 0.0f, 1.0f };
    ID3D12GraphicsCommandList_RSSetViewports(command_list, 1, &viewport);

    D3D12_RECT scissor_rect = { 0, 0, (LONG)swapchain_width, (LONG)swapchain_height };
    ID3D12GraphicsCommandList_RSSetScissorRects(command_list, 1, &scissor_rect);
}

void dx12_gpu_bind_pipeline(GpuPipeline* pipeline)
{
    ID3D12GraphicsCommandList_SetPipelineState(command_list, pipeline->state);
}

void dx12_gpu_set_viewport(int x, int y, int width, int height)
{
    D3D12_VIEWPORT viewport = { (float)x, (float)y, (float)width, (float)height, 0.0f, 1.0f };
    ID3D12GraphicsCommandList_RSSetViewports(command_list, 1, &viewport);

    D3D12_RECT scissor_rect = { x, y, x + width, y + height };
    ID3D12GraphicsCommandList_RSSetScissorRects(command_list, 1, &scissor_rect);
}

void dx12_gpu_push_constants(const void* data, int size)
{
    ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(command_list, 0, (UINT)size / 4, data, 0);
}

void dx12_gpu_draw(int vertex_count)
{
    ID3D12GraphicsCommandList_DrawInstanced(command_list, (UINT)vertex_count, 1, 0, 0);
}

void dx12_gpu_draw_indexed_instanced(Mesh* mesh, int first_index, int index_count, int instance_count)
{
    ID3D12GraphicsCommandList_IASetIndexBuffer(command_list, &mesh->index_view);
    ID3D12GraphicsCommandList_DrawIndexedInstanced(command_list, (UINT)index_count, (UINT)instance_count, (UINT)first_index, 0, 0);
}

static void uav_barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* resource)
{
    D3D12_RESOURCE_BARRIER barrier = { 0 };
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = resource;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
}

// --- GPU-driven rendering (the end of gpu.h) ---

int dx12_gpu_driven_supported(void)
{
    return driven_available && dx12_gpu_supported();
}

GpuBuffer* dx12_gpu_create_storage_buffer(size_t size)
{
    UINT slot = 0;

    while (slot < GPU_MAX_STORAGE_BUFFERS && storage_used[slot])
    {
        slot++;
    }

    // Committed resources are created zero-filled.
    ID3D12Resource* resource = slot < GPU_MAX_STORAGE_BUFFERS ? create_uav_buffer(size, D3D12_RESOURCE_STATE_COMMON) : NULL;

    if (!resource)
    {
        printf("Could not create a Direct3D 12 storage buffer : no slot left, or out of memory.\n");
        return NULL;
    }

    GpuBuffer* buffer = SDL_calloc(1, sizeof(GpuBuffer));
    buffer->resource = resource;

    if (!create_raw_buffer_srv(resource, size, &buffer->srv_index))
    {
        dx12_gpu_destroy_buffer(buffer);
        return NULL;
    }

    buffer->is_storage = 1;
    buffer->storage_index = slot;
    buffer->state = D3D12_RESOURCE_STATE_COMMON;

    storage_used[slot] = 1;
    write_storage_uav(slot, resource, size);

    return buffer;
}

uint32_t dx12_gpu_storage_index(GpuBuffer* buffer)
{
    return buffer->storage_index;
}

// The list compute work goes to : the frame's, or the one gpu_begin_compute() opened.
static ID3D12GraphicsCommandList* work_list(void)
{
    return compute_list ? compute_list : command_list;
}

static void transition_storage(GpuBuffer* buffer, D3D12_RESOURCE_STATES state)
{
    D3D12_RESOURCE_STATES before = buffer->state_frame == recorded_frames ? buffer->state : D3D12_RESOURCE_STATE_COMMON;

    buffer->state = state;
    buffer->state_frame = recorded_frames;

    if (before == state)
    {
        if (state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        {
            uav_barrier(work_list(), buffer->resource);
        }

        return;
    }

    D3D12_RESOURCE_BARRIER barrier = { 0 };
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = buffer->resource;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = state;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    ID3D12GraphicsCommandList_ResourceBarrier(work_list(), 1, &barrier);
}

void dx12_gpu_buffer_barrier(GpuBuffer* buffer, GpuBufferUse use)
{
    transition_storage(buffer, use == GPU_BUFFER_COMPUTE_WRITE ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS :
        use == GPU_BUFFER_INDIRECT ? D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT : SHADER_READ_STATE);
}

GpuPipeline* dx12_gpu_create_compute_pipeline(const char* compute_shader)
{
    size_t size = 0;
    uint8_t* code = renderer_load_shader(compute_shader, ".cso", &size);

    if (!code)
    {
        printf("Could not load the '%s' shader.\n", compute_shader);
        return NULL;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC state = {
        .pRootSignature = gpu_root_signature,
        .CS = { code, size }
    };

    GpuPipeline* pipeline = SDL_calloc(1, sizeof(GpuPipeline));
    HRESULT hr = ID3D12Device_CreateComputePipelineState(device, &state, &IID_ID3D12PipelineState, (void**)&pipeline->state);
    SDL_free(code);

    if (FAILED(hr))
    {
        print_debug_messages();
        printf("Could not create the Direct3D 12 '%s' pipeline (0x%08lx).\n", compute_shader, (unsigned long)hr);
        SDL_free(pipeline);
        return NULL;
    }

    return pipeline;
}

void dx12_gpu_dispatch(GpuPipeline* pipeline, const void* constants, int size, int groups_x, int groups_y)
{
    ID3D12GraphicsCommandList* list = work_list();

    // Compute has a root signature and root arguments of its own : the graphics ones are left as they are.
    ID3D12GraphicsCommandList_SetPipelineState(list, pipeline->state);
    ID3D12GraphicsCommandList_SetComputeRootSignature(list, gpu_root_signature);
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(list, 0, (UINT)size / 4, constants, 0);
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, 1, srv_gpu_handle(0));
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, 2, srv_gpu_handle(0));

    if (rt_device)
    {
        ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, 3, srv_gpu_handle(tlas_srv_base));
    }

    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, 4, srv_gpu_handle(0));
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, 5, srv_gpu_handle(storage_uav_base));
    ID3D12GraphicsCommandList_Dispatch(list, (UINT)groups_x, (UINT)groups_y, 1);

    // Back to the window's 2D pipeline, as gpu_end_pass() leaves it.
    ID3D12GraphicsCommandList_SetPipelineState(list, pipeline_state);
}

void dx12_gpu_draw_indexed_indirect(Mesh* mesh, GpuBuffer* commands, size_t offset, int count)
{
    ID3D12GraphicsCommandList_IASetIndexBuffer(command_list, &mesh->index_view);
    ID3D12GraphicsCommandList_ExecuteIndirect(command_list, draw_signature, (UINT)count, commands->resource, offset, NULL, 0);
}

void dx12_gpu_request_readback(GpuBuffer* buffer, size_t size)
{
    transition_storage(buffer, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ID3D12GraphicsCommandList_CopyBufferRegion(command_list, readback_buffer, GPU_MAX_READBACK * (UINT64)frame_index, buffer->resource, 0, size);
    readback_pending[frame_index] = size;
}

const void* dx12_gpu_readback(void)
{
    return readback_arrived ? readback_data : NULL;
}

int dx12_gpu_raytracing_supported(void)
{
    return rt_device != NULL;
}

// Builds an acceleration structure, ahead of the next frame. NULL if there's no memory for it.
static ID3D12Resource* build_structure(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS* inputs)
{
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = { 0 };
    ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(rt_device, inputs, &info);

    // From the pool : streamed meshes have theirs built again each time they change.
    D3D12_RESOURCE_DESC result_desc = describe_uav_buffer(info.ResultDataMaxSizeInBytes);
    D3D12_RESOURCE_DESC scratch_desc = describe_uav_buffer(info.ScratchDataSizeInBytes);
    ID3D12Resource* result = dx12_pool_create(&result_desc, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
    ID3D12Resource* scratch = dx12_pool_create(&scratch_desc, D3D12_RESOURCE_STATE_COMMON);

    if (!result || !scratch)
    {
        printf("Could not allocate a Direct3D 12 acceleration structure.\n");

        if (result)
        {
            dx12_pool_release((IUnknown*)result);
        }

        if (scratch)
        {
            dx12_pool_release((IUnknown*)scratch);
        }

        return NULL;
    }

    ID3D12GraphicsCommandList4* list = NULL;
    ID3D12GraphicsCommandList_QueryInterface(upload_commands(), &IID_ID3D12GraphicsCommandList4, (void**)&list);

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build = {
        .DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(result),
        .Inputs = *inputs,
        .ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(scratch)
    };

    ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(list, &build, 0, NULL);
    uav_barrier(upload_command_list, result);
    ID3D12GraphicsCommandList4_Release(list);
    retire(scratch, NULL, MAX_TEXTURES, -1);

    return result;
}

// The structure for this range of the mesh's triangles, built the first time it's needed. NULL : not yet.
static const Blas* ensure_blas(Mesh* mesh, UINT first_index, UINT index_count)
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

    if (built_triangles > 0 && built_triangles + index_count / 3 > MAX_BUILT_TRIANGLES)
    {
        return NULL;
    }

    built_triangles += index_count / 3;
    mesh->blas_hint = mesh->blas_count + 1; // where the one built now will be

    D3D12_RAYTRACING_GEOMETRY_DESC geometry = {
        .Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES,
        .Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
        .Triangles = {
            .IndexFormat = DXGI_FORMAT_R32_UINT,
            .VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT,
            .IndexCount = index_count,
            .VertexCount = mesh->vertex_count,
            .IndexBuffer = ID3D12Resource_GetGPUVirtualAddress(mesh->index_buffer) + (UINT64)first_index * sizeof(uint32_t),
            .VertexBuffer = { ID3D12Resource_GetGPUVirtualAddress(mesh->vertex_buffer), sizeof(MeshVertex) }
        }
    };

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {
        .Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL,
        .Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE,
        .NumDescs = 1,
        .DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY,
        .pGeometryDescs = &geometry
    };

    ID3D12Resource* result = build_structure(&inputs);

    if (!result)
    {
        return NULL;
    }

    mesh->blas = SDL_realloc(mesh->blas, sizeof(Blas) * (size_t)(mesh->blas_count + 1));
    Blas* blas = &mesh->blas[mesh->blas_count++];
    blas->first_index = first_index;
    blas->index_count = index_count;
    blas->buffer = result;

    return blas;
}

uint32_t dx12_gpu_build_ray_scene(const GpuRayInstance* instances, int count)
{
    if (!rt_device)
    {
        return 0;
    }

    count = SDL_min(count, MAX_RAY_INSTANCES);
    built_triangles = 0;

    D3D12_RAYTRACING_INSTANCE_DESC* out = tlas_instances_mapped[frame_index];

    for (int i = 0; i < count; i++)
    {
        const Blas* blas = !instances[i].mesh ? NULL : ensure_blas(instances[i].mesh, (UINT)instances[i].first_index, (UINT)instances[i].index_count);

        SDL_memcpy(out[i].Transform, instances[i].transform, sizeof(out[i].Transform));
        out[i].InstanceID = (UINT)i;
        out[i].InstanceMask = 0xFF;
        out[i].InstanceContributionToHitGroupIndex = 0;
        out[i].Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE | (instances[i].alpha_tested ? D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE : 0);
        out[i].AccelerationStructure = blas ? ID3D12Resource_GetGPUVirtualAddress(blas->buffer) : 0;
    }

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build = {
        .DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas_buffers[frame_index]),
        .Inputs = {
            .Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL,
            .Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD,
            .NumDescs = (UINT)count,
            .DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY,
            .InstanceDescs = ID3D12Resource_GetGPUVirtualAddress(tlas_instances[frame_index])
        },
        .ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas_scratch)
    };

    ID3D12GraphicsCommandList4* list = NULL;
    ID3D12GraphicsCommandList_QueryInterface(command_list, &IID_ID3D12GraphicsCommandList4, (void**)&list);

    uav_barrier(command_list, tlas_scratch); // shared between frames
    ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(list, &build, 0, NULL);
    uav_barrier(command_list, tlas_buffers[frame_index]);

    ID3D12GraphicsCommandList4_Release(list);

    return frame_index;
}

// --- Compute work outside frames (the end of gpu.h) ---

int dx12_gpu_begin_compute(void)
{
    if (compute_list)
    {
        return 0;
    }

    // The frames and uploads before : not to be counted, and a list of its own.
    dx12_wait_renderer_idle();

    ID3D12DescriptorHeap* heaps[] = { srv_heap };
    ID3D12GraphicsCommandList_SetDescriptorHeaps(upload_commands(), 1, heaps);

    // Another list : storage buffers are back to COMMON (transition_storage()).
    compute_list = upload_command_list;
    recorded_frames++;

    return 1;
}

float dx12_gpu_end_compute(void)
{
    compute_list = NULL;
    recorded_frames++;

    Uint64 start = SDL_GetPerformanceCounter();

    if (!submit_uploads())
    {
        return -1.0f;
    }

    dx12_wait_renderer_idle();

    if (FAILED(ID3D12Device_GetDeviceRemovedReason(device)))
    {
        print_debug_messages();
        printf("The GPU was lost during a computation (0x%08lx).\n", (unsigned long)ID3D12Device_GetDeviceRemovedReason(device));
        return -1.0f;
    }

    return (float)((double)(SDL_GetPerformanceCounter() - start) * 1000.0 / (double)SDL_GetPerformanceFrequency());
}

int dx12_gpu_read_buffer(GpuBuffer* buffer, size_t offset, void* out_data, size_t size)
{
    D3D12_HEAP_PROPERTIES readback_heap = { .Type = D3D12_HEAP_TYPE_READBACK };
    D3D12_RESOURCE_DESC desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
        .Width = size,
        .Height = 1,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .Format = DXGI_FORMAT_UNKNOWN,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR
    };

    ID3D12Resource* readback = NULL;

    if (FAILED(ID3D12Device_CreateCommittedResource(device, &readback_heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&readback)))
    {
        return 0;
    }

    // Buffers in COMMON are promoted to COPY_SOURCE by the copy itself.
    ID3D12GraphicsCommandList_CopyBufferRegion(upload_commands(), readback, 0, buffer->resource, offset, size);
    dx12_wait_renderer_idle();

    D3D12_RANGE read_range = { 0, size };
    D3D12_RANGE no_write = { 0, 0 };
    void* mapped = NULL;
    int read = SUCCEEDED(ID3D12Resource_Map(readback, 0, &read_range, &mapped)) && SUCCEEDED(ID3D12Device_GetDeviceRemovedReason(device));

    if (read)
    {
        SDL_memcpy(out_data, mapped, size);
        ID3D12Resource_Unmap(readback, 0, &no_write);
    }

    ID3D12Resource_Release(readback);

    return read;
}

void dx12_gpu_destroy_static_ray_scene(void)
{
    if (!static_structures[GPU_MAX_STATIC_RAY_GEOMETRIES])
    {
        return;
    }

    dx12_wait_renderer_idle();
    write_tlas_srv(GPU_STATIC_RAY_SCENE, NULL);

    for (int i = 0; i <= GPU_MAX_STATIC_RAY_GEOMETRIES; i++)
    {
        if (static_structures[i])
        {
            dx12_pool_release((IUnknown*)static_structures[i]);
            static_structures[i] = NULL;
        }
    }
}

int dx12_gpu_create_static_ray_scene(const GpuRayTriangles* geometries, int geometry_count, const GpuRayPlace* places, int place_count)
{
    dx12_gpu_destroy_static_ray_scene();

    ID3D12Resource* structures[GPU_MAX_STATIC_RAY_GEOMETRIES + 1] = { 0 };
    int built = 1;

    for (int i = 0; i < geometry_count && built; i++)
    {
        if (geometries[i].triangle_count <= 0)
        {
            continue;
        }

        ID3D12Resource* positions = create_device_buffer(geometries[i].positions, (UINT64)geometries[i].triangle_count * sizeof(float) * 9);

        if (!positions)
        {
            built = 0;
            break;
        }

        D3D12_RAYTRACING_GEOMETRY_DESC geometry = {
            .Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES,
            .Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
            .Triangles = {
                .IndexFormat = DXGI_FORMAT_UNKNOWN,
                .VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT,
                .VertexCount = (UINT)geometries[i].triangle_count * 3,
                .VertexBuffer = { ID3D12Resource_GetGPUVirtualAddress(positions), sizeof(float) * 3 }
            }
        };

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {
            .Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL,
            .Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE,
            .NumDescs = 1,
            .DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY,
            .pGeometryDescs = &geometry
        };

        structures[i] = build_structure(&inputs);
        dx12_wait_renderer_idle(); // one at a time : it may be long
        dx12_pool_release((IUnknown*)positions);
        built = structures[i] != NULL;
    }

    void* mapped = NULL;
    ID3D12Resource* instance_buffer = built ? create_upload_buffer(D3D12_HEAP_TYPE_UPLOAD, (UINT64)place_count * sizeof(D3D12_RAYTRACING_INSTANCE_DESC), &mapped) : NULL;

    if (instance_buffer)
    {
        for (int i = 0; i < place_count; i++)
        {
            ID3D12Resource* structure = structures[places[i].geometry];
            D3D12_RAYTRACING_INSTANCE_DESC instance = {
                .InstanceID = places[i].id & 0xFFFFFF,
                .InstanceMask = places[i].mask & 0xFF,
                .Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE,
                .AccelerationStructure = structure ? ID3D12Resource_GetGPUVirtualAddress(structure) : 0
            };

            SDL_memcpy(instance.Transform, places[i].transform, sizeof(instance.Transform));
            ((D3D12_RAYTRACING_INSTANCE_DESC*)mapped)[i] = instance;
        }

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {
            .Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL,
            .Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE,
            .NumDescs = (UINT)place_count,
            .DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY,
            .InstanceDescs = ID3D12Resource_GetGPUVirtualAddress(instance_buffer)
        };

        structures[GPU_MAX_STATIC_RAY_GEOMETRIES] = build_structure(&inputs);
        dx12_wait_renderer_idle();
        ID3D12Resource_Release(instance_buffer);
    }

    if (!structures[GPU_MAX_STATIC_RAY_GEOMETRIES])
    {
        for (int i = 0; i < geometry_count; i++)
        {
            if (structures[i])
            {
                dx12_pool_release((IUnknown*)structures[i]);
            }
        }

        return 0;
    }

    SDL_memcpy(static_structures, structures, sizeof(static_structures));
    write_tlas_srv(GPU_STATIC_RAY_SCENE, structures[GPU_MAX_STATIC_RAY_GEOMETRIES]);

    return 1;
}

static const RendererBackend dx12_backend = {
    .create_renderer = dx12_create_renderer,
    .destroy_renderer = dx12_destroy_renderer,
    .wait_renderer_idle = dx12_wait_renderer_idle,
    .get_stats = dx12_get_stats,
    .begin_frame = dx12_begin_frame,
    .end_frame = dx12_end_frame,
    .destroy_texture = dx12_destroy_texture,
    .white_texture = dx12_white_texture,
    .texture_get_size = dx12_texture_get_size,
    .create_texture_from_pixels = dx12_create_texture_from_pixels,
    .create_render_target = dx12_create_render_target,
    .destroy_render_target = dx12_destroy_render_target,
    .render_target_texture = dx12_render_target_texture,
    .begin_render_target_pass = dx12_begin_render_target_pass,
    .end_render_target_pass = dx12_end_render_target_pass,
    .draw_vertices = dx12_draw_vertices,
    .set_scissor = dx12_set_scissor,
    .create_mesh = dx12_create_mesh,
    .destroy_mesh = dx12_destroy_mesh,
    .gpu_supported = dx12_gpu_supported,
    .gpu_create_texture = dx12_gpu_create_texture,
    .gpu_texture_index = dx12_gpu_texture_index,
    .gpu_resize_texture = dx12_gpu_resize_texture,
    .gpu_write_texture = dx12_gpu_write_texture,
    .gpu_texture_level_count = dx12_gpu_texture_level_count,
    .gpu_swap_textures = dx12_gpu_swap_textures,
    .gpu_resize_mesh = dx12_gpu_resize_mesh,
    .gpu_write_mesh = dx12_gpu_write_mesh,
    .gpu_swap_meshes = dx12_gpu_swap_meshes,
    .gpu_read_texture = dx12_gpu_read_texture,
    .gpu_create_buffer = dx12_gpu_create_buffer,
    .gpu_create_dynamic_buffer = dx12_gpu_create_dynamic_buffer,
    .gpu_destroy_buffer = dx12_gpu_destroy_buffer,
    .gpu_buffer_index = dx12_gpu_buffer_index,
    .gpu_mesh_vertices_index = dx12_gpu_mesh_vertices_index,
    .gpu_mesh_indices_index = dx12_gpu_mesh_indices_index,
    .gpu_frame_alloc = dx12_gpu_frame_alloc,
    .gpu_create_pipeline = dx12_gpu_create_pipeline,
    .gpu_destroy_pipeline = dx12_gpu_destroy_pipeline,
    .gpu_begin_pass = dx12_gpu_begin_pass,
    .gpu_end_pass = dx12_gpu_end_pass,
    .gpu_bind_pipeline = dx12_gpu_bind_pipeline,
    .gpu_push_constants = dx12_gpu_push_constants,
    .gpu_set_viewport = dx12_gpu_set_viewport,
    .gpu_draw = dx12_gpu_draw,
    .gpu_draw_indexed_instanced = dx12_gpu_draw_indexed_instanced,
    .gpu_raytracing_supported = dx12_gpu_raytracing_supported,
    .gpu_format_supported = dx12_gpu_format_supported,
    .gpu_build_ray_scene = dx12_gpu_build_ray_scene,
    .gpu_driven_supported = dx12_gpu_driven_supported,
    .gpu_create_storage_buffer = dx12_gpu_create_storage_buffer,
    .gpu_storage_index = dx12_gpu_storage_index,
    .gpu_buffer_barrier = dx12_gpu_buffer_barrier,
    .gpu_create_compute_pipeline = dx12_gpu_create_compute_pipeline,
    .gpu_dispatch = dx12_gpu_dispatch,
    .gpu_draw_indexed_indirect = dx12_gpu_draw_indexed_indirect,
    .gpu_request_readback = dx12_gpu_request_readback,
    .gpu_readback = dx12_gpu_readback,
    .gpu_begin_compute = dx12_gpu_begin_compute,
    .gpu_end_compute = dx12_gpu_end_compute,
    .gpu_read_buffer = dx12_gpu_read_buffer,
    .gpu_create_static_ray_scene = dx12_gpu_create_static_ray_scene,
    .gpu_destroy_static_ray_scene = dx12_gpu_destroy_static_ray_scene
};

const RendererBackend* dx12_get_backend(void)
{
    return &dx12_backend;
}
