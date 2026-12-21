// GPU-driven rendering (renderer/render3d/render3d_culling.c) : compute shaders that decide what gets
// drawn, and write the draws' arguments for gpu_draw_indexed_indirect().
//
// Occlusion culling is in two phases (after Haar & Aaltonen, "GPU-Driven Rendering Pipelines") :
// 1. what was visible in the last frame is drawn first : most of this frame's depth ;
// 2. a pyramid of that depth, each texel the farthest of those below it, then tells which of all the
//    objects are hidden behind it. The visible ones the first phase didn't draw are drawn now.
// Nothing visible is ever missing, however fast the camera or the objects move : the last frame only
// decides in which phase an object is drawn, not whether it is.

#include "render3d_common.slang"

[[vk::binding(8, 0)]] RWByteAddressBuffer g_rw_buffers[16] : register(u0, space5); // GPU_MAX_STORAGE_BUFFERS

// The push constants, as these shaders use them (r3_culling_dispatch()). The draws, the planes and the
// pyramid's layout are in g_buffers[ids.x], at these offsets.
#define draw_count ids.w
#define draws_offset inputs.x
#define planes_offset inputs.y
#define pyramid_offset inputs.z
#define cull_mode inputs.w

#define commands_buffer asuint(params.x)
#define visibility_buffer asuint(params.y)
#define pyramid_buffer asuint(params.z)
#define counters_buffer asuint(params.w)
#define commands_offset asuint(params2.x)

// Mirror R3_CULL_* in render3d_culling.c.
static const uint CULL_CAMERA = 1u; // the camera's view : skips hidden objects
static const uint CULL_EARLY = 2u;  // first phase : only what was visible in the last frame
static const uint CULL_LATE = 4u;   // second phase : tests the pyramid, draws what the first one didn't

// Mirrors CullCounters in render3d_culling.c.
static const uint COUNTER_DRAWN = 0u;
static const uint COUNTER_OCCLUDED = 4u;
static const uint COUNTER_TRIANGLES = 8u;
static const uint COUNTER_SHADOW_DRAWN = 12u;
static const uint COUNTERS_SIZE = 16u;

// Mirrors CullDraw in render3d_culling.c.
struct CullDraw
{
    float3 center;     // world space : bounding sphere, and box (center +- extent)
    float radius;      // < 0 : no bounds, never culled
    float3 extent;
    uint hidden;       // 1 : not from the camera ; 2 : not into the sun's cascades (its shadows are baked)
    uint first_index;
    uint index_count;
    uint draw;
    uint unused;
};

static const uint CULL_DRAW_SIZE = 48u;
static const uint COMMAND_SIZE = 20u; // GpuIndirectDraw

// Mirrors PyramidLayout in render3d_culling.c.
struct PyramidLayout
{
    uint4 size;       // xy : the depth target's ; z : levels ; w : its samples
    uint4 levels[16]; // x : offset in the pyramid's buffer ; yz : width, height
};

uint4 pyramid_level(uint level)
{
    return g_buffers[ids.x].Load4(pyramid_offset + 16u + level * 16u);
}

bool in_planes(CullDraw object)
{
    if (object.radius < 0.0)
    {
        return true;
    }

    for (uint i = 0u; i < 6u; i++)
    {
        float4 plane = asfloat(g_buffers[ids.x].Load4(planes_offset + i * 16u));

        if (dot(plane.xyz, object.center) + plane.w < -object.radius)
        {
            return false;
        }
    }

    return true;
}

// Whether the object's box is entirely behind the depth pyramid.
bool is_occluded(CullDraw object)
{
    if (object.radius < 0.0)
    {
        return false;
    }

    Frame frame = load_frame();

    // A hair larger than the box : an object's own surface, on one of its faces, must not round to in
    // front of it (it would hide itself, every other frame).
    float3 extent = object.extent * 1.001 + abs(object.center) * 2e-6 + 1e-4;

    float2 ndc_min = float2(1e30, 1e30);
    float2 ndc_max = float2(-1e30, -1e30);
    float nearest = 1.0;

    for (uint i = 0u; i < 8u; i++)
    {
        float3 corner = object.center + extent * float3((i & 1u) != 0u ? 1.0 : -1.0, (i & 2u) != 0u ? 1.0 : -1.0, (i & 4u) != 0u ? 1.0 : -1.0);
        float4 clip = mul_rows(frame.view_projection, float4(corner, 1.0));

        // In front of the near plane, or behind the eye : it has no rectangle on screen.
        if (clip.z <= 0.0 || clip.w <= 0.0)
        {
            return false;
        }

        float3 ndc = clip.xyz / clip.w;
        ndc_min = min(ndc_min, ndc.xy);
        ndc_max = max(ndc_max, ndc.xy);
        nearest = min(nearest, ndc.z);
    }

    uint4 size = g_buffers[ids.x].Load4(pyramid_offset);
    float2 resolution = float2(size.xy);
    float2 pixel_min = float2(ndc_min.x * 0.5 + 0.5, 0.5 - ndc_max.y * 0.5) * resolution;
    float2 pixel_max = float2(ndc_max.x * 0.5 + 0.5, 0.5 - ndc_min.y * 0.5) * resolution;
    uint2 first = uint2(clamp(pixel_min, float2(0.0, 0.0), resolution - 1.0));
    uint2 last = uint2(clamp(pixel_max, float2(0.0, 0.0), resolution - 1.0));

    // The finest level where the rectangle spans at most 4 x 4 texels (a texel of level 0 is 2 x 2 pixels).
    uint level = 0u;
    first >>= 1u;
    last >>= 1u;

    while (level + 1u < size.z && any(last - first > 3u))
    {
        first >>= 1u;
        last >>= 1u;
        level++;
    }

    uint4 info = pyramid_level(level);
    float farthest = 0.0;

    for (uint y = first.y; y <= last.y; y++)
    {
        for (uint x = first.x; x <= last.x; x++)
        {
            farthest = max(farthest, asfloat(g_rw_buffers[pyramid_buffer].Load(info.x + (y * info.y + x) * 4u)));
        }
    }

    return nearest - 1e-6 > farthest;
}

void count(uint counter, uint amount)
{
    g_rw_buffers[counters_buffer].InterlockedAdd(counter, amount);
}

// One view's objects : writes a draw for each, drawing nothing (no instance) for those culled. Not
// compacted on purpose : the draws keep their order, so surfaces at the same depth don't flicker from one
// frame to the next.
[shader("compute")]
[numthreads(64, 1, 1)]
void r3CullCs(uint3 id : SV_DispatchThreadID)
{
    uint slot = id.x;

    if (slot >= draw_count)
    {
        return;
    }

    CullDraw object = g_buffers[ids.x].Load<CullDraw>(draws_offset + slot * CULL_DRAW_SIZE);
    bool camera = (cull_mode & CULL_CAMERA) != 0u;
    bool drawn = (object.hidden & (camera ? 1u : 2u)) == 0u && in_planes(object);

    if ((cull_mode & CULL_EARLY) != 0u)
    {
        drawn = drawn && g_rw_buffers[visibility_buffer].Load(object.draw * 4u) != 0u;
    }
    else if ((cull_mode & CULL_LATE) != 0u)
    {
        bool in_view = drawn;
        bool drawn_early = in_view && g_rw_buffers[visibility_buffer].Load(object.draw * 4u) != 0u;
        bool visible = in_view && !is_occluded(object);

        g_rw_buffers[visibility_buffer].Store(object.draw * 4u, visible ? 1u : 0u);
        drawn = visible && !drawn_early;

        if (in_view && !visible && !drawn_early)
        {
            count(COUNTER_OCCLUDED, 1u);
        }
    }

    if (drawn)
    {
        count(camera ? COUNTER_DRAWN : COUNTER_SHADOW_DRAWN, 1u);

        if (camera)
        {
            count(COUNTER_TRIANGLES, object.index_count / 3u);
        }
    }

    uint command = commands_offset + slot * COMMAND_SIZE;
    g_rw_buffers[commands_buffer].Store4(command, uint4(object.index_count, drawn ? 1u : 0u, object.first_index, 0u));
    g_rw_buffers[commands_buffer].Store(command + 16u, object.draw);
}

[shader("compute")]
[numthreads(1, 1, 1)]
void r3CullResetCs()
{
    for (uint i = 0u; i < COUNTERS_SIZE; i += 4u)
    {
        g_rw_buffers[counters_buffer].Store(i, 0u);
    }
}

// --- The depth pyramid --------------------------------------------------------------------------------
//
// Level 0 is half the depth target's resolution, each next one half the previous, sizes rounded up : a
// texel covers exactly the 2 x 2 below it, and no pixel is left out. In a buffer rather than a texture's
// mips : it needs no more of the GPU layer than the culling itself does.

void store_pyramid(uint4 level, uint2 texel, float depth)
{
    g_rw_buffers[pyramid_buffer].Store(level.x + (texel.y * level.y + texel.x) * 4u, asuint(depth));
}

// inputs.x : the depth target.
[shader("compute")]
[numthreads(8, 8, 1)]
void r3PyramidDepthCs(uint3 id : SV_DispatchThreadID)
{
    uint4 level = pyramid_level(0u);

    if (any(id.xy >= level.yz))
    {
        return;
    }

    uint2 limit = g_buffers[ids.x].Load2(pyramid_offset) - 1u;
    float farthest = 0.0;

    for (uint i = 0u; i < 4u; i++)
    {
        int2 pixel = int2(min(id.xy * 2u + uint2(i & 1u, i >> 1u), limit));
        farthest = max(farthest, load_depth(inputs.x, pixel));
    }

    store_pyramid(level, id.xy, farthest);
}

// The same from a multisampled depth target : the farthest of every sample, where the screen-space passes
// take the closest one (r3ResolveDepthPs).
[shader("compute")]
[numthreads(8, 8, 1)]
void r3PyramidDepthMsCs(uint3 id : SV_DispatchThreadID)
{
    uint4 level = pyramid_level(0u);

    if (any(id.xy >= level.yz))
    {
        return;
    }

    uint4 size = g_buffers[ids.x].Load4(pyramid_offset);
    float farthest = 0.0;

    for (uint i = 0u; i < 4u; i++)
    {
        int2 pixel = int2(min(id.xy * 2u + uint2(i & 1u, i >> 1u), size.xy - 1u));

        for (uint s = 0u; s < size.w; s++)
        {
            farthest = max(farthest, texture_ms_load(inputs.x, pixel, int(s)).r);
        }
    }

    store_pyramid(level, id.xy, farthest);
}

// inputs.x : the level to write, from the one before.
[shader("compute")]
[numthreads(8, 8, 1)]
void r3PyramidReduceCs(uint3 id : SV_DispatchThreadID)
{
    uint4 level = pyramid_level(inputs.x);
    uint4 source = pyramid_level(inputs.x - 1u);

    if (any(id.xy >= level.yz))
    {
        return;
    }

    float farthest = 0.0;

    for (uint i = 0u; i < 4u; i++)
    {
        uint2 texel = min(id.xy * 2u + uint2(i & 1u, i >> 1u), source.yz - 1u);
        farthest = max(farthest, asfloat(g_rw_buffers[pyramid_buffer].Load(source.x + (texel.y * source.y + texel.x) * 4u)));
    }

    store_pyramid(level, id.xy, farthest);
}
