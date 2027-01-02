// Impostors (impostor/impostor.h) : a grid of views of an object, taken from all around it, drawn in its place from afar.
// What's rasterized is only a box around the object ; here, each pixel's ray is followed through the three views closest
// to it, down to the surface that their depth holds. They hardly ever agree exactly : what they show is blended, by how
// close the ray is to each one's own direction (after Brucks' octahedral impostors).
//
// Included by every pass that draws them, whatever they're seen from : the camera, the sun, a light.

#ifndef IMPOSTOR_COMMON_SLANG
#define IMPOSTOR_COMMON_SLANG

#include "render3d_common.slang"

static const float IMPOSTOR_SMALLEST_FRAME = 8.0; // impostor.h's

// --- How the views are laid out : impostor_view() in impostor.c -------------------------------------------

float2 impostor_encode(bool from_above, float3 d)
{
    if (from_above)
    {
        d.y = max(d.y, 0.0);
        float2 p = d.xz / max(abs(d.x) + d.y + abs(d.z), 1e-6);
        return float2(p.x + p.y, p.x - p.y);
    }

    return encode_octahedron(d.xzy);
}

float3 impostor_decode(bool from_above, float2 e)
{
    if (from_above)
    {
        float2 p = float2(e.x + e.y, e.x - e.y) * 0.5;
        return normalize(float3(p.x, 1.0 - abs(p.x) - abs(p.y), p.y));
    }

    return decode_octahedron(e).xzy;
}

void impostor_axes(float3 toward, out float3 right, out float3 up)
{
    float3 top = abs(toward.y) > 0.9999 ? float3(0.0, 0.0, -1.0) : float3(0.0, 1.0, 0.0);
    right = normalize(cross(top, toward));
    up = cross(toward, right);
}

// --- Following a ray ---------------------------------------------------------------------------------------

// Mirrors what render3d_add() packs.
struct Impostor
{
    float3 center;     // the object's space
    float radius;
    float frames;
    float frame_size;  // texels
    bool from_above;
};

Impostor load_impostor(Instance instance)
{
    Impostor impostor;
    impostor.center = instance.uv_transform.xyz;
    impostor.radius = instance.uv_transform.w;
    impostor.frames = float(instance.textures2.z & 0xFFu);
    impostor.frame_size = float((instance.textures2.z >> 8) & 0xFFFFu);
    impostor.from_above = (instance.textures2.z >> 31) != 0u;
    return impostor;
}

// One of the three views, and where the ray meets what it shows. Lengths are in radii, from the center.
struct ImpostorView
{
    float3 toward;
    float3 right;
    float3 up;
    float2 frame;      // in the grid
    float2 uv;         // in the textures
    float weight;
    float t;           // along the ray
    float coverage;
};

struct ImpostorHit
{
    ImpostorView views[3];
    float lod;
    float3 world;
};

// A point's place in a view's image, 0 to 1. Outside : it isn't in it.
float2 impostor_frame_uv(ImpostorView view, float3 p)
{
    return float2(dot(p, view.right), -dot(p, view.up)) * 0.5 + 0.5;
}

// The same in the textures : never closer to the next view than what the filtering of this level reads.
float2 impostor_texture_uv(Impostor impostor, ImpostorView view, float2 uv, float lod)
{
    float margin = 0.5 * exp2(ceil(lod)) / impostor.frame_size;
    return (view.frame + clamp(uv, margin, 1.0 - margin)) / impostor.frames;
}

// Where the ray is as deep as what the view shows there : closer and closer, from a first guess of that depth.
void impostor_follow(Instance instance, Impostor impostor, inout ImpostorView view, float3 origin, float3 direction, float lod, float depth, int steps)
{
    float along = min(dot(direction, view.toward), -0.15);
    float start = dot(origin, view.toward);
    float2 uv = float2(0.0, 0.0);

    for (int i = 0; i <= steps; i++)
    {
        view.t = (depth - start) / along;
        uv = impostor_frame_uv(view, origin + direction * view.t);
        view.uv = impostor_texture_uv(impostor, view, uv, lod);

        if (i < steps)
        {
            depth = g_textures[NonUniformResourceIndex(instance.textures.z)].SampleLevel(g_sampler_linear, view.uv, lod).a * 2.0 - 1.0;
        }
    }

    view.coverage = any(uv < 0.0) || any(uv > 1.0) ? 0.0 :
        g_textures[NonUniformResourceIndex(instance.textures.x)].SampleLevel(g_sampler_linear, view.uv, lod).a;
}

// What a ray of the world meets of the object, false : nothing. `footprint` : how wide a pixel is there, in the world.
bool impostor_trace(Instance instance, float3 origin, float3 direction, float footprint, out ImpostorHit hit)
{
    hit = (ImpostorHit)0;
    Impostor impostor = load_impostor(instance);

    // In the object's space, in radii from the center ; from where the ray is the closest to it.
    float3 o = (to_object(instance, origin) - impostor.center) / impostor.radius;
    float3 d = to_object_direction(instance, direction) / impostor.radius;
    float scale = length(d); // radii per meter along the ray
    d /= scale;
    o -= d * dot(o, d);

    if (dot(o, o) > 1.0)
    {
        return false;
    }

    hit.lod = clamp(log2(max(footprint * scale * impostor.frame_size * 0.5, 1e-6)), 0.0, log2(impostor.frame_size / IMPOSTOR_SMALLEST_FRAME));

    // The triangle of the grid that the ray comes from, and where in it. Cells are cut along the octahedron's edges.
    float last = impostor.frames - 1.0;
    float2 grid = saturate(impostor_encode(impostor.from_above, -d) * 0.5 + 0.5) * last;
    float2 cell = min(floor(grid), last - 1.0);
    float2 f = grid - cell;
    float2 middle = cell + 0.5 - last * 0.5;
    bool rising = (middle.x * middle.y > 0.0) == impostor.from_above; // from (0, 0) to (1, 1)

    float2 corners[3];
    float3 weights;

    if (rising)
    {
        corners[0] = float2(0.0, 0.0);
        corners[1] = float2(1.0, 1.0);
        corners[2] = f.x > f.y ? float2(1.0, 0.0) : float2(0.0, 1.0);
        weights = float3(1.0 - max(f.x, f.y), min(f.x, f.y), abs(f.x - f.y));
    }
    else
    {
        bool far_side = f.x + f.y > 1.0;
        corners[0] = float2(1.0, 0.0);
        corners[1] = float2(0.0, 1.0);
        corners[2] = far_side ? float2(1.0, 1.0) : float2(0.0, 0.0);
        weights = far_side ? float3(1.0 - f.y, 1.0 - f.x, f.x + f.y - 1.0) : float3(f.x, f.y, 1.0 - f.x - f.y);
    }

    // The closest view first : what it finds is where the others start from.
    int order = weights.x >= weights.y && weights.x >= weights.z ? 0 : weights.y >= weights.z ? 1 : 2;
    float3 first = float3(0.0, 0.0, 0.0);
    float sum = 0.0;
    float t = 0.0;

    for (int i = 0; i < 3; i++)
    {
        int k = (order + i) % 3;
        ImpostorView view = (ImpostorView)0;
        view.frame = cell + corners[k];
        view.weight = weights[k];

        if (view.weight > 0.01)
        {
            view.toward = impostor_decode(impostor.from_above, view.frame / last * 2.0 - 1.0);
            impostor_axes(view.toward, view.right, view.up);
            impostor_follow(instance, impostor, view, o, d, hit.lod, i == 0 ? 0.0 : dot(first, view.toward), i == 0 ? 3 : 2);
            first = i == 0 ? o + d * view.t : first;
            view.weight *= view.coverage;
            sum += view.weight;
            t += view.weight * view.t;
        }
        else
        {
            view.weight = 0.0;
        }

        hit.views[i] = view;
    }

    if (sum < instance.surface.w)
    {
        return false;
    }

    hit.views[0].weight /= sum;
    hit.views[1].weight /= sum;
    hit.views[2].weight /= sum;
    hit.world = to_world(instance, impostor.center + (o + d * (t / sum)) * impostor.radius);
    return true;
}

// The normal of a single texel of a single view, each as often as it would count in their average. Leaves face everywhere :
// their average would face the view, and be lit by what's behind it. So like the object's own, each pixel's is one
// of them ; those of a smooth surface are all the same.
float3 impostor_normal(Instance instance, ImpostorHit hit, float2 pixel)
{
    Frame frame = load_frame();
    Impostor impostor = load_impostor(instance);
    float choice = frame_noise(frame, pixel + float2(47.0, 17.0));
    int i = choice < hit.views[0].weight ? 0 : choice < hit.views[0].weight + hit.views[1].weight ? 1 : 2;
    i = hit.views[i].weight > 0.0 ? i : 0;

    ImpostorView view = hit.views[i];
    float lod = floor(hit.lod + frame_noise(frame, pixel + float2(113.0, 71.0)));
    float2 offset = float2(frame_noise(frame, pixel + float2(29.0, 131.0)), frame_noise(frame, pixel + float2(83.0, 197.0))) - 0.5;
    float2 uv = view.uv + offset * exp2(lod) / (impostor.frames * impostor.frame_size);
    float2 n = g_textures[NonUniformResourceIndex(instance.textures.y)].SampleLevel(g_sampler_point, uv, lod).xy * 2.0 - 1.0;
    return view.right * n.x + view.up * n.y + view.toward * sqrt(saturate(1.0 - dot(n, n)));
}

// What's there, seen by this pixel.
Surface impostor_surface(Instance instance, ImpostorHit hit, float2 pixel)
{
    Surface s;
    s.position = hit.world;
    s.albedo = float3(0.0, 0.0, 0.0);
    s.emissive = float3(0.0, 0.0, 0.0);
    s.baked = float3(-1.0, 0.0, 0.0);
    s.baked_sun = -1.0;
    float3 normal = float3(0.0, 0.0, 0.0);
    float3 material = float3(0.0, 0.0, 0.0);
    float4 light = float4(0.0, 0.0, 0.0, 0.0);

    for (int i = 0; i < 3; i++)
    {
        ImpostorView view = hit.views[i];
        float w = view.weight;

        if (w <= 0.0)
        {
            continue;
        }

        float2 n = g_textures[NonUniformResourceIndex(instance.textures.y)].SampleLevel(g_sampler_linear, view.uv, hit.lod).xy * 2.0 - 1.0;
        s.albedo += w * g_textures[NonUniformResourceIndex(instance.textures.x)].SampleLevel(g_sampler_linear, view.uv, hit.lod).rgb;
        material += w * g_textures[NonUniformResourceIndex(instance.textures.z)].SampleLevel(g_sampler_linear, view.uv, hit.lod).rgb;
        normal += w * (view.right * n.x + view.up * n.y + view.toward * sqrt(saturate(1.0 - dot(n, n))));

        if (instance.textures.w != NO_TEXTURE)
        {
            s.emissive += w * g_textures[NonUniformResourceIndex(instance.textures.w)].SampleLevel(g_sampler_linear, view.uv, hit.lod).rgb;
        }

        if (instance.textures2.w != NO_TEXTURE)
        {
            light += w * g_textures[NonUniformResourceIndex(instance.textures2.w)].SampleLevel(g_sampler_linear, view.uv, max(hit.lod - 1.0, 0.0));
        }
    }

    s.normal = normal_to_world(instance, normalize(impostor_normal(instance, hit, pixel)));
    s.geometric_normal = normal_to_world(instance, normalize(normal));
    s.occlusion = material.x;
    s.roughness = clamp(material.y, 0.045, 1.0);
    s.metallic = material.z;
    s.emissive *= instance.emissive.rgb;

    if (instance.textures2.w != NO_TEXTURE)
    {
        s.baked = max(light.rgb, float3(0.0, 0.0, 0.0));
        s.baked_sun = instance.lightmap.w != 0u ? saturate(light.a) : -1.0;
    }
    else if (instance.lightmap.z != 0u)
    {
        // One of a crowd : what its lightmap has on average (place_member()).
        float3 up = normalize(float3(instance.model[0].y, instance.model[1].y, instance.model[2].y));
        float3 down_light = float3(instance.normal_matrix[0].w, instance.normal_matrix[1].w, instance.normal_matrix[2].w);
        s.baked = lerp(down_light, instance.lightmap_transform.rgb, dot(s.normal, up) * 0.5 + 0.5);
        s.baked_sun = instance.lightmap.w != 0u ? saturate(instance.lightmap_transform.w) : -1.0;
    }

    return s;
}

// --- The passes' ------------------------------------------------------------------------------------------

// From the box's vertex shaders (impostor.slang). Centroid : what Direct3D wants of a shader that only writes depths further
// than its triangle's (SV_DepthGreaterEqual).
struct ImpostorVaryings
{
    centroid float4 position : SV_Position;
    float3 world : TEXCOORD0;
    nointerpolation uint draw : TEXCOORD1;
};

// --- From the camera ---------------------------------------------------------------------------------------

struct CameraRay
{
    float3 origin;
    float3 direction;
    float2 footprint; // how wide a pixel is, in the world : x + y * the distance
};

CameraRay camera_ray(Frame frame, float2 pixel)
{
    float2 ndc = float2(pixel.x * frame.resolution.z * 2.0 - 1.0, 1.0 - pixel.y * frame.resolution.w * 2.0);
    float4 far_point = mul_rows(frame.inverse_view_projection, float4(ndc, 1.0, 1.0));
    float size = abs(frame.inverse_projection[1].y) * 2.0 * frame.resolution.w;
    CameraRay ray;

    if (frame.inverse_projection[3].z == 0.0) // orthographic
    {
        ray.origin = far_point.xyz / far_point.w;
        ray.direction = -frame.view[2].xyz;
        ray.footprint = float2(size, 0.0);
    }
    else
    {
        ray.origin = frame.camera_position.xyz;
        ray.direction = normalize(far_point.xyz / far_point.w - ray.origin);
        ray.footprint = float2(0.0, size);
    }

    return ray;
}

bool impostor_from_camera(Frame frame, Instance instance, float2 pixel, out ImpostorHit hit)
{
    CameraRay ray = camera_ray(frame, pixel);
    float distance = length(to_world(instance, instance.uv_transform.xyz) - ray.origin);
    return impostor_trace(instance, ray.origin, ray.direction, ray.footprint.x + ray.footprint.y * distance, hit);
}

float impostor_camera_depth(Frame frame, float3 world)
{
    float4 p = float4(world, 1.0);
    return saturate(dot(frame.view_projection[2], p) / dot(frame.view_projection[3], p));
}

#endif // IMPOSTOR_COMMON_SLANG
