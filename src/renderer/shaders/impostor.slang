// The passes that only impostors have (impostor_common.slang) : in the shadow maps, and how the editor bakes them
// (editor/authoring/impostor/impostor_capture.c). Seen from the camera, they're in each pipeline's own shaders.

#include "impostor_common.slang"

// --- The box, and the shadow maps --------------------------------------------------------------------------

// The ray of a pixel goes through the object from one side of the box to the other : only its far sides are drawn, which
// are there even when the near ones aren't in front of the camera. Their own depth is of no use.
ImpostorVaryings impostor_box(Instance instance, uint vertex_id, uint draw)
{
    ImpostorVaryings output;
    output.world = to_world(instance, load_vertex(instance, vertex_id).position);
    output.draw = draw;
    output.position = float4(0.0, 0.0, 0.0, 1.0);
    return output;
}

// Never cut by the near and far planes : what's found in the box may be between them.
float4 impostor_box_position(float4 clip)
{
    return float4(clip.xy, clip.w * 0.5, clip.w);
}

// Seen from the camera, the box is as deep as the closest that the object may be : what's behind something that's closer
// than that isn't even looked for. In a forest, that's most of it.
float impostor_nearest_depth(Frame frame, Instance instance)
{
    float3 center = to_world(instance, instance.uv_transform.xyz);
    float3 x = float3(instance.model[0].x, instance.model[1].x, instance.model[2].x);
    float3 y = float3(instance.model[0].y, instance.model[1].y, instance.model[2].y);
    float3 z = float3(instance.model[0].z, instance.model[1].z, instance.model[2].z);
    float radius = instance.uv_transform.w * sqrt(max(dot(x, x), max(dot(y, y), dot(z, z)))) * 1.2; // the views' depth isn't exact
    float4 p = float4(center + normalize(frame.view[2].xyz) * radius, 1.0); // toward the eye
    float depth = dot(frame.view_projection[2], p);
    float w = dot(frame.view_projection[3], p);
    return w > 0.0 && depth > 0.0 ? min(depth / w, 0.9999) : 0.0;
}

[shader("vertex")]
ImpostorVaryings r3ImpostorVs(uint vertex_id : SV_VertexID, uint instance_id : SV_DrawInstance)
{
    Frame frame = load_frame();
    Instance instance = load_instance(draw_index(instance_id));
    ImpostorVaryings output = impostor_box(instance, vertex_id, draw_index(instance_id));
    float4 clip = mul_rows(frame.view_projection, float4(output.world, 1.0));
    output.position = float4(clip.xy, clip.w * impostor_nearest_depth(frame, instance), clip.w);
    return output;
}

[shader("vertex")]
ImpostorVaryings r3ImpostorShadowVs(uint vertex_id : SV_VertexID, uint instance_id : SV_DrawInstance)
{
    ImpostorVaryings output = impostor_box(load_instance(draw_index(instance_id)), vertex_id, draw_index(instance_id));
    float4 p = float4(output.world, 1.0);
    uint c = inputs.x * 4u;
    output.position = impostor_box_position(float4(dot(frame_shadow_row(c), p), dot(frame_shadow_row(c + 1u), p), 0.0, dot(frame_shadow_row(c + 3u), p)));
    return output;
}

[shader("fragment")]
float r3ImpostorShadowPs(ImpostorVaryings input) : SV_Depth
{
    Frame frame = load_frame();
    Instance instance = load_instance(input.draw);
    float3 direction = -frame.sun_direction.xyz;
    float3 across = ddx(input.world);
    float footprint = length(across - direction * dot(across, direction));
    ImpostorHit hit;

    if (!impostor_trace(instance, input.world, direction, footprint, hit))
    {
        discard;
    }

    uint c = inputs.x * 4u;
    return saturate(dot(frame_shadow_row(c + 2u), float4(hit.world, 1.0)));
}

[shader("vertex")]
ImpostorVaryings r3ImpostorLocalShadowVs(uint vertex_id : SV_VertexID, uint instance_id : SV_DrawInstance)
{
    Frame frame = load_frame();
    ShadowTile tile = load_shadow_tile(frame, inputs.x);
    ImpostorVaryings output = impostor_box(load_instance(draw_index(instance_id)), vertex_id, draw_index(instance_id));
    output.position = impostor_box_position(mul_rows(tile.view_projection, float4(output.world, 1.0)));
    return output;
}

[shader("fragment")]
float r3ImpostorLocalShadowPs(ImpostorVaryings input) : SV_Depth
{
    Frame frame = load_frame();
    Instance instance = load_instance(input.draw);
    ShadowTile tile = load_shadow_tile(frame, inputs.x);
    float3 light = tile.params.yzw;
    float distance = length(to_world(instance, instance.uv_transform.xyz) - light);
    ImpostorHit hit;

    if (!impostor_trace(instance, light, normalize(input.world - light), tile.params.x * distance, hit))
    {
        discard;
    }

    float4 clip = mul_rows(tile.view_projection, float4(hit.world, 1.0));
    return saturate(clip.z / clip.w);
}

// --- Baking them --------------------------------------------------------------------------------------------
//
// Each view of the grid is drawn larger than it will be, then reduced into its place in the textures.
//
// params : the sphere the views are around ; params2.xyz : where this one looks from, toward the center.

struct CaptureVaryings
{
    float4 position : SV_Position;
    float3 world : TEXCOORD0;
    float3 normal : TEXCOORD1;
    float4 tangent : TEXCOORD2;
    float4 color : TEXCOORD3;
    float2 uv : TEXCOORD4;
    float2 lightmap_uv : TEXCOORD5;
    nointerpolation uint draw : TEXCOORD6;
};

[shader("vertex")]
CaptureVaryings ipCaptureVs(uint vertex_id : SV_VertexID, uint instance_id : SV_DrawInstance)
{
    Instance instance = load_instance(draw_index(instance_id));
    VertexData vertex = load_vertex(instance, vertex_id);

    CaptureVaryings output;
    output.world = to_world(instance, vertex.position);
    output.normal = normal_to_world(instance, vertex.normal);
    output.tangent = float4(normal_to_world(instance, vertex.tangent.xyz), vertex.tangent.w);
    output.color = vertex.color;
    output.uv = vertex.uv * instance.uv_transform.xy + instance.uv_transform.zw;
    output.lightmap_uv = instance.lightmap.z != 0u ? load_lightmap_uv(instance, vertex_id) : float2(0.0, 0.0);
    output.draw = draw_index(instance_id);

    float3 right;
    float3 up;
    impostor_axes(params2.xyz, right, up);
    float3 p = (output.world - params.xyz) / params.w;
    output.position = float4(dot(p, right), dot(p, up), 0.5 - 0.5 * dot(p, params2.xyz), 1.0);
    return output;
}

// Linear values : the texture's conversion to sRGB, if it's one, comes after the filtering.
struct CaptureOutput
{
    float4 color : SV_Target0;    // w : occlusion
    float4 geometry : SV_Target1; // xy : the normal, to the right and to the top ; z : depth, 1 the closest, -1 ; w : roughness
    float4 emissive : SV_Target2; // w : metallic
    float4 light : SV_Target3;
};

[shader("fragment")]
CaptureOutput ipCapturePs(CaptureVaryings input)
{
    Instance instance = load_instance(input.draw);
    float3 toward = params2.xyz;

    if ((instance.geometry.w & 1u) != 0u && instance.textures.x != NO_TEXTURE)
    {
        float alpha = g_textures[NonUniformResourceIndex(instance.textures.x)].Sample(g_sampler_anisotropic, input.uv).a * instance.base_color.a;

        if (alpha < instance.surface.w)
        {
            discard;
        }
    }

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
    surface_input.position_ddx = ddx(input.world);
    surface_input.position_ddy = ddy(input.world);
    Surface s = evaluate_surface(instance, surface_input, toward);

    float3 right;
    float3 up;
    impostor_axes(toward, right, up);

    // What its normal map turns away from the view : as far as a view can tell.
    float3 normal = s.normal - toward * min(dot(s.normal, toward), 0.0);
    normal /= max(length(normal), 1e-4);

    CaptureOutput output;
    output.color = float4(s.albedo, s.occlusion);
    output.geometry = float4(dot(normal, right), dot(normal, up), dot((input.world - params.xyz) / params.w, toward), s.roughness);
    output.emissive = float4(s.emissive, s.metallic);
    output.light = float4(max(s.baked, float3(0.0, 0.0, 0.0)), s.baked_sun < 0.0 ? 1.0 : s.baked_sun);
    return output;
}

static const float CAPTURE_EMPTY = -2.0; // the depth where there's nothing

// A view reduced into the textures. inputs : what was drawn. params.x : how many of its texels make one, across ;
// y : where the view starts in the textures, across ; z : down.
struct StoreOutput
{
    float4 color : SV_Target0;    // w : coverage
    float4 geometry : SV_Target1; // the normal and the depth
    float4 surface : SV_Target2;  // occlusion, roughness, metallic
    float4 light : SV_Target3;
};

[shader("fragment")]
StoreOutput ipStorePs(ScreenVaryings input)
{
    int factor = int(params.x);
    int2 first = (int2(input.position.xy) - int2(params.yz)) * factor;
    float count = 0.0;
    float closest = CAPTURE_EMPTY;
    StoreOutput output = (StoreOutput)0;

    for (int phase = 0; phase < 2; phase++)
    {
        for (int i = 0; i < factor * factor; i++)
        {
            int3 texel = int3(first + int2(i % factor, i / factor), 0);
            float4 geometry = g_textures[inputs.y].Load(texel);

            if (geometry.z < -1.5)
            {
                continue;
            }

            // The depth of the closest : one between two surfaces would be that of neither.
            if (phase == 0)
            {
                closest = max(closest, geometry.z);
                continue;
            }

            float4 color = g_textures[inputs.x].Load(texel);
            output.color += float4(color.rgb, 1.0);
            output.geometry.xyz += geometry.xyz;
            output.surface += float4(color.a, geometry.w, g_textures[inputs.z].Load(texel).a, 0.0);
            output.light += g_textures[inputs.w].Load(texel);
            count += 1.0;
        }
    }

    if (count == 0.0)
    {
        output.geometry.z = CAPTURE_EMPTY;
        return output;
    }

    output.color = float4(output.color.rgb / count, count / float(factor * factor));
    output.geometry = float4(output.geometry.xy / count, lerp(output.geometry.z / count, closest, 0.5), 0.0);
    output.surface /= count;
    output.light /= count;
    return output;
}

// The same for what it emits, if anything does.
[shader("fragment")]
float4 ipStoreEmissivePs(ScreenVaryings input) : SV_Target
{
    int factor = int(params.x);
    int2 first = (int2(input.position.xy) - int2(params.yz)) * factor;
    float4 sum = float4(0.0, 0.0, 0.0, 0.0);

    for (int i = 0; i < factor * factor; i++)
    {
        int3 texel = int3(first + int2(i % factor, i / factor), 0);

        if (g_textures[inputs.y].Load(texel).z >= -1.5)
        {
            sum += float4(g_textures[inputs.z].Load(texel).rgb, 1.0);
        }
    }

    return sum / max(sum.w, 1.0);
}
