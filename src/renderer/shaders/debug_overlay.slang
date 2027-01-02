// What the debug tools draw over the image (render3d_debug.c) : the probes, as spheres lit by what they hold,
// and boxes (the probe volume's bricks, the reflection probes' boxes).
//
// Everything is made of vertex numbers alone, in one draw : a sphere is a quad facing the eye whose pixels
// intersect the real sphere. Drawn after tone mapping, tested here against the scene's depth, which is at
// hand as a texture whatever the pipeline and the MSAA.
//
// inputs : x what is drawn (OVERLAY_*) ; y the points' buffer ; z the scene's depth ; w what baked probes show.
// params : x radius, relative to the probes' spacing ; y how far they are drawn, meters ; z exposure ; w tone mapper.
// params2.x : where the bricks start in the points' buffer, bytes.

#include "debug_view.slang"

static const uint OVERLAY_BAKED = 0u;
static const uint OVERLAY_REALTIME = 1u;
static const uint OVERLAY_REFLECTION = 2u;

// Mirrors Render3DProbeShading.
static const uint SHOW_LIGHT = 1u;
static const uint SHOW_DENSITY = 2u;
static const uint SHOW_VALIDITY = 3u;
static const uint SHOW_SKY = 4u;
static const uint SHOW_SUN = 5u;

static const uint POINT_SIZE = 16u; // a position, then a probe's number and density level, or a brick's level
static const float REFLECTION_PROBE_RADIUS = 0.25;

// The final image isn't jittered, the frame's matrices are.
float4 overlay_position(Frame frame, float3 world)
{
    float4 clip = mul_rows(frame.view_projection, float4(world, 1.0));
    clip.xy -= frame.jitter.xy * clip.w;
    return clip;
}

bool is_orthographic(Frame frame)
{
    return all(frame.view_projection[3].xyz == 0.0);
}

// A baked probe volume's finest spacing.
float finest_spacing(Frame frame)
{
    return frame.probe_origin.w / pow(3.0, float(frame.probe_layout.x));
}

float4 overlay_output(float3 color)
{
    color = linear_to_srgb(saturate(color));
    return float4(color, dot(color, float3(0.299, 0.587, 0.114))); // the luma FXAA reads
}

bool hidden_by_scene(int2 pixel, float depth)
{
    return depth > g_textures[inputs.z].Load(int3(pixel, 0)).r;
}

struct ProbeVaryings
{
    float4 position : SV_Position;
    float3 world : TEXCOORD0;
    nointerpolation float4 sphere : TEXCOORD1; // xyz : center ; w : radius
    nointerpolation uint2 probe : TEXCOORD2;   // x : its number ; y : its density level
};

[shader("vertex")]
ProbeVaryings dbgProbeVs(uint vertex_id : SV_VertexID)
{
    Frame frame = load_frame();
    uint index = vertex_id / 6u;
    uint corner = vertex_id % 6u;

    ProbeVaryings output;
    output.probe = uint2(index, 0u);
    float3 center;
    float radius;

    if (inputs.x == OVERLAY_BAKED)
    {
        uint4 data = g_buffers[inputs.y].Load4(index * POINT_SIZE);
        center = asfloat(data.xyz);
        output.probe = uint2(data.w & 0x3FFFFFFFu, data.w >> 30);
        radius = finest_spacing(frame) * params.x * float(1u + output.probe.y);
    }
    else if (inputs.x == OVERLAY_REALTIME)
    {
        uint3 grid = frame.gi_grid.xyz;
        center = frame.gi_origin.xyz + float3(float(index % grid.x), float(index / grid.x % grid.y), float(index / (grid.x * grid.y))) * frame.gi_origin.w;
        radius = frame.gi_origin.w * params.x;
    }
    else
    {
        center = g_buffers[ids.x].Load<ReflectionProbe>(frame.reflection_probes.y + index * REFLECTION_PROBE_SIZE).position.xyz;
        radius = REFLECTION_PROBE_RADIUS;
    }

    output.sphere = float4(center, radius);

    bool orthographic = is_orthographic(frame);
    float3 to_eye = frame.camera_position.xyz - center;
    float distance = length(to_eye);

    // Too far, or around the eye : no triangle.
    if (!orthographic && (distance > params.y || distance < radius * 1.1))
    {
        output.position = float4(0.0, 0.0, 0.0, 1.0);
        output.world = center;
        return output;
    }

    // The quad through its center holds its outline : a little more than its radius, in perspective.
    float3 forward = orthographic ? frame.view[2].xyz : to_eye / distance;
    float3 right = normalize(cross(abs(forward.y) < 0.99 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0), forward));
    float3 up = cross(forward, right);
    float size = orthographic ? radius : radius * distance / sqrt(distance * distance - radius * radius);
    float2 xy = float2(corner == 0u || corner == 3u || corner == 5u ? -1.0 : 1.0, corner == 0u || corner == 1u || corner == 3u ? -1.0 : 1.0);

    output.world = center + (right * xy.x + up * xy.y) * size;
    output.position = overlay_position(frame, output.world);

    // At the depth of the sphere's front : of two probes at the same place (where densities meet), the larger wins.
    float4 front = overlay_position(frame, center + forward * radius);
    output.position.z = max(front.z / front.w, 0.0) * output.position.w;
    return output;
}

float3 probe_color(Frame frame, ProbeVaryings input, float3 n, float3 direction)
{
    float4 basis = float4(0.282095, 0.488603 * n.y, 0.488603 * n.z, 0.488603 * n.x);
    float relief = 0.45 + 0.55 * saturate(dot(n, -direction));
    float3 light;

    if (inputs.x == OVERLAY_REFLECTION)
    {
        // A mirror ball : what the probe captured.
        ReflectionProbe probe = g_buffers[ids.x].Load<ReflectionProbe>(frame.reflection_probes.y + input.probe.x * REFLECTION_PROBE_SIZE);
        light = sample_panorama(asuint(probe.box_min.w), probe.box_max.w, reflect(direction, n), 0.0);
    }
    else if (inputs.x == OVERLAY_REALTIME)
    {
        if (load_gi(frame.gi_textures.w, input.probe.x).x <= 0.0)
        {
            return float3(0.8, 0.02, 0.02) * relief;
        }

        light = float3(dot(load_gi(frame.gi_textures.x, input.probe.x), basis), dot(load_gi(frame.gi_textures.y, input.probe.x), basis),
            dot(load_gi(frame.gi_textures.z, input.probe.x), basis));
    }
    else
    {
        uint buffer = frame.probe_grid.w;
        uint offset = frame.probe_layout.z + input.probe.x * PROBE_SIZE;
        uint4 rg = g_buffers[buffer].Load4(offset);
        uint4 b_sky = g_buffers[buffer].Load4(offset + 16u);
        uint validity_sun = g_buffers[buffer].Load(offset + 32u);
        float sky = max(dot(unpack_halves(b_sky.zw), basis), 0.0);

        if (inputs.w == SHOW_DENSITY)
        {
            return level_color(int(input.probe.y)) * relief;
        }

        if (inputs.w == SHOW_VALIDITY)
        {
            return lerp(float3(0.9, 0.03, 0.02), float3(0.05, 0.6, 0.1), saturate(unpackHalf2x16ToFloat(validity_sun).x)) * relief;
        }

        // The light of a probe buried in geometry isn't its own, but its neighbors' (or none).
        if (unpackHalf2x16ToFloat(validity_sun).x <= PROBE_BURIED_VALIDITY)
        {
            return float3(0.8, 0.02, 0.02) * relief;
        }

        if (inputs.w == SHOW_SKY)
        {
            return saturate(float3(sky, sky, sky));
        }

        if (inputs.w == SHOW_SUN)
        {
            float sun = unpackHalf2x16ToFloat(validity_sun).y;
            return float3(sun, sun, sun) * relief;
        }

        light = float3(dot(unpack_halves(rg.xy), basis), dot(unpack_halves(rg.zw), basis), dot(unpack_halves(b_sky.xy), basis));

        if (frame.probe_params.z > 0.0)
        {
            light += sh_evaluate(frame.probe_sky, n) * sky;
        }
    }

    return tone_map(max(light, float3(0.0, 0.0, 0.0)) * params.z, int(params.w));
}

[shader("fragment")]
float4 dbgProbePs(ProbeVaryings input) : SV_Target
{
    Frame frame = load_frame();
    float3 center = input.sphere.xyz;
    float radius = input.sphere.w;

    // The ray through this pixel, from the quad's plane : near the sphere, where floats are precise.
    float3 direction = is_orthographic(frame) ? -frame.view[2].xyz : normalize(input.world - frame.camera_position.xyz);
    float3 local = input.world - center;
    float b = dot(local, direction);
    float h = b * b - dot(local, local) + radius * radius;

    if (h < 0.0)
    {
        discard;
    }

    float3 hit = local - direction * (b + sqrt(max(h, 0.0)));
    float4 clip = overlay_position(frame, center + hit);

    if (hidden_by_scene(int2(input.position.xy), clip.z / clip.w))
    {
        discard;
    }

    return overlay_output(probe_color(frame, input, normalize(hit), direction));
}

// --- Boxes ----------------------------------------------------------------------------------------------

struct BoxVaryings
{
    float4 position : SV_Position;
    nointerpolation float3 color : TEXCOORD0;
};

// 12 edges per box, each a quad about a pixel and a half wide on screen.
[shader("vertex")]
BoxVaryings dbgBoxVs(uint vertex_id : SV_VertexID)
{
    Frame frame = load_frame();
    uint box = vertex_id / 72u;
    uint edge = vertex_id % 72u / 6u;
    uint corner = vertex_id % 6u;

    BoxVaryings output;
    output.position = float4(0.0, 0.0, 0.0, 1.0);
    float3 low;
    float3 high;

    if (inputs.x == OVERLAY_BAKED)
    {
        uint4 data = g_buffers[inputs.y].Load4(uint(params2.x) + box * POINT_SIZE);
        float size = finest_spacing(frame) * pow(3.0, float(data.w) + 1.0);
        low = asfloat(data.xyz);
        high = low + size;
        output.color = level_color(int(data.w));
    }
    else
    {
        ReflectionProbe probe = g_buffers[ids.x].Load<ReflectionProbe>(frame.reflection_probes.y + box * REFLECTION_PROBE_SIZE);
        low = probe.box_min.xyz;
        high = probe.box_max.xyz;
        output.color = float3(0.1, 0.6, 0.8);
    }

    float3 eye = frame.camera_position.xyz;

    if (!is_orthographic(frame) && length(max(max(low - eye, eye - high), float3(0.0, 0.0, 0.0))) > params.y)
    {
        return output;
    }

    // An edge along each axis, at the four corners of the other two.
    uint axis = edge / 4u;
    float s = (edge & 1u) != 0u ? 1.0 : 0.0;
    float t = (edge & 2u) != 0u ? 1.0 : 0.0;
    float3 from = axis == 0u ? float3(0.0, s, t) : axis == 1u ? float3(s, 0.0, t) : float3(s, t, 0.0);
    float3 along = axis == 0u ? float3(1.0, 0.0, 0.0) : axis == 1u ? float3(0.0, 1.0, 0.0) : float3(0.0, 0.0, 1.0);
    float4 a = overlay_position(frame, lerp(low, high, from));
    float4 b = overlay_position(frame, lerp(low, high, from + along));

    // Cut at the near plane (z = 0) : behind it, dividing by w means nothing.
    if (a.z < 0.0 && b.z < 0.0)
    {
        return output;
    }

    float4 near_a = a;

    if (a.z < 0.0)
    {
        a = lerp(a, b, a.z / (a.z - b.z));
    }
    else if (b.z < 0.0)
    {
        b = lerp(b, near_a, b.z / (b.z - near_a.z));
    }

    float2 to_pixels = frame.resolution.xy * 0.5;
    float2 direction = (b.xy / b.w - a.xy / a.w) * to_pixels;
    float len = length(direction);
    float2 side = len > 1e-4 ? float2(-direction.y, direction.x) / len : float2(1.0, 0.0);
    bool at_end = corner == 1u || corner == 2u || corner == 4u;
    float4 p = at_end ? b : a;
    p.xy += side * (corner == 0u || corner == 1u || corner == 3u ? -0.75 : 0.75) / to_pixels * p.w;

    output.position = p;
    return output;
}

[shader("fragment")]
float4 dbgBoxPs(BoxVaryings input) : SV_Target
{
    if (hidden_by_scene(int2(input.position.xy), input.position.z))
    {
        discard;
    }

    return overlay_output(input.color);
}
