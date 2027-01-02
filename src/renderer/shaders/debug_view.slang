// The debug views (Render3DDebugView in render3d.h) : what a pixel shows instead of the lit image. Included by
// both pipelines, whose shading passes have a second entry point for it : the normal ones pay nothing.
//
// The colors are ready to display (linear, 0 to 1) : light goes through the exposure and the tone mapper
// here, so that data (a normal, a density) doesn't have to. The final pass then leaves them alone.
//
// inputs.w : the view. params.x : exposure ; y : tone mapper ; z : the lightmap density aimed at, texels per meter.

#ifndef DEBUG_VIEW_SLANG
#define DEBUG_VIEW_SLANG

#include "render3d_common.slang"
#include "tonemap.slang"

// Mirrors Render3DDebugView.
static const uint VIEW_ALBEDO = 1u;
static const uint VIEW_NORMALS = 2u;
static const uint VIEW_ROUGHNESS = 3u;
static const uint VIEW_METALLIC = 4u;
static const uint VIEW_EMISSIVE = 5u;
static const uint VIEW_OBJECTS = 6u;
static const uint VIEW_LIGHTING = 7u;
static const uint VIEW_INDIRECT = 8u;
static const uint VIEW_INDIRECT_SOURCE = 9u;
static const uint VIEW_REFLECTIONS = 10u;
static const uint VIEW_AMBIENT_OCCLUSION = 11u;
static const uint VIEW_SUN_SHADOWS = 12u;
static const uint VIEW_SHADOW_CASCADES = 13u;
static const uint VIEW_LIGHT_COUNT = 14u;
static const uint VIEW_LIGHTMAP = 15u;
static const uint VIEW_LIGHTMAP_DENSITY = 16u;
static const uint VIEW_LIGHTMAP_PAGES = 17u;
static const uint VIEW_STATIC_SHADOWS = 18u;
static const uint VIEW_PROBE_LIGHT = 19u;
static const uint VIEW_PROBE_DENSITY = 20u;
static const uint VIEW_PROBE_VALIDITY = 21u;
static const uint VIEW_PROBE_SKY = 22u;
static const uint VIEW_TEXEL_DENSITY = 23u;

static const float3 DEBUG_BACKGROUND = float3(0.012, 0.012, 0.016);

// 0 to 1 : blue, cyan, green, yellow, red.
float3 heat_color(float t)
{
    t = saturate(t) * 4.0;
    return saturate(float3(t - 2.0, t < 2.0 ? t : 4.0 - t, 2.0 - t));
}

// The density levels of the probe volume, the finest first (render_debug.cpp's legend has the same).
float3 level_color(int level)
{
    return level <= 0 ? float3(0.90, 0.10, 0.08) : level == 1 ? float3(0.95, 0.55, 0.05) : level == 2 ? float3(0.10, 0.60, 0.15) : float3(0.08, 0.25, 0.90);
}

// Something distinct for each number.
float3 id_color(uint id)
{
    uint h = id * 2654435761u;
    h ^= h >> 15;
    h *= 2246822519u;
    h ^= h >> 13;
    float3 c = float3(float(h & 255u), float((h >> 8) & 255u), float((h >> 16) & 255u)) / 255.0;
    return 0.08 + 0.8 * c * c;
}

// Where a view has nothing to say (no lightmap, outside the volume...) : stripes, not to be taken for a value.
float3 no_data(float2 pixel)
{
    return frac((pixel.x + pixel.y) / 16.0) < 0.5 ? float3(0.03, 0.03, 0.035) : float3(0.055, 0.055, 0.065);
}

float3 display_light(float3 light)
{
    return tone_map(light * params.x, int(params.y));
}

// `lightmap_scale` : how much of its page a meter of the surface covers (1 = all its width). `uv_ddx`, `uv_ddy` : the texture
// coordinates' screen derivatives.
float3 debug_view_color(Frame frame, uint draw, Instance instance, Surface s, float2 uv_ddx, float2 uv_ddy, float2 lightmap_uv,
    float lightmap_scale, float ao, float3 V, float view_length, float3 shadow_position, float2 pixel)
{
    uint view = inputs.w;
    float3 N = s.normal;
    float relief = 0.55 + 0.45 * saturate(dot(N, V)); // flat colors still show the shapes

    // --- Materials
    if (view == VIEW_ALBEDO)
    {
        return s.albedo;
    }

    if (view == VIEW_NORMALS)
    {
        float3 c = N * 0.5 + 0.5;
        return c * c; // about linear : the screen then shows N * 0.5 + 0.5, the usual colors
    }

    if (view == VIEW_ROUGHNESS)
    {
        return float3(s.roughness, s.roughness, s.roughness);
    }

    if (view == VIEW_METALLIC)
    {
        return float3(s.metallic, s.metallic, s.metallic);
    }

    if (view == VIEW_EMISSIVE)
    {
        return display_light(s.emissive);
    }

    if (view == VIEW_OBJECTS)
    {
        return id_color(draw + 1u) * relief;
    }

    if (view == VIEW_TEXEL_DENSITY)
    {
        uint width = 0u;
        uint height = 0u;

        if ((instance.geometry.w & (TERRAIN_FLAG | IMPOSTOR_FLAG)) == 0u && instance.textures.x != NO_TEXTURE)
        {
            g_textures[NonUniformResourceIndex(instance.textures.x)].GetDimensions(width, height);
        }

        if (width <= 4u && height <= 4u)
        {
            return no_data(pixel); // a plain color
        }

        // Green : a texel per pixel, along the axis that has the fewest (anisotropic filtering reads the other's) ; red at
        // four, which the mips leave out ; blue at a quarter : it's blurred.
        float2 size = float2(float(width), float(height));
        float2 along_x = uv_ddx * size;
        float2 along_y = uv_ddy * size;
        float longest = max(length(along_x), length(along_y));
        float area = abs(along_x.x * along_y.y - along_x.y * along_y.x);
        float texels = max(area / max(longest, 1e-6), longest / 16.0);
        return heat_color(0.5 + 0.25 * log2(max(texels, 1e-6))) * relief;
    }

    // --- Light
    if (view == VIEW_LIGHTING)
    {
        // The same surface in a grey, rough material ; no fog.
        Frame clear = frame;
        clear.volumetrics.x = 1.0;
        s.albedo = float3(0.5, 0.5, 0.5);
        s.metallic = 0.0;
        s.roughness = 1.0;
        s.emissive = float3(0.0, 0.0, 0.0);
        return display_light(shade_surface(clear, s, ao, V, view_length, shadow_position, pixel));
    }

    if (view == VIEW_REFLECTIONS)
    {
        return display_light(environment_reflection(frame, s.position, N, V, s.roughness));
    }

    if (view == VIEW_AMBIENT_OCCLUSION)
    {
        return float3(ao, ao, ao);
    }

    if (view == VIEW_LIGHT_COUNT)
    {
        uint count = cluster_lights(frame, s.position, pixel).y;
        return count == 0u ? float3(0.05, 0.05, 0.05) * relief : heat_color(float(count) / 16.0) * relief;
    }

    if (view == VIEW_INDIRECT || view == VIEW_INDIRECT_SOURCE || view == VIEW_SUN_SHADOWS || view == VIEW_SHADOW_CASCADES)
    {
        IndirectLight indirect = indirect_light(frame, s, N);

        if (view == VIEW_INDIRECT)
        {
            return display_light(indirect.irradiance);
        }

        if (view == VIEW_INDIRECT_SOURCE)
        {
            float3 source = indirect.source == INDIRECT_REALTIME ? float3(0.55, 0.10, 0.80) : indirect.source == INDIRECT_LIGHTMAP ? float3(0.10, 0.60, 0.15) :
                indirect.source == INDIRECT_PROBES ? float3(0.08, 0.25, 0.90) : float3(0.95, 0.45, 0.05);
            return source * relief;
        }

        float sun = dot(N, frame.sun_direction.xyz) > 0.0 ? sun_visibility(frame, s, indirect, shadow_position, view_length, pixel) : 0.0;

        if (view == VIEW_SUN_SHADOWS)
        {
            return float3(sun, sun, sun);
        }

        int cascade = shadow_cascade(frame, view_length);

        if (cascade < 0)
        {
            return no_data(pixel);
        }

        float3 c = cascade == 0 ? float3(0.90, 0.10, 0.08) : cascade == 1 ? float3(0.95, 0.55, 0.05) : cascade == 2 ? float3(0.10, 0.60, 0.15) : float3(0.08, 0.25, 0.90);
        return c * (0.25 + 0.75 * sun);
    }

    // --- Baked : the lightmaps
    if (view == VIEW_LIGHTMAP)
    {
        return s.baked.x >= 0.0 ? display_light(s.baked) : no_data(pixel);
    }

    if (view == VIEW_LIGHTMAP_PAGES)
    {
        return s.baked.x >= 0.0 ? id_color(instance.lightmap.y + 1u) * relief : no_data(pixel);
    }

    if (view == VIEW_LIGHTMAP_DENSITY)
    {
        if (s.baked.x < 0.0)
        {
            return no_data(pixel);
        }

        uint width = 0u;
        uint height = 0u;
        g_textures[NonUniformResourceIndex(instance.lightmap.y)].GetDimensions(width, height);

        // Green at the density aimed at, red at four times that, blue at a quarter.
        float density = lightmap_scale * float(width);
        float3 c = heat_color(0.5 + 0.25 * log2(max(density, 1e-6) / max(params.z, 1e-3)));

        // The texels themselves : a checkerboard, faded out where they get smaller than a few pixels.
        int2 texel = int2(floor(lightmap_uv * float2(float(width), float(height))));
        float pixels_per_texel = frame.resolution.y / (max(density, 1e-6) * view_length);
        float checker = ((texel.x + texel.y) & 1) != 0 ? 0.45 : 1.0;
        return c * lerp(0.725, checker, saturate((pixels_per_texel - 2.0) / 4.0));
    }

    if (view == VIEW_STATIC_SHADOWS)
    {
        float sun = s.baked_sun;

        if (sun < 0.0)
        {
            ProbeSample from_probes = sample_probes(frame, s.position, s.geometric_normal);

            if (frame.probe_layout.w == 0u || from_probes.weight <= 0.0)
            {
                return no_data(pixel);
            }

            sun = from_probes.sun;
        }

        return float3(sun, sun, sun);
    }

    // --- Baked : the probe volume, on every surface, lightmapped or not
    if (view == VIEW_PROBE_DENSITY || view == VIEW_PROBE_VALIDITY)
    {
        ProbeBrick brick;

        if (!find_probe_brick(frame, probe_lookup_position(frame, s.position, N), brick))
        {
            return no_data(pixel);
        }

        if (view == VIEW_PROBE_DENSITY)
        {
            return level_color(int(frame.probe_layout.x) - 1 - brick.depth) * relief;
        }

        float validity = probe_validity(frame, brick);
        return lerp(float3(0.9, 0.03, 0.02), float3(0.05, 0.6, 0.1), validity) * relief;
    }

    bool found;
    float probe_sun;
    float3 irradiance = probe_irradiance(frame, s.position, N, found, probe_sun);

    if (!found)
    {
        return no_data(pixel);
    }

    if (view == VIEW_PROBE_LIGHT)
    {
        return display_light(irradiance);
    }

    float sky = saturate(sample_probes(frame, s.position, N).sky);
    return float3(sky, sky, sky);
}

#endif // DEBUG_VIEW_SLANG
