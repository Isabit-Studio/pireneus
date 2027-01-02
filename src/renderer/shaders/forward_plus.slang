// Forward+ (renderer/render3d) : after a depth prepass, each object is shaded where it's drawn, with the
// depth test rejecting every hidden pixel before its shader runs : one shading per pixel too, without
// the visibility buffer's reconstruction.
//
// Both passes run the same vertex shader, fpForwardVs : the same program on the same vertices lands on
// exactly the same depth, which the shading pass' depth test relies on (two different shaders computing
// the same position may round it differently, and leave holes along the silhouettes).

#include "render3d_common.slang"
#include "debug_view.slang"
#include "impostor_common.slang"

// Centroid : with MSAA, a pixel on a silhouette is shaded once for the samples its triangle covers, but
// at its center, which may lie outside the triangle ; plain interpolation would extrapolate the normal and
// UV there (bright specks along the edges). Centroid sampling keeps them inside.
struct ForwardVaryings
{
    float4 position : SV_Position;
    centroid float3 world : TEXCOORD0;
    centroid float3 normal : TEXCOORD1;
    centroid float4 tangent : TEXCOORD2;
    centroid float4 color : TEXCOORD3;
    centroid float2 uv : TEXCOORD4;
    centroid float2 lightmap_uv : TEXCOORD5;
    nointerpolation uint draw : TEXCOORD6;
    nointerpolation uint2 lightmap_rect : TEXCOORD7;
};

[shader("vertex")]
ForwardVaryings fpForwardVs(uint vertex_id : SV_VertexID, uint instance_id : SV_DrawInstance)
{
    Frame frame = load_frame();
    Instance instance = load_instance(draw_index(instance_id));
    VertexData vertex = load_vertex(instance, vertex_id);

    ForwardVaryings output;
    output.position = clip_position(frame, instance, vertex.position);
    output.world = to_world(instance, vertex.position);
    output.normal = normal_to_world(instance, vertex.normal);
    output.tangent = float4(normal_to_world(instance, vertex.tangent.xyz), vertex.tangent.w);
    output.color = vertex.color;
    output.uv = vertex.uv * instance.uv_transform.xy + instance.uv_transform.zw;
    output.lightmap_uv = instance.lightmap.z != 0u ? load_lightmap_uv(instance, vertex_id) : float2(0.0, 0.0);
    output.lightmap_rect = load_lightmap_rect(instance, vertex_id);
    output.draw = draw_index(instance_id);
    return output;
}

// The prepass : alpha-masked surfaces cut their holes.
bool masked_out(Instance instance, float2 uv)
{
    if ((instance.geometry.w & 1u) == 0u || instance.textures.x == NO_TEXTURE)
    {
        return false;
    }

    float alpha = g_textures[NonUniformResourceIndex(instance.textures.x)].Sample(g_sampler_anisotropic, uv).a * instance.base_color.a;
    return alpha < instance.surface.w;
}

[shader("fragment")]
void fpDepthMaskedPs(ForwardVaryings input)
{
    Instance instance = load_instance(input.draw);

    if (masked_out(instance, input.uv) || faded_out(instance, input.position.xy))
    {
        discard;
    }
}

struct ForwardSurface
{
    Surface surface;
    float3 V;            // toward the eye
    float view_length;
    float ao;
};

ForwardSurface forward_surface(Frame frame, Instance instance, ForwardVaryings input)
{
    SurfaceInput surface_input;
    surface_input.position = input.world;
    surface_input.geometric_normal = cross(ddy(input.world), ddx(input.world));
    surface_input.normal = input.normal;
    surface_input.tangent = input.tangent;
    surface_input.vertex_color = input.color;
    surface_input.uv = input.uv;
    surface_input.uv_ddx = ddx(input.uv);
    surface_input.uv_ddy = ddy(input.uv);
    surface_input.lightmap_uv = input.lightmap_uv;
    surface_input.lightmap_rect = input.lightmap_rect;
    surface_input.position_ddx = ddx(input.world);
    surface_input.position_ddy = ddy(input.world);

    float3 view_vector = frame.camera_position.xyz - input.world;

    ForwardSurface result;
    result.view_length = length(view_vector);
    result.V = view_vector / result.view_length;
    result.surface = evaluate_surface(instance, surface_input, result.V);
    result.ao = min(result.surface.occlusion, screen_occlusion(frame, int2(input.position.xy)));
    return result;
}

[shader("fragment")]
float4 fpForwardPs(ForwardVaryings input) : SV_Target
{
    Frame frame = load_frame();
    Instance instance = load_instance(input.draw);

    // Alpha-masked surfaces cut the same holes as in the prepass, or they'd draw over what's behind them.
    if (masked_out(instance, input.uv) || faded_out(instance, input.position.xy))
    {
        discard;
    }

    ForwardSurface f = forward_surface(frame, instance, input);
    return float4(shade_surface(frame, f.surface, f.ao, f.V, f.view_length, f.surface.position, input.position.xy), 1.0);
}

// The debug views, in place of the lit surface.
[shader("fragment")]
float4 fpDebugPs(ForwardVaryings input) : SV_Target
{
    Frame frame = load_frame();
    Instance instance = load_instance(input.draw);

    if (masked_out(instance, input.uv) || faded_out(instance, input.position.xy))
    {
        discard;
    }

    ForwardSurface f = forward_surface(frame, instance, input);

    // The areas a pixel covers, in the lightmap and in the world.
    float2 uv_x = ddx(input.lightmap_uv);
    float2 uv_y = ddy(input.lightmap_uv);
    float lightmap_scale = sqrt(abs(uv_x.x * uv_y.y - uv_x.y * uv_y.x) / max(length(cross(ddx(input.world), ddy(input.world))), 1e-12));

    return float4(debug_view_color(frame, input.draw, instance, f.surface, ddx(input.uv), ddy(input.uv), input.lightmap_uv, lightmap_scale, f.ao,
        f.V, f.view_length, f.surface.position, input.position.xy), 1.0);
}

// --- Impostors ------------------------------------------------------------------------------------------
//
// The box around one (r3ImpostorVs) is only where to look. The prepass writes the depth of what's found in it ; the
// shading pass finds it again, and lets it through a hair closer, since the compiler may round differently there.

static const float IMPOSTOR_DEPTH_SLACK = 2.4e-7;

[shader("fragment")]
float fpDepthImpostorPs(ImpostorVaryings input) : SV_DepthGreaterEqual
{
    Frame frame = load_frame();
    Instance instance = load_instance(input.draw);
    ImpostorHit hit;
    bool found = impostor_from_camera(frame, instance, input.position.xy, hit);

    if (!found || faded_out(instance, input.position.xy))
    {
        discard;
    }

    return max(impostor_camera_depth(frame, hit.world), input.position.z);
}

struct ImpostorOutput
{
    float4 color : SV_Target;
    float depth : SV_DepthGreaterEqual;
};

// The depth test comes after the shading, for a shader that writes its depth : in a forest, most of it would be for nothing.
// inputs.x : the prepass's depth, resolved ; NO_TEXTURE without MSAA, when it's the one being tested against.
bool impostor_hidden(float depth, float2 pixel)
{
    return inputs.x != NO_TEXTURE && depth > g_textures[inputs.x].Load(int3(int2(pixel), 0)).g;
}

ForwardSurface forward_impostor(Frame frame, Instance instance, ImpostorHit hit, float2 pixel)
{
    float3 view_vector = frame.camera_position.xyz - hit.world;

    ForwardSurface result;
    result.view_length = length(view_vector);
    result.V = view_vector / result.view_length;
    result.surface = impostor_surface(instance, hit, pixel);
    result.ao = min(result.surface.occlusion, screen_occlusion(frame, int2(pixel)));
    return result;
}

[shader("fragment")]
ImpostorOutput fpForwardImpostorPs(ImpostorVaryings input)
{
    Frame frame = load_frame();
    Instance instance = load_instance(input.draw);
    ImpostorHit hit;
    bool found = impostor_from_camera(frame, instance, input.position.xy, hit);

    float depth = max(impostor_camera_depth(frame, hit.world) - IMPOSTOR_DEPTH_SLACK, input.position.z);

    if (!found || faded_out(instance, input.position.xy) || impostor_hidden(depth, input.position.xy))
    {
        discard;
    }

    ForwardSurface f = forward_impostor(frame, instance, hit, input.position.xy);
    ImpostorOutput output;
    output.depth = depth;
    output.color = float4(shade_surface(frame, f.surface, f.ao, f.V, f.view_length, hit.world, input.position.xy), 1.0);
    return output;
}

[shader("fragment")]
ImpostorOutput fpDebugImpostorPs(ImpostorVaryings input)
{
    Frame frame = load_frame();
    Instance instance = load_instance(input.draw);
    ImpostorHit hit;
    bool found = impostor_from_camera(frame, instance, input.position.xy, hit);

    float depth = max(impostor_camera_depth(frame, hit.world) - IMPOSTOR_DEPTH_SLACK, input.position.z);

    if (!found || faded_out(instance, input.position.xy) || impostor_hidden(depth, input.position.xy))
    {
        discard;
    }

    ForwardSurface f = forward_impostor(frame, instance, hit, input.position.xy);
    ImpostorOutput output;
    output.depth = depth;
    output.color = float4(debug_view_color(frame, input.draw, instance, f.surface, float2(0.0, 0.0), float2(0.0, 0.0), float2(0.0, 0.0), 0.0,
        f.ao, f.V, f.view_length, hit.world, input.position.xy), 1.0);
    return output;
}
