// The lightmapper's rays, on the graphics card (editor/authoring/bake/bake_gpu.c) : what lightmap texels and
// light probes gather, path by path. The same computation as bake.c does on the CPU, function by function ; what
// comes before (charts, placement) and after (denoising, sharpening) is done there for all devices.
//
// Rays are traced in either of two ways :
// - lightmapper_rt.slang, which is this file with LIGHTMAPPER_RAY_QUERY : by the ray tracing hardware ;
// - this file alone : the hardware's work is emulated, a stack going through bake.c's own tree of boxes (BVH)
//   down to its triangles. Runs wherever compute shaders do.
//
// Each dispatch adds a few samples to a range of texels or probes, whose sums stay in a buffer until the
// last one : a bake is cut into slices as short as the editor's frames need them to be.

[[vk::binding(1, 0)]] ByteAddressBuffer g_buffers[] : register(t0, space2);
[[vk::binding(8, 0)]] RWByteAddressBuffer g_rw_buffers[16] : register(u0, space5); // GPU_MAX_STORAGE_BUFFERS

#ifdef LIGHTMAPPER_RAY_QUERY
[[vk::binding(6, 0)]] RaytracingAccelerationStructure g_tlas[3] : register(t0, space3); // GPU_STATIC_RAY_SCENE : 2
#endif

// Mirrors Constants in bake_gpu.c : buffers, by their index.
[vk::push_constant]
cbuffer Push
{
    uint parameters_buffer;
    uint lights_buffer;
    uint shading_buffer;    // per triangle : TriangleShading
    uint triangles_buffer;  // emulation : per triangle, its corner and edges
    uint nodes_buffer;      // emulation : the tree
    uint items_buffer;      // the batch's texels, or probes
    uint charts_buffer;
    uint surface_buffer;    // the charts' triangles
    uint entries_buffer;    // texels' lists of them
    uint sums_buffer;       // in g_rw_buffers
    uint first_item;        // of the batch
    uint item_count;
    uint first_sample;
    uint sample_count;
    uint batch_first;       // the batch's first item among all of the bake's
    uint places_buffer;     // where the crowds' are
};

static const float PI = 3.14159265359;
static const float RAY_OFFSET = 2e-3;
static const float NEAREST_HIT = 1e-5;
static const float FAR = 1e30;
static const uint BURIED_RAYS = 64u;
static const uint SUN_SAMPLES = 16u;
static const uint SAMPLE_TRIES = 4u;
static const uint MAX_LAYERS = 16u;
static const uint NONE = 0xFFFFFFFFu;

// --- Parameters : mirrors Parameters in bake_gpu.c

static const uint PARAMETERS_SKY = 0u;       // 9 float4
static const uint PARAMETERS_SUN = 144u;     // xyz : toward it ; w : its disk's radius, at a distance of 1
static const uint PARAMETERS_COUNTS = 160u;  // lights, whether the sun's shadows are baked, bounces, samples that look at the lights
static const uint PARAMETERS_SCENE = 176u;   // emulation : whether the scene has triangles of its own, the root of the places' tree, the number of
                                             // triangles ; hardware : the first of its own that don't block light
static const uint PARAMETERS_PROBES = 192u;  // margin and reach of the virtual offset, its validity, rays per probe

struct Counts
{
    uint lights;
    bool sun;
    uint bounces;
    uint lit_samples;
};

Counts load_counts()
{
    uint4 c = g_buffers[parameters_buffer].Load4(PARAMETERS_COUNTS);
    Counts counts;
    counts.lights = c.x;
    counts.sun = c.y != 0u;
    counts.bounces = c.z;
    counts.lit_samples = c.w;
    return counts;
}

// --- Random numbers

uint hash_u32(uint x)
{
    x ^= x >> 16;
    x *= 0x21F0AAADu;
    x ^= x >> 15;
    x *= 0x735A2D97u;
    x ^= x >> 15;
    return x;
}

float random_float(inout uint state) // PCG
{
    uint old = state;
    state = old * 747796405u + 2891336453u;
    uint word = ((old >> ((old >> 28) + 4u)) ^ old) * 277803737u;
    return float(((word >> 22) ^ word) >> 8) * (1.0 / 16777216.0);
}

uint owen_scramble(uint x, uint seed)
{
    x = reversebits(x) + seed;
    x ^= x * 0x6C50B47Cu;
    x ^= x * 0xB82F1E52u;
    x ^= x * 0xC7AFE638u;
    x ^= x * 0x8D22F6E6u;
    return reversebits(x);
}

// The index-th of a texel's points in the unit square (see "Texels' samples" in bake.c).
float2 sample_point(uint index, uint pair, uint texel_seed)
{
    uint seed = hash_u32(texel_seed + pair * 0x9E3779B9u);
    index = owen_scramble(index, seed);
    uint x = reversebits(index);
    uint y = 0u;
    uint v = 1u << 31;

    for (uint i = index; i != 0u; i >>= 1)
    {
        y ^= (i & 1u) != 0u ? v : 0u;
        v ^= v >> 1;
    }

    return float2(float(owen_scramble(x, hash_u32(seed + 1u)) >> 8), float(owen_scramble(y, hash_u32(seed + 2u)) >> 8)) * (1.0 / 16777216.0);
}

void basis(float3 n, out float3 t, out float3 b)
{
    float s = n.z >= 0.0 ? 1.0 : -1.0;
    float a = -1.0 / (s + n.z);
    float c = n.x * n.y * a;
    t = float3(1.0 + s * n.x * n.x * a, s * c, -s * n.x);
    b = float3(c, s + n.y * n.y * a, -n.y);
}

float3 cosine_direction(float3 n, float2 u)
{
    float radius = sqrt(u.x);
    float phi = 2.0 * PI * u.y;
    float3 t, b;
    basis(n, t, b);
    return normalize(t * (radius * cos(phi)) + b * (radius * sin(phi)) + n * sqrt(max(0.0, 1.0 - u.x)));
}

float3 sphere_direction(uint i, uint count, float rotation)
{
    float z = 1.0 - (2.0 * float(i) + 1.0) / float(count);
    float r = sqrt(max(0.0, 1.0 - z * z));
    float phi = float(i) * 2.39996323 + rotation;
    return float3(r * cos(phi), z, r * sin(phi));
}

float luminance(float3 c)
{
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

// --- Rays

// Where one of a crowd is (mirrors GpuPlace in bake_gpu.c) : 96 bytes.
struct Place
{
    float4 to_local[3];
    float3 normals0;
    uint occluders;     // hardware : its first triangle, of those that block light ; then of the others
    float3 normals1;
    uint others;
    float3 normals2;
    uint root;          // emulation : its tree's
};

static const uint PLACE_SIZE = 96u;

struct Hit
{
    bool found;
    uint triangle;
    uint place;          // 0 : none, it's one of the scene's own ; else its place, plus one
    float t;
    float2 barycentrics; // of its second and third corners
};

#ifdef LIGHTMAPPER_RAY_QUERY

// Every part of the scene is two lists of triangles : those that block light, which shadow rays keep to, then the
// others. Their InstanceID : twice the hit's place, and one more for the others.
static const uint MASK_OCCLUDERS = 1u;

RayDesc ray_desc(float3 origin, float3 direction, float max_t)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = NEAREST_HIT;
    ray.TMax = max_t;
    return ray;
}

bool occluded(float3 origin, float3 direction, float max_t)
{
    if (max_t <= NEAREST_HIT)
    {
        return false;
    }

    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
    query.TraceRayInline(g_tlas[2], 0, MASK_OCCLUDERS, ray_desc(origin, direction, max_t));
    query.Proceed();
    return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}

Hit closest_hit(float3 origin, float3 direction)
{
    RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
    query.TraceRayInline(g_tlas[2], 0, 0xFF, ray_desc(origin, direction, FAR));
    query.Proceed();

    Hit hit;
    hit.found = query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
    hit.triangle = 0u;
    hit.place = 0u;
    hit.t = FAR;
    hit.barycentrics = float2(0.0, 0.0);

    if (hit.found)
    {
        uint id = query.CommittedInstanceID();
        hit.place = id >> 1;
        uint first = (id & 1u) != 0u ? g_buffers[parameters_buffer].Load(PARAMETERS_SCENE + 12u) : 0u;

        if (hit.place > 0u)
        {
            first = g_buffers[places_buffer].Load((hit.place - 1u) * PLACE_SIZE + ((id & 1u) != 0u ? 76u : 60u));
        }

        hit.triangle = query.CommittedPrimitiveIndex() + first;
        hit.t = query.CommittedRayT();
        hit.barycentrics = query.CommittedTriangleBarycentrics();
    }

    return hit;
}

#else

// The tree (mirrors GpuNode in bake_gpu.c) : each node has its two children's boxes, and where they are. A leaf
// has its first triangle and how many follow it, up to 4.
static const uint NODE_SIZE = 64u;
static const uint TRIANGLE_SIZE = 48u;
static const uint LEAF = 0x80000000u;
static const uint PLACE = 0x40000000u; // on the stack : what's in a place
static const uint STACK_SIZE = 104u;    // MAX_BVH_DEPTH, and a margin, for the places' tree and one of theirs

bool ray_box(float3 origin, float3 inverse, float3 lo, float3 hi, float max_t, out float entry)
{
    float3 a = (lo - origin) * inverse;
    float3 b = (hi - origin) * inverse;
    float3 near = min(a, b);
    float3 far = max(a, b);
    entry = max(max(near.x, near.y), max(near.z, 0.0));
    return entry <= min(min(far.x, far.y), min(far.z, max_t));
}

float3 ray_inverse(float3 direction)
{
    return 1.0 / float3(abs(direction.x) > 1e-12 ? direction.x : 1e-12, abs(direction.y) > 1e-12 ? direction.y : 1e-12,
        abs(direction.z) > 1e-12 ? direction.z : 1e-12);
}

// Goes through the tree, the nearer child first, then through that of the places, down into the tree of each one that
// the ray meets, in its own space. Distances are the same there : the direction keeps its length. `any` : stops at the first triangle found that blocks light.
Hit trace(float3 world_origin, float3 world_direction, float max_t, bool any)
{
    Hit hit;
    hit.found = false;
    hit.triangle = 0u;
    hit.place = 0u;
    hit.t = max_t;
    hit.barycentrics = float2(0.0, 0.0);

    uint3 scene = g_buffers[parameters_buffer].Load3(PARAMETERS_SCENE);

    if (scene.x == 0u && scene.y == NONE)
    {
        return hit;
    }

    float3 origin = world_origin;
    float3 direction = world_direction;
    float3 inverse = ray_inverse(direction);

    uint stack[STACK_SIZE];
    stack[0] = scene.y;
    uint top = scene.x != 0u && scene.y != NONE ? 1u : 0u;
    uint current = scene.x != 0u ? 0u : scene.y;
    uint place = 0u;  // the one it's in, plus one
    uint outside = 0u; // and where the stack goes back to the world

    for (;;)
    {
        if ((current & (LEAF | PLACE)) == PLACE)
        {
            place = (current & ~PLACE) + 1u;
            outside = top;
            Place p = g_buffers[places_buffer].Load<Place>((place - 1u) * PLACE_SIZE);
            origin = float3(dot(p.to_local[0], float4(world_origin, 1.0)), dot(p.to_local[1], float4(world_origin, 1.0)), dot(p.to_local[2], float4(world_origin, 1.0)));
            direction = float3(dot(p.to_local[0].xyz, world_direction), dot(p.to_local[1].xyz, world_direction), dot(p.to_local[2].xyz, world_direction));
            inverse = ray_inverse(direction);
            current = p.root;
            continue;
        }

        if ((current & LEAF) == 0u)
        {
            uint address = current * NODE_SIZE;
            uint4 left_lo = g_buffers[nodes_buffer].Load4(address);
            uint4 left_hi = g_buffers[nodes_buffer].Load4(address + 16u);
            uint4 right_lo = g_buffers[nodes_buffer].Load4(address + 32u);
            uint4 right_hi = g_buffers[nodes_buffer].Load4(address + 48u);
            float left_t, right_t;
            bool left = ray_box(origin, inverse, asfloat(left_lo.xyz), asfloat(left_hi.xyz), hit.t, left_t);
            bool right = ray_box(origin, inverse, asfloat(right_lo.xyz), asfloat(right_hi.xyz), hit.t, right_t);

            if (left && right)
            {
                bool left_first = left_t < right_t;
                stack[top++] = left_first ? right_lo.w : left_lo.w;
                current = left_first ? left_lo.w : right_lo.w;
                continue;
            }

            if (left || right)
            {
                current = left ? left_lo.w : right_lo.w;
                continue;
            }
        }
        else
        {
            uint first = current & 0x1FFFFFFFu;
            uint count = ((current >> 29) & 3u) + 1u;

            // Past the triangles : places.
            if (first >= scene.z)
            {
                for (uint i = 0u; i < count; i++)
                {
                    stack[top++] = PLACE | (first - scene.z + i);
                }

                count = 0u;
            }

            for (uint i = first; i < first + count; i++)
            {
                // Möller-Trumbore, both sides.
                uint address = i * TRIANGLE_SIZE;
                uint4 corner = g_buffers[triangles_buffer].Load4(address);
                float3 e1 = asfloat(g_buffers[triangles_buffer].Load3(address + 16u));
                float3 e2 = asfloat(g_buffers[triangles_buffer].Load3(address + 32u));

                if (any && corner.w == 0u)
                {
                    continue;
                }

                float3 p = cross(direction, e2);
                float det = dot(e1, p);

                if (abs(det) < 1e-12)
                {
                    continue;
                }

                float inv = 1.0 / det;
                float3 s = origin - asfloat(corner.xyz);
                float u = dot(s, p) * inv;
                float3 q = cross(s, e1);
                float v = dot(direction, q) * inv;
                float t = dot(e2, q) * inv;

                if (u >= 0.0 && v >= 0.0 && u + v <= 1.0 && t > NEAREST_HIT && t < hit.t)
                {
                    hit.found = true;
                    hit.triangle = i;
                    hit.place = place;
                    hit.t = t;
                    hit.barycentrics = float2(u, v);

                    if (any)
                    {
                        return hit;
                    }
                }
            }
        }

        if (top == 0u)
        {
            return hit;
        }

        if (place > 0u && top == outside)
        {
            place = 0u;
            origin = world_origin;
            direction = world_direction;
            inverse = ray_inverse(direction);
        }

        current = stack[--top];
    }
}

bool occluded(float3 origin, float3 direction, float max_t)
{
    return trace(origin, direction, max_t, true).found;
}

Hit closest_hit(float3 origin, float3 direction)
{
    return trace(origin, direction, FAR, false);
}

#endif

// --- Surfaces

// Mirrors GpuShading in bake_gpu.c : 32 bytes.
struct TriangleShading
{
    float3 normal;
    uint emissive;      // RGB9E5
    uint albedo[3];     // RGB10
    float see_through;  // BakePart's
};

static const uint SHADING_SIZE = 32u;

float3 unpack_rgb10(uint c)
{
    return float3(float(c & 1023u), float((c >> 10) & 1023u), float((c >> 20) & 1023u)) * (1.0 / 1023.0);
}

float3 unpack_rgb9e5(uint c)
{
    return float3(float(c & 511u), float((c >> 9) & 511u), float((c >> 18) & 511u)) * exp2(float(c >> 27) - 24.0);
}

float3 hit_normal(Hit hit)
{
    float3 n = asfloat(g_buffers[shading_buffer].Load3(hit.triangle * SHADING_SIZE));

    if (hit.place == 0u)
    {
        return n;
    }

    Place p = g_buffers[places_buffer].Load<Place>((hit.place - 1u) * PLACE_SIZE);
    return normalize(float3(dot(p.normals0, n), dot(p.normals1, n), dot(p.normals2, n)));
}

float hit_see_through(Hit hit)
{
    return asfloat(g_buffers[shading_buffer].Load(hit.triangle * SHADING_SIZE + 28u));
}

float3 sky_radiance(float3 n)
{
    float basis_values[9] = {
        0.282095, 0.488603 * n.y, 0.488603 * n.z, 0.488603 * n.x,
        1.092548 * n.x * n.y, 1.092548 * n.y * n.z, 0.315392 * (3.0 * n.z * n.z - 1.0),
        1.092548 * n.x * n.z, 0.546274 * (n.x * n.x - n.y * n.y)
    };

    float3 sum = float3(0.0, 0.0, 0.0);

    for (uint i = 0u; i < 9u; i++)
    {
        sum += asfloat(g_buffers[parameters_buffer].Load3(PARAMETERS_SKY + i * 16u)) * basis_values[i];
    }

    return max(sum, 0.0);
}

// --- Lights

// Mirrors GpuLight in bake_gpu.c : 64 bytes.
struct Light
{
    float3 position;
    uint type;          // BakeLightType
    float3 direction;   // directional : toward it ; spot : where it points
    float range;
    float3 color;
    float clearance;    // what's this close to it doesn't shadow it
    float cos_outer;
    float cos_inner;
    uint baked;
    uint unused;
};

static const uint LIGHT_DIRECTIONAL = 0u;
static const uint LIGHT_SPOT = 2u;

Light load_light(uint index)
{
    return g_buffers[lights_buffer].Load<Light>(index * 64u);
}

// A light's irradiance at p, at normal incidence, its direction L (toward it), and how far it is : what it
// would give if nothing were in the way.
bool light_unshadowed(Light light, float3 p, out float3 irradiance, out float3 L, out float distance)
{
    irradiance = light.color;
    L = light.direction;
    distance = FAR;

    if (light.type == LIGHT_DIRECTIONAL)
    {
        return true;
    }

    float3 to_light = light.position - p;
    float d2 = dot(to_light, to_light);
    float range2 = light.range * light.range;

    if (d2 >= range2)
    {
        return false;
    }

    float d = sqrt(d2);
    L = to_light / max(d, 1e-4);
    distance = d - 1e-3;
    float window = 1.0 - (d2 * d2) / (range2 * range2);
    float attenuation = window * window / max(d2, 1e-4);

    if (light.type == LIGHT_SPOT)
    {
        float cone = saturate((dot(-L, light.direction) - light.cos_outer) / (light.cos_inner - light.cos_outer));
        attenuation *= cone * cone;
    }

    irradiance = light.color * attenuation;
    return attenuation > 0.0;
}

// Irradiance / PI from the baked lights, on a surface.
float3 direct_light(float3 origin, float3 n, uint light_count)
{
    float3 total = float3(0.0, 0.0, 0.0);

    for (uint i = 0u; i < light_count; i++)
    {
        Light light = load_light(i);
        float3 irradiance, L;
        float distance;

        if (light.baked != 0u && light_unshadowed(light, origin, irradiance, L, distance))
        {
            float n_dot_l = dot(n, L);

            if (n_dot_l > 0.0 && !occluded(origin, L, distance - light.clearance))
            {
                total += irradiance * (n_dot_l / PI);
            }
        }
    }

    return total;
}

// Irradiance / PI from every light, estimated with one shadow ray : a light picked in proportion to what it
// would give unshadowed (going through them once, each replacing the last pick with the right chance).
float3 sampled_direct_light(float3 p, float3 n, uint light_count, inout uint random)
{
    float total = 0.0;
    float picked_weight = 0.0;
    uint picked = 0u;

    for (uint i = 0u; i < light_count; i++)
    {
        Light light = load_light(i);
        float3 irradiance, L;
        float distance;

        // The inside of a light's own lamp, blinding from so near, is left out.
        if (light_unshadowed(light, p, irradiance, L, distance) && distance > light.clearance)
        {
            float weight = max(dot(n, L), 0.0) * (irradiance.x + irradiance.y + irradiance.z);

            if (weight > 0.0)
            {
                total += weight;

                if (random_float(random) * total < weight)
                {
                    picked = i;
                    picked_weight = weight;
                }
            }
        }
    }

    if (picked_weight <= 0.0)
    {
        return float3(0.0, 0.0, 0.0);
    }

    Light light = load_light(picked);
    float3 irradiance, L;
    float distance;
    float3 origin = p + n * RAY_OFFSET;

    if (!light_unshadowed(light, origin, irradiance, L, distance) || occluded(origin, L, distance - light.clearance))
    {
        return float3(0.0, 0.0, 0.0);
    }

    return irradiance * (max(dot(n, L), 0.0) / PI * total / picked_weight);
}

// Whether a point of the sun's disk is seen past the static geometry.
bool sees_sun(float3 origin, float2 u)
{
    float4 sun = asfloat(g_buffers[parameters_buffer].Load4(PARAMETERS_SUN));
    float3 t, b;
    basis(sun.xyz, t, b);
    float r = sun.w * sqrt(u.x);
    float phi = 2.0 * PI * u.y;
    return !occluded(origin, normalize(sun.xyz + t * (r * cos(phi)) + b * (r * sin(phi))), FAR);
}

// The radiance coming back along a ray, bouncing around the scene. `sky` : how much of the sky's comes back,
// along the same path. `inside` : the ray met the back of a surface, which is to say that it started inside
// geometry.
float3 radiance(float3 origin, float3 direction, Counts counts, inout uint random, out float3 sky, out bool inside)
{
    float3 result = float3(0.0, 0.0, 0.0);
    float3 throughput = float3(1.0, 1.0, 1.0);
    sky = float3(0.0, 0.0, 0.0);
    inside = false;

    for (uint bounce = 0u; bounce < counts.bounces; bounce++)
    {
        Hit hit = closest_hit(origin, direction);
        float see_through = hit.found ? hit_see_through(hit) : 0.0;

        // Leaves : some of the light goes on between them.
        for (uint layer = 0u; layer < MAX_LAYERS && see_through > 0.0 && random_float(random) < see_through; layer++)
        {
            origin += direction * (hit.t + 1e-4);
            hit = closest_hit(origin, direction);
            see_through = hit.found ? hit_see_through(hit) : 0.0;
        }

        if (!hit.found)
        {
            sky = throughput;
            return result + throughput * sky_radiance(direction);
        }

        uint emissive = g_buffers[shading_buffer].Load(hit.triangle * SHADING_SIZE + 12u);
        uint3 colors = g_buffers[shading_buffer].Load3(hit.triangle * SHADING_SIZE + 16u);
        float3 n = hit_normal(hit);

        // And both of their sides are the outside.
        if (see_through > 0.0 && dot(n, direction) > 0.0)
        {
            n = -n;
        }

        if (dot(n, direction) > 0.0)
        {
            inside = bounce == 0u;
            return result;
        }

        float3 albedo = unpack_rgb10(colors.x) * (1.0 - hit.barycentrics.x - hit.barycentrics.y) +
            unpack_rgb10(colors.y) * hit.barycentrics.x + unpack_rgb10(colors.z) * hit.barycentrics.y;
        float3 p = origin + direction * hit.t;
        result += throughput * unpack_rgb9e5(emissive);
        throughput *= albedo;
        result += throughput * sampled_direct_light(p, n, counts.lights, random);

        origin = p + n * RAY_OFFSET;
        float u1 = random_float(random);
        float u2 = random_float(random);
        direction = cosine_direction(n, float2(u1, u2));
    }

    return result;
}

// --- Texels

// Mirrors GpuTexel in bake_gpu.c : 32 bytes.
struct TexelItem
{
    float2 lo;          // where its samples go, on its chart's plane
    float2 hi;
    uint chart;
    uint first;         // its triangles
    uint count;
    float size;
};

// Mirrors GpuChart : 48 bytes.
struct ChartFrame
{
    float3 origin;
    float3 u;
    float3 v;
    float3 w;
};

// Mirrors SurfaceTriangle in bake_internal.h : 48 bytes.
struct SurfaceTriangle
{
    float3 corners[3];
    uint normals[3];
};

SurfaceTriangle load_surface_triangle(uint entry)
{
    uint address = g_buffers[entries_buffer].Load(entry * 4u) * 48u;
    SurfaceTriangle t;
    t.corners[0] = asfloat(g_buffers[surface_buffer].Load3(address));
    t.corners[1] = asfloat(g_buffers[surface_buffer].Load3(address + 12u));
    t.corners[2] = asfloat(g_buffers[surface_buffer].Load3(address + 24u));
    uint3 normals = g_buffers[surface_buffer].Load3(address + 36u);
    t.normals[0] = normals.x;
    t.normals[1] = normals.y;
    t.normals[2] = normals.z;
    return t;
}

float3 unpack_normal(uint packed)
{
    float x = float(packed & 0xFFFFu) / 65535.0 * 2.0 - 1.0;
    float y = float(packed >> 16) / 65535.0 * 2.0 - 1.0;
    float z = 1.0 - abs(x) - abs(y);
    float fold = max(-z, 0.0);
    return normalize(float3(x + (x >= 0.0 ? -fold : fold), y + (y >= 0.0 ? -fold : fold), z));
}

// The closest point of a 2D triangle to q, as barycentrics, and how far it is.
float closest_barycentrics(SurfaceTriangle t, float2 q, out float3 l)
{
    float2 a = t.corners[0].xy, b = t.corners[1].xy, c = t.corners[2].xy;
    float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    l = float3(1.0, 0.0, 0.0);

    if (abs(area) > 1e-12)
    {
        float l1 = ((q.x - a.x) * (c.y - a.y) - (q.y - a.y) * (c.x - a.x)) / area;
        float l2 = ((b.x - a.x) * (q.y - a.y) - (b.y - a.y) * (q.x - a.x)) / area;

        if (l1 >= 0.0 && l2 >= 0.0 && l1 + l2 <= 1.0)
        {
            l = float3(1.0 - l1 - l2, l1, l2);
            return 0.0;
        }
    }

    // Outside : the closest point of its three edges.
    float best = FAR;

    for (uint e = 0u; e < 3u; e++)
    {
        uint next = e == 2u ? 0u : e + 1u;
        float2 p0 = t.corners[e].xy;
        float2 edge = t.corners[next].xy - p0;
        float l2 = dot(edge, edge);
        float s = l2 > 1e-12 ? saturate(dot(q - p0, edge) / l2) : 0.0;
        float2 d = p0 + edge * s - q;
        float d2 = dot(d, d);

        if (d2 < best)
        {
            best = d2;
            l = e == 0u ? float3(1.0 - s, s, 0.0) : e == 1u ? float3(0.0, 1.0 - s, s) : float3(s, 0.0, 1.0 - s);
        }
    }

    return sqrt(best);
}

// A point of the surface somewhere in a texel : its position, and the surface's normals there. Where the texel
// sticks out of its chart's triangles, others are drawn.
void surface_point(TexelItem texel, float2 u, inout uint random, out float3 position, out float3 normal, out float3 face)
{
    SurfaceTriangle t = load_surface_triangle(texel.first);
    float3 l = float3(1.0, 0.0, 0.0);
    bool found = false;
    float2 q = lerp(texel.lo, texel.hi, u);

    for (uint attempt = 0u; attempt < SAMPLE_TRIES && !found; attempt++)
    {
        if (attempt > 0u)
        {
            float u1 = random_float(random);
            float u2 = random_float(random);
            q = lerp(texel.lo, texel.hi, float2(u1, u2));
        }

        for (uint i = 0u; i < texel.count && !found; i++)
        {
            t = load_surface_triangle(texel.first + i);
            found = closest_barycentrics(t, q, l) <= 0.0;
        }
    }

    // None : the closest to the last one. Not quite on the edge, which may be where a wall stands.
    if (!found)
    {
        float nearest = FAR;
        uint closest = texel.first;

        for (uint i = 0u; i < texel.count; i++)
        {
            float3 candidate;
            float d = closest_barycentrics(load_surface_triangle(texel.first + i), q, candidate);

            if (d < nearest)
            {
                nearest = d;
                closest = texel.first + i;
                l = candidate;
            }
        }

        t = load_surface_triangle(closest);
        float3 inside = 1.0 / 3.0 - l;
        float distance = length(t.corners[0].xy * inside.x + t.corners[1].xy * inside.y + t.corners[2].xy * inside.z);
        l += inside * min(0.5, 0.1 * texel.size / max(distance, 1e-9));
    }

    ChartFrame chart = g_buffers[charts_buffer].Load<ChartFrame>(texel.chart * 48u);
    float3 corners[3];

    for (uint k = 0u; k < 3u; k++)
    {
        corners[k] = chart.u * t.corners[k].x + chart.v * t.corners[k].y + chart.w * t.corners[k].z;
    }

    position = chart.origin + corners[0] * l.x + corners[1] * l.y + corners[2] * l.z;
    face = normalize(cross(corners[1] - corners[0], corners[2] - corners[0]));
    float3 n = unpack_normal(t.normals[0]) * l.x + unpack_normal(t.normals[1]) * l.y + unpack_normal(t.normals[2]) * l.z;
    normal = normalize(chart.u * n.x + chart.v * n.y + chart.w * n.z);

    // Shading normals turned away from the face (smoothed over a sharp edge) would sample inside.
    if (dot(normal, face) < 0.2)
    {
        normal = face;
    }
}

// Mirrors Gathered in bake_internal.h : 64 bytes.
static const uint SUMS_SIZE = 64u;

[shader("compute")]
[numthreads(64, 1, 1)]
void lmTexelsCs(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= item_count)
    {
        return;
    }

    uint item = first_item + id.x;
    TexelItem texel = g_buffers[items_buffer].Load<TexelItem>(item * 32u);
    Counts counts = load_counts();
    uint seed = hash_u32(batch_first + item + 1u);

    uint address = item * SUMS_SIZE;
    float4 indirect = float4(0.0, 0.0, 0.0, 0.0);   // w : squares of its luminance
    float4 direct = float4(0.0, 0.0, 0.0, 0.0);     // w : valid samples
    float4 brightest = float4(0.0, 0.0, 0.0, 0.0);  // w : samples that see the sun
    float lit_samples = 0.0;

    // The first samples start over : the buffer still has another batch's.
    if (first_sample > 0u)
    {
        indirect = asfloat(g_rw_buffers[sums_buffer].Load4(address));
        direct = asfloat(g_rw_buffers[sums_buffer].Load4(address + 16u));
        brightest = asfloat(g_rw_buffers[sums_buffer].Load4(address + 32u));
        lit_samples = asfloat(g_rw_buffers[sums_buffer].Load(address + 48u));
    }

    for (uint s = first_sample; s < first_sample + sample_count; s++)
    {
        uint random = hash_u32(seed ^ hash_u32(s + 1u));
        float3 p, n, face;
        surface_point(texel, sample_point(s, 0u, seed), random, p, n, face);
        float3 origin = p + face * RAY_OFFSET;

        // Rays from a smoothed normal may dive under the face : into the face's hemisphere, then.
        float2 u = sample_point(s, 1u, seed);
        float3 d = cosine_direction(n, u);

        if (dot(d, face) <= 0.0)
        {
            d = cosine_direction(face, u);
        }

        // A point inside other geometry (the floor under a wall) says nothing of the texel's light.
        float3 sky;
        bool inside;
        float3 sample = radiance(origin, d, counts, random, sky, inside);

        if (inside)
        {
            continue;
        }

        float l = luminance(sample);
        direct.w += 1.0;
        indirect += float4(sample, l * l);

        if (l > luminance(brightest.rgb))
        {
            brightest.rgb = sample;
        }

        if (s < counts.lit_samples)
        {
            direct.rgb += direct_light(origin, n, counts.lights);
            brightest.w += !counts.sun || sees_sun(origin, sample_point(s, 2u, seed)) ? 1.0 : 0.0;
            lit_samples += 1.0;
        }
    }

    g_rw_buffers[sums_buffer].Store4(address, asuint(indirect));
    g_rw_buffers[sums_buffer].Store4(address + 16u, asuint(direct));
    g_rw_buffers[sums_buffer].Store4(address + 32u, asuint(brightest));
    g_rw_buffers[sums_buffer].Store(address + 48u, asuint(lit_samples));
}

// --- Probes

// Mirrors ProbeSums in bake_gpu.c : 96 bytes.
static const uint PROBE_SIZE = 96u;       // 4 float4 : spherical harmonics of the light, and of the sky's share
static const uint PROBE_POSITION = 64u;   // where it's baked from, and its validity (0 : inside geometry)
static const uint PROBE_SUN = 80u;

// Whether a point is inside geometry (it sees the back of what's around), and the way out : past the nearest of
// those back faces.
bool buried(float3 p, float margin, out float nearest, out float3 exit)
{
    uint backfaces = 0u;
    nearest = FAR;
    exit = p;

    for (uint i = 0u; i < BURIED_RAYS; i++)
    {
        float3 d = sphere_direction(i, BURIED_RAYS, 0.0);
        Hit hit = closest_hit(p, d);

        if (hit.found && hit_see_through(hit) <= 0.0 && dot(hit_normal(hit), d) > 0.0)
        {
            backfaces++;

            if (hit.t < nearest)
            {
                nearest = hit.t;
                exit = p + d * (hit.t + margin);
            }
        }
    }

    return float(backfaces) >= float(BURIED_RAYS) * 0.15;
}

float4 sphere_basis(float3 d)
{
    return float4(0.282095, 0.488603 * d.y, 0.488603 * d.z, 0.488603 * d.x);
}

// Where each probe is baked from, and what reaches it straight from the lights.
[shader("compute")]
[numthreads(64, 1, 1)]
void lmPlaceProbesCs(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= item_count)
    {
        return;
    }

    uint item = first_item + id.x;
    float3 p = asfloat(g_buffers[items_buffer].Load3(item * 16u));
    float4 settings = asfloat(g_buffers[parameters_buffer].Load4(PARAMETERS_PROBES));
    Counts counts = load_counts();
    uint address = item * PROBE_SIZE;
    uint random = hash_u32(batch_first + item + 1u);

    float validity = 1.0;
    float distance;
    float3 exit;

    if (buried(p, settings.x, distance, exit))
    {
        float ignored;
        float3 unused_exit;

        if (distance > settings.y || buried(exit, 0.0, ignored, unused_exit))
        {
            g_rw_buffers[sums_buffer].Store4(address + PROBE_POSITION, uint4(0u, 0u, 0u, 0u)); // not valid
            return;
        }

        p = exit;
        validity = settings.z;
    }

    // The baked lights : radiance from one direction. bake_gpu.c weighs these sums as the mean of the rays'.
    float4 sums[4] = { float4(0.0, 0.0, 0.0, 0.0), float4(0.0, 0.0, 0.0, 0.0), float4(0.0, 0.0, 0.0, 0.0), float4(0.0, 0.0, 0.0, 0.0) };
    float weight = settings.w / (4.0 * PI);

    for (uint i = 0u; i < counts.lights; i++)
    {
        Light light = load_light(i);
        float3 irradiance, L;
        float light_distance;

        if (light.baked != 0u && light_unshadowed(light, p, irradiance, L, light_distance) && !occluded(p, L, light_distance - light.clearance))
        {
            float4 b = sphere_basis(L) * weight;

            for (uint k = 0u; k < 4u; k++)
            {
                sums[k].rgb += irradiance * b[k];
            }
        }
    }

    uint lit = 0u;

    for (uint s = 0u; s < SUN_SAMPLES && counts.sun; s++)
    {
        float u1 = (float(s) + random_float(random)) / float(SUN_SAMPLES);
        float u2 = random_float(random);
        lit += sees_sun(p, float2(u1, u2)) ? 1u : 0u;
    }

    for (uint k = 0u; k < 4u; k++)
    {
        g_rw_buffers[sums_buffer].Store4(address + k * 16u, asuint(sums[k]));
    }

    g_rw_buffers[sums_buffer].Store4(address + PROBE_POSITION, asuint(float4(p, validity)));
    g_rw_buffers[sums_buffer].Store(address + PROBE_SUN, asuint(counts.sun ? float(lit) / float(SUN_SAMPLES) : 1.0));
}

// What some of its rays find.
[shader("compute")]
[numthreads(64, 1, 1)]
void lmProbesCs(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= item_count)
    {
        return;
    }

    uint item = first_item + id.x;
    uint address = item * PROBE_SIZE;
    float4 place = asfloat(g_rw_buffers[sums_buffer].Load4(address + PROBE_POSITION));

    if (place.w <= 0.0)
    {
        return;
    }

    uint rays = uint(asfloat(g_buffers[parameters_buffer].Load(PARAMETERS_PROBES + 12u)));
    Counts counts = load_counts();
    uint seed = hash_u32(batch_first + item + 1u);
    float rotation = float(seed >> 8) * (1.0 / 16777216.0) * 2.0 * PI;
    float4 sums[4];

    for (uint k = 0u; k < 4u; k++)
    {
        sums[k] = asfloat(g_rw_buffers[sums_buffer].Load4(address + k * 16u));
    }

    for (uint s = first_sample; s < first_sample + sample_count; s++)
    {
        uint random = hash_u32(seed ^ hash_u32(s + 1u));
        float3 d = sphere_direction(s, rays, rotation);
        float3 sky;
        bool inside;
        float3 L = radiance(place.xyz, d, counts, random, sky, inside);
        float4 light = float4(L, luminance(sky));
        float4 b = sphere_basis(d);

        for (uint k = 0u; k < 4u; k++)
        {
            sums[k] += light * b[k];
        }
    }

    for (uint k = 0u; k < 4u; k++)
    {
        g_rw_buffers[sums_buffer].Store4(address + k * 16u, asuint(sums[k]));
    }
}
