// Animated meshes' vertices (renderer/render3d/render3d_skinning.c, which does the same on the CPU) : one
// dispatch per object deforms its mesh, linear blend skinning, into its part of a storage buffer that every pass
// then reads in place of the mesh's own vertices. Done once a frame, whatever the number of passes : depth,
// shadows, shading.

#include "render3d_common.slang"

[[vk::binding(8, 0)]] RWByteAddressBuffer g_rw_buffers[16] : register(u0, space5); // GPU_MAX_STORAGE_BUFFERS

// The push constants, as this shader uses them (r3_skinning_dispatch()).
#define vertices_buffer inputs.x
#define skins_buffer inputs.y
#define joints_offset inputs.z // in the frame's buffer, g_buffers[ids.x]
#define first_vertex inputs.w
#define vertex_count asuint(params.x)
#define output_buffer asuint(params.y)
#define output_offset asuint(params.z)

static const uint JOINT_SIZE = 48u;  // 3 rows of 4 floats
static const uint VERTEX_SIZE = 64u; // MeshVertex
static const uint SKIN_SIZE = 16u;   // VertexSkin

float3 safe_normalize(float3 v)
{
    return v / max(length(v), 1e-20);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void r3SkinCs(uint3 id : SV_DispatchThreadID)
{
    uint index = first_vertex + id.x;

    if (index >= vertex_count)
    {
        return;
    }

    uint4 skin = g_buffers[skins_buffer].Load4(index * SKIN_SIZE);
    uint4 joints = uint4(skin.x & 0xFFFFu, skin.x >> 16u, skin.y & 0xFFFFu, skin.y >> 16u);
    uint4 weights = uint4(skin.z & 0xFFFFu, skin.z >> 16u, skin.w & 0xFFFFu, skin.w >> 16u);

    float4 rows[3];
    rows[0] = float4(0.0, 0.0, 0.0, 0.0);
    rows[1] = float4(0.0, 0.0, 0.0, 0.0);
    rows[2] = float4(0.0, 0.0, 0.0, 0.0);

    for (uint k = 0u; k < 4u; k++)
    {
        if (weights[k] == 0u)
        {
            continue;
        }

        float weight = float(weights[k]) * (1.0 / 65535.0);
        uint joint = joints_offset + joints[k] * JOINT_SIZE;
        rows[0] += weight * asfloat(g_buffers[ids.x].Load4(joint));
        rows[1] += weight * asfloat(g_buffers[ids.x].Load4(joint + 16u));
        rows[2] += weight * asfloat(g_buffers[ids.x].Load4(joint + 32u));
    }

    uint source = index * VERTEX_SIZE;
    float4 a = asfloat(g_buffers[vertices_buffer].Load4(source));
    uint4 b = g_buffers[vertices_buffer].Load4(source + 16u);
    uint4 c = g_buffers[vertices_buffer].Load4(source + 32u);
    float4 d = asfloat(g_buffers[vertices_buffer].Load4(source + 48u));

    float4 p = float4(a.xyz, 1.0);
    float3 position = float3(dot(rows[0], p), dot(rows[1], p), dot(rows[2], p));

    // Normals by the inverse transpose (cofactors), for bones that stretch ; a mirrored one flips them back.
    float3 n = float3(a.w, asfloat(b.x), asfloat(b.y));
    float3 cofactor0 = cross(rows[1].xyz, rows[2].xyz);
    float3 cofactor1 = cross(rows[2].xyz, rows[0].xyz);
    float3 cofactor2 = cross(rows[0].xyz, rows[1].xyz);
    float mirror = dot(rows[0].xyz, cofactor0) < 0.0 ? -1.0 : 1.0;
    float3 normal = safe_normalize(float3(dot(cofactor0, n), dot(cofactor1, n), dot(cofactor2, n))) * mirror;
    float3 tangent = safe_normalize(float3(dot(rows[0].xyz, d.xyz), dot(rows[1].xyz, d.xyz), dot(rows[2].xyz, d.xyz)));

    uint destination = output_offset + source;
    g_rw_buffers[output_buffer].Store4(destination, asuint(float4(position, normal.x)));
    g_rw_buffers[output_buffer].Store4(destination + 16u, uint4(asuint(normal.y), asuint(normal.z), b.z, b.w));
    g_rw_buffers[output_buffer].Store4(destination + 32u, c);
    g_rw_buffers[output_buffer].Store4(destination + 48u, asuint(float4(tangent, d.w * mirror)));
}
