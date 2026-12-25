// Baked lighting and visibility (bake.h) : a BVH over the static triangles, then path tracing, on every
// core, for the lightmaps' texels and the probes, and visibility rays for occlusion culling.

#include "bake/bake.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>

#include "renderer/render3d/half_float.h"
#include "debug.h"

#define PI_F 3.14159265f
#define LEAF_SIZE 4
#define SAH_BINS 16
#define DENOISE_PASSES 3
#define FIREFLY_LIMIT 8.0
#define FIXTURE_SIZE 0.3f // meters : a light shut in by geometry nearer than this is in its lamp
#define CHART_REACH 1.5f      // texels : how far from its triangles a chart's texels are baked, past the
                              // farthest that bilinear filtering reads (a diagonal, 1.41)
#define BRICK_PROBES 64       // 4 x 4 x 4
#define BRICK_CHILDREN 27     // 3 x 3 x 3
#define PROBE_BYTES 36        // 18 halves : light (12), the sky's share (4), validity, sun
#define PROBE_VALUES 17       // a probe's, validity aside : the first 16 of those, and the sun
#define PROBE_SUN 16
#define NO_BRICK 0xFFFFFFFFu
#define MAX_BRICKS 131072     // 288 MB of probes
#define BURIED_RAYS 64        // to tell whether a probe is inside geometry
#define VIRTUAL_OFFSET 0.35f  // finest spacings : how far a buried probe may be moved out to be baked
#define OFFSET_VALIDITY 0.05f // of those : they may have come out on the wrong side of a wall
#define DILATION_PASSES 4
#define DILATED_VALIDITY 0.002f
#define CULLING_RAYS 48
#define FILE_MAGIC "PIRBAKE3"
#define FILE_MAGIC_V2 "PIRBAKE2" // the probe volume : two densities, in another layout
#define FILE_MAGIC_V1 "PIRBAKE1" // one lightmap page per object, no sun visibility
#define MAX_PAGES 256
#define SUN_SAMPLES 16        // rays toward the sun's disk, per texel or probe

// --- Small vector helpers ------------------------------------------------------------------------

typedef struct
{
    float x, y, z;
} V3;

static V3 v3(float x, float y, float z) { V3 r = { x, y, z }; return r; }
static V3 add(V3 a, V3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static V3 sub(V3 a, V3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static V3 mul(V3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
static V3 hadamard(V3 a, V3 b) { return v3(a.x * b.x, a.y * b.y, a.z * b.z); }
static float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 cross(V3 a, V3 b) { return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static float length(V3 a) { return SDL_sqrtf(dot(a, a)); }
static V3 normalize(V3 a) { float l = length(a); return l > 1e-12f ? mul(a, 1.0f / l) : v3(0.0f, 1.0f, 0.0f); }
static float component(V3 a, int axis) { return axis == 0 ? a.x : axis == 1 ? a.y : a.z; }

static V3 transform_point(const float m[16], const float p[3])
{
    return v3(m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3],
        m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7],
        m[8] * p[0] + m[9] * p[1] + m[10] * p[2] + m[11]);
}

// PCG32 (O'Neill) : one per thread.
typedef struct
{
    uint64_t state;
} Random;

static uint32_t random_next(Random* r)
{
    uint64_t old = r->state;
    r->state = old * 6364136223846793005ull + 1442695040888963407ull;
    uint32_t shifted = (uint32_t)(((old >> 18u) ^ old) >> 27u);
    uint32_t rotation = (uint32_t)(old >> 59u);
    return (shifted >> rotation) | (shifted << ((32u - rotation) & 31u));
}

static float random_float(Random* r)
{
    return (float)(random_next(r) >> 8) * (1.0f / 16777216.0f);
}

static Random random_seed(uint64_t seed)
{
    Random r = { seed * 0x9E3779B97F4A7C15ull + 1 };
    random_next(&r);
    return r;
}

// An orthonormal basis around n (Duff et al.).
static void basis(V3 n, V3* t, V3* b)
{
    float sign = n.z >= 0.0f ? 1.0f : -1.0f;
    float a = -1.0f / (sign + n.z);
    float c = n.x * n.y * a;
    *t = v3(1.0f + sign * n.x * n.x * a, sign * c, -sign * n.x);
    *b = v3(c, sign + n.y * n.y * a, -n.y);
}

static V3 cosine_sample(V3 n, Random* r)
{
    float u1 = random_float(r);
    float u2 = random_float(r);
    float radius = SDL_sqrtf(u1);
    float phi = 2.0f * PI_F * u2;
    V3 t, b;
    basis(n, &t, &b);
    return normalize(add(add(mul(t, radius * SDL_cosf(phi)), mul(b, radius * SDL_sinf(phi))), mul(n, SDL_sqrtf(SDL_max(0.0f, 1.0f - u1)))));
}

// --- The scene's triangles and their BVH ---------------------------------------------------------

typedef struct
{
    V3 v0, e1, e2;
    V3 normal;          // geometric, unit, from the winding (outside)
    V3 albedo[3];
    V3 emissive;
    int object;
    int occludes;
} Triangle;

typedef struct
{
    float min[3];
    float max[3];
    int first;          // leaf : first triangle ; inner : left child (right = left + 1)
    int count;          // 0 : inner node
} Node;

typedef struct
{
    float t;
    float u, v;
    int triangle;
} Hit;

typedef struct
{
    Triangle* triangles;
    int triangle_count;
    Node* nodes;
    int node_count;
    BakeLight* lights;
    float* light_clearance; // per light, meters : what's this close to it doesn't shadow it (its own fixture)
    int light_count;
    const BakeLight* sun;   // the directional light whose static shadows are baked ; NULL : none
    BakeSettings settings;
} Scene;

static void triangle_bounds(const Triangle* t, float out_min[3], float out_max[3])
{
    V3 a = t->v0;
    V3 b = add(t->v0, t->e1);
    V3 c = add(t->v0, t->e2);

    for (int axis = 0; axis < 3; axis++)
    {
        float pa = component(a, axis), pb = component(b, axis), pc = component(c, axis);
        out_min[axis] = SDL_min(pa, SDL_min(pb, pc));
        out_max[axis] = SDL_max(pa, SDL_max(pb, pc));
    }
}

static float centroid(const Triangle* t, int axis)
{
    return component(t->v0, axis) + (component(t->e1, axis) + component(t->e2, axis)) / 3.0f;
}

static int build_node(Scene* scene, int node_index, int first, int count)
{
    Node* node = &scene->nodes[node_index];

    for (int axis = 0; axis < 3; axis++)
    {
        node->min[axis] = 1e30f;
        node->max[axis] = -1e30f;
    }

    float centroid_min[3] = { 1e30f, 1e30f, 1e30f };
    float centroid_max[3] = { -1e30f, -1e30f, -1e30f };

    for (int i = first; i < first + count; i++)
    {
        float lo[3], hi[3];
        triangle_bounds(&scene->triangles[i], lo, hi);

        for (int axis = 0; axis < 3; axis++)
        {
            node->min[axis] = SDL_min(node->min[axis], lo[axis]);
            node->max[axis] = SDL_max(node->max[axis], hi[axis]);
            float c = centroid(&scene->triangles[i], axis);
            centroid_min[axis] = SDL_min(centroid_min[axis], c);
            centroid_max[axis] = SDL_max(centroid_max[axis], c);
        }
    }

    if (count <= LEAF_SIZE)
    {
        node->first = first;
        node->count = count;
        return 1;
    }

    // Binned surface area heuristic (Wald) : the split, among 16 bins per axis, that minimizes the area of
    // each side times its triangles, the expected cost of tracing through it. A scene's large flat walls
    // and dense props are far better separated so than at the middle.
    int best_axis = -1;
    int best_bin = 0;
    float best_cost = 1e30f;

    for (int a = 0; a < 3; a++)
    {
        float extent = centroid_max[a] - centroid_min[a];

        if (extent <= 1e-9f)
        {
            continue;
        }

        float bin_min[SAH_BINS][3], bin_max[SAH_BINS][3];
        int bin_count[SAH_BINS] = { 0 };

        for (int b = 0; b < SAH_BINS; b++)
        {
            bin_min[b][0] = bin_min[b][1] = bin_min[b][2] = 1e30f;
            bin_max[b][0] = bin_max[b][1] = bin_max[b][2] = -1e30f;
        }

        for (int i = first; i < first + count; i++)
        {
            int b = SDL_min(SAH_BINS - 1, (int)((centroid(&scene->triangles[i], a) - centroid_min[a]) / extent * (float)SAH_BINS));
            float lo[3], hi[3];
            triangle_bounds(&scene->triangles[i], lo, hi);
            bin_count[b]++;

            for (int k = 0; k < 3; k++)
            {
                bin_min[b][k] = SDL_min(bin_min[b][k], lo[k]);
                bin_max[b][k] = SDL_max(bin_max[b][k], hi[k]);
            }
        }

        // Sweeps from the right, then from the left : the cost of a split after each bin.
        float right_area[SAH_BINS];
        int right_count[SAH_BINS];
        float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
        int n = 0;

        for (int b = SAH_BINS - 1; b > 0; b--)
        {
            for (int k = 0; k < 3; k++)
            {
                lo[k] = SDL_min(lo[k], bin_min[b][k]);
                hi[k] = SDL_max(hi[k], bin_max[b][k]);
            }

            n += bin_count[b];
            right_count[b - 1] = n;
            right_area[b - 1] = n > 0 ? (hi[0] - lo[0]) * (hi[1] - lo[1]) + (hi[1] - lo[1]) * (hi[2] - lo[2]) + (hi[2] - lo[2]) * (hi[0] - lo[0]) : 0.0f;
        }

        lo[0] = lo[1] = lo[2] = 1e30f;
        hi[0] = hi[1] = hi[2] = -1e30f;
        n = 0;

        for (int b = 0; b < SAH_BINS - 1; b++)
        {
            for (int k = 0; k < 3; k++)
            {
                lo[k] = SDL_min(lo[k], bin_min[b][k]);
                hi[k] = SDL_max(hi[k], bin_max[b][k]);
            }

            n += bin_count[b];

            if (n == 0 || right_count[b] == 0)
            {
                continue;
            }

            float left_area = (hi[0] - lo[0]) * (hi[1] - lo[1]) + (hi[1] - lo[1]) * (hi[2] - lo[2]) + (hi[2] - lo[2]) * (hi[0] - lo[0]);
            float cost = left_area * (float)n + right_area[b] * (float)right_count[b];

            if (cost < best_cost)
            {
                best_cost = cost;
                best_axis = a;
                best_bin = b;
            }
        }
    }

    int middle = first;

    if (best_axis >= 0)
    {
        float extent = centroid_max[best_axis] - centroid_min[best_axis];

        for (int i = first; i < first + count; i++)
        {
            int b = SDL_min(SAH_BINS - 1, (int)((centroid(&scene->triangles[i], best_axis) - centroid_min[best_axis]) / extent * (float)SAH_BINS));

            if (b <= best_bin)
            {
                Triangle swap = scene->triangles[i];
                scene->triangles[i] = scene->triangles[middle];
                scene->triangles[middle] = swap;
                middle++;
            }
        }
    }

    // Every centroid in one place : halves, whatever they are.
    if (middle == first || middle == first + count)
    {
        middle = first + count / 2;
    }

    int left = scene->node_count;
    scene->node_count += 2;
    node->first = left;
    node->count = 0;

    return build_node(scene, left, first, middle - first) && build_node(scene, left + 1, middle, first + count - middle);
}

static int ray_box(V3 origin, V3 inverse, const Node* node, float max_t, float* out_t)
{
    float t0 = 0.0f;
    float t1 = max_t;

    for (int axis = 0; axis < 3; axis++)
    {
        float o = component(origin, axis);
        float inv = component(inverse, axis);
        float a = (node->min[axis] - o) * inv;
        float b = (node->max[axis] - o) * inv;
        t0 = SDL_max(t0, SDL_min(a, b));
        t1 = SDL_min(t1, SDL_max(a, b));
    }

    *out_t = t0;
    return t0 <= t1;
}

// Möller-Trumbore, both sides.
static int ray_triangle(V3 origin, V3 direction, const Triangle* t, float max_t, Hit* hit)
{
    V3 p = cross(direction, t->e2);
    float det = dot(t->e1, p);

    if (SDL_fabsf(det) < 1e-12f)
    {
        return 0;
    }

    float inv = 1.0f / det;
    V3 s = sub(origin, t->v0);
    float u = dot(s, p) * inv;

    if (u < 0.0f || u > 1.0f)
    {
        return 0;
    }

    V3 q = cross(s, t->e1);
    float v = dot(direction, q) * inv;

    if (v < 0.0f || u + v > 1.0f)
    {
        return 0;
    }

    float distance = dot(t->e2, q) * inv;

    if (distance <= 1e-5f || distance >= max_t)
    {
        return 0;
    }

    hit->t = distance;
    hit->u = u;
    hit->v = v;
    return 1;
}

// The closest hit, or with `any`, whether something that occludes is closer than max_t.
static int trace(const Scene* scene, V3 origin, V3 direction, float max_t, int any, Hit* out_hit)
{
    if (scene->node_count == 0)
    {
        return 0;
    }

    V3 inverse = v3(1.0f / (SDL_fabsf(direction.x) > 1e-12f ? direction.x : 1e-12f),
        1.0f / (SDL_fabsf(direction.y) > 1e-12f ? direction.y : 1e-12f),
        1.0f / (SDL_fabsf(direction.z) > 1e-12f ? direction.z : 1e-12f));

    int stack[96];
    int top = 0;
    stack[top++] = 0;
    int found = 0;
    Hit best;
    best.t = max_t;
    best.triangle = -1;

    while (top > 0)
    {
        const Node* node = &scene->nodes[stack[--top]];
        float entry;

        if (!ray_box(origin, inverse, node, best.t, &entry))
        {
            continue;
        }

        if (node->count > 0)
        {
            for (int i = node->first; i < node->first + node->count; i++)
            {
                const Triangle* t = &scene->triangles[i];

                if (any && !t->occludes)
                {
                    continue;
                }

                Hit hit;

                if (ray_triangle(origin, direction, t, best.t, &hit))
                {
                    if (any)
                    {
                        return 1;
                    }

                    best = hit;
                    best.triangle = i;
                    found = 1;
                }
            }

            continue;
        }

        // The nearer child is visited first.
        float t_left, t_right;
        int left_hit = ray_box(origin, inverse, &scene->nodes[node->first], best.t, &t_left);
        int right_hit = ray_box(origin, inverse, &scene->nodes[node->first + 1], best.t, &t_right);

        if (top + 2 > (int)SDL_arraysize(stack))
        {
            continue;
        }

        if (left_hit && right_hit)
        {
            stack[top++] = t_left < t_right ? node->first + 1 : node->first;
            stack[top++] = t_left < t_right ? node->first : node->first + 1;
        }
        else if (left_hit)
        {
            stack[top++] = node->first;
        }
        else if (right_hit)
        {
            stack[top++] = node->first + 1;
        }
    }

    if (found && out_hit)
    {
        *out_hit = best;
    }

    return found;
}

// --- Lighting -----------------------------------------------------------------------------------

static V3 sky_radiance(const Scene* scene, V3 n)
{
    const float (*sh)[3] = scene->settings.sky_sh;
    float basis_values[9] = {
        0.282095f, 0.488603f * n.y, 0.488603f * n.z, 0.488603f * n.x,
        1.092548f * n.x * n.y, 1.092548f * n.y * n.z, 0.315392f * (3.0f * n.z * n.z - 1.0f),
        1.092548f * n.x * n.z, 0.546274f * (n.x * n.x - n.y * n.y)
    };

    float c[3] = { 0.0f, 0.0f, 0.0f };

    for (int i = 0; i < 9; i++)
    {
        for (int k = 0; k < 3; k++)
        {
            c[k] += sh[i][k] * basis_values[i];
        }
    }

    float s = scene->settings.sky_intensity;
    return v3(SDL_max(0.0f, c[0]) * s, SDL_max(0.0f, c[1]) * s, SDL_max(0.0f, c[2]) * s);
}

// A light's irradiance at p, at normal incidence, its direction L (toward it), and how far it is : what it
// would give if nothing were in the way.
static int light_unshadowed(const BakeLight* light, V3 p, V3* out_irradiance, V3* out_L, float* out_distance)
{
    V3 color = v3(light->color[0], light->color[1], light->color[2]);

    if (light->type == BAKE_LIGHT_DIRECTIONAL)
    {
        *out_irradiance = color;
        *out_L = normalize(mul(v3(light->direction[0], light->direction[1], light->direction[2]), -1.0f));
        *out_distance = 1e30f;
        return 1;
    }

    V3 to_light = sub(v3(light->position[0], light->position[1], light->position[2]), p);
    float d2 = dot(to_light, to_light);
    float range2 = light->range * light->range;

    if (d2 >= range2)
    {
        return 0;
    }

    float distance = SDL_sqrtf(d2);
    V3 L = mul(to_light, 1.0f / SDL_max(distance, 1e-4f));
    float window = 1.0f - (d2 * d2) / (range2 * range2);
    float attenuation = window * window / SDL_max(d2, 1e-4f);

    if (light->type == BAKE_LIGHT_SPOT)
    {
        float outer = SDL_clamp(light->spot_angle, 1.0f, 179.0f) * 0.5f * PI_F / 180.0f;
        float inner = outer * (1.0f - SDL_clamp(light->spot_softness, 0.0f, 1.0f));
        float cos_outer = SDL_cosf(outer);
        float cos_inner = SDL_max(SDL_cosf(inner), cos_outer + 1e-4f);
        V3 axis = normalize(v3(light->direction[0], light->direction[1], light->direction[2]));
        float cone = SDL_clamp((dot(mul(L, -1.0f), axis) - cos_outer) / (cos_inner - cos_outer), 0.0f, 1.0f);
        attenuation *= cone * cone;
    }

    if (attenuation <= 0.0f)
    {
        return 0;
    }

    *out_irradiance = mul(color, attenuation);
    *out_L = L;
    *out_distance = distance - 1e-3f;
    return 1;
}

// The same, shadowed.
static int light_at(const Scene* scene, const BakeLight* light, V3 p, V3* out_irradiance, V3* out_L)
{
    float distance;
    return light_unshadowed(light, p, out_irradiance, out_L, &distance) &&
        !trace(scene, p, *out_L, distance - scene->light_clearance[light - scene->lights], 1, NULL);
}

// Lights are often placed inside their lamp's model, whose glass (opaque, to the bake) would keep all of
// their light in : a light shut in all around isn't shadowed by what's that close. One merely near a wall
// still is.
static void find_fixtures(Scene* scene)
{
    Random random = random_seed(1);

    for (int i = 0; i < scene->light_count; i++)
    {
        const BakeLight* light = &scene->lights[i];
        scene->light_clearance[i] = 0.0f;

        if (light->type == BAKE_LIGHT_DIRECTIONAL)
        {
            continue;
        }

        V3 p = v3(light->position[0], light->position[1], light->position[2]);
        V3 axis = v3(light->direction[0], light->direction[1], light->direction[2]);
        int spot = light->type == BAKE_LIGHT_SPOT && dot(axis, axis) > 0.0f;
        int blocked = 0;

        for (int s = 0; s < 256; s++)
        {
            // Everywhere for a point light, ahead for a spot.
            V3 pole = spot ? normalize(axis) : v3(0.0f, s % 2 ? 1.0f : -1.0f, 0.0f);
            blocked += trace(scene, p, cosine_sample(pole, &random), FIXTURE_SIZE, 1, NULL);
        }

        if (blocked >= 243) // 95 %
        {
            scene->light_clearance[i] = FIXTURE_SIZE;
        }
    }
}

// Irradiance / PI from the lights, on a surface : all of them, or only the baked ones.
static V3 direct_light(const Scene* scene, V3 p, V3 n, int baked_only)
{
    V3 total = v3(0.0f, 0.0f, 0.0f);
    V3 origin = add(p, mul(n, 2e-3f));

    for (int i = 0; i < scene->light_count; i++)
    {
        const BakeLight* light = &scene->lights[i];
        V3 irradiance, L;

        if ((baked_only && !light->baked) || !light_at(scene, light, origin, &irradiance, &L))
        {
            continue;
        }

        float n_dot_l = dot(n, L);

        if (n_dot_l > 0.0f)
        {
            total = add(total, mul(irradiance, n_dot_l / PI_F));
        }
    }

    return total;
}

// Irradiance / PI from every light, estimated with one shadow ray : a light picked in proportion to what it
// would give unshadowed, its share divided by that chance. The same mean as direct_light(), which traces
// toward each light : what path vertices use, where a scene's dozens of lamps would cost dozens of rays.
static V3 sampled_direct_light(const Scene* scene, V3 p, V3 n, Random* random)
{
    float weights[64];
    float total = 0.0f;
    int count = SDL_min(scene->light_count, 64);

    for (int i = 0; i < count; i++)
    {
        V3 irradiance, L;
        float distance;
        weights[i] = 0.0f;

        // The inside of a light's own lamp, blinding from so near, is left out : a few rays finding it would
        // only be noise.
        if (light_unshadowed(&scene->lights[i], p, &irradiance, &L, &distance) && distance > scene->light_clearance[i])
        {
            weights[i] = SDL_max(dot(n, L), 0.0f) * (irradiance.x + irradiance.y + irradiance.z);
            total += weights[i];
        }
    }

    if (total <= 0.0f)
    {
        return v3(0.0f, 0.0f, 0.0f);
    }

    float pick = random_float(random) * total;
    int chosen = count - 1;

    for (int i = 0; i < count; i++)
    {
        if (pick < weights[i])
        {
            chosen = i;
            break;
        }

        pick -= weights[i];
    }

    while (weights[chosen] <= 0.0f && chosen > 0)
    {
        chosen--;
    }

    V3 irradiance, L;
    float distance;
    V3 origin = add(p, mul(n, 2e-3f));

    if (!light_unshadowed(&scene->lights[chosen], origin, &irradiance, &L, &distance) ||
        trace(scene, origin, L, distance - scene->light_clearance[chosen], 1, NULL))
    {
        return v3(0.0f, 0.0f, 0.0f);
    }

    return mul(irradiance, SDL_max(dot(n, L), 0.0f) / PI_F * total / weights[chosen]);
}

// The radiance coming back along a ray : the sky, or what a diffuse surface sends back, its own direct
// light and, with bounces left, one more sample of its indirect light. `sky` (may be NULL), zero before :
// how much of the sky's radiance comes back, along the same path.
static V3 radiance(const Scene* scene, V3 origin, V3 direction, int bounces, Random* random, V3* sky)
{
    Hit hit;

    if (!trace(scene, origin, direction, 1e30f, 0, &hit))
    {
        if (sky)
        {
            *sky = v3(1.0f, 1.0f, 1.0f);
        }

        return sky_radiance(scene, direction);
    }

    const Triangle* t = &scene->triangles[hit.triangle];
    V3 n = t->normal;

    if (dot(n, direction) > 0.0f)
    {
        return v3(0.0f, 0.0f, 0.0f);
    }

    float w = 1.0f - hit.u - hit.v;
    V3 albedo = add(add(mul(t->albedo[0], w), mul(t->albedo[1], hit.u)), mul(t->albedo[2], hit.v));
    V3 p = add(origin, mul(direction, hit.t));
    V3 light = scene->light_count <= 64 ? sampled_direct_light(scene, p, n, random) : direct_light(scene, p, n, 0);

    if (bounces > 0)
    {
        V3 next = cosine_sample(n, random);
        light = add(light, radiance(scene, add(p, mul(n, 2e-3f)), next, bounces - 1, random, sky));
    }

    if (sky)
    {
        *sky = hadamard(albedo, *sky);
    }

    return add(t->emissive, hadamard(albedo, light));
}

// --- Parallel work ------------------------------------------------------------------------------

typedef void (*WorkFunction)(void* context, int index, Random* random);

typedef struct
{
    WorkFunction function;
    void* context;
    int count;
    SDL_AtomicInt next;
    SDL_AtomicInt done;
    const SDL_AtomicInt* cancel;
} Work;

static int SDLCALL worker(void* data)
{
    Work* work = (Work*)data;
    Random random = random_seed((uint64_t)(uintptr_t)SDL_GetCurrentThreadID());

    for (;;)
    {
        if (SDL_GetAtomicInt((SDL_AtomicInt*)work->cancel))
        {
            break;
        }

        int index = SDL_AddAtomicInt(&work->next, 1);

        if (index >= work->count)
        {
            break;
        }

        random.state ^= (uint64_t)index * 0x9E3779B97F4A7C15ull;
        work->function(work->context, index, &random);
        SDL_AddAtomicInt(&work->done, 1);
    }

    return 0;
}

// --- Jobs -----------------------------------------------------------------------------------------

typedef struct
{
    int page;
    int x, y;
    float position[3];
    float normal[3];     // shading : interpolated from the vertices
    float face[3];       // the triangle's own
    float size;          // meters
} Texel;

// The probe volume while it's built (see "The probe volume").
typedef struct
{
    int origin[3];       // finest spacings
    int level;           // 0 : the finest
    uint32_t block;      // its children, NO_BRICK : none
} ProbeBrick;

typedef struct
{
    int position[3];     // finest spacings
    int level;           // of the coarsest leaf brick touching it
    int base[3];         // the corner of that brick's interval around it
    int hanging;         // that brick has no probe there : interpolated, not baked
    float validity;
    float values[PROBE_VALUES];
} ProbeNode;

// A BakeVolume, ready for the tests : its levels count from the finest density in use.
typedef struct
{
    int automatic;       // sized by the scene : a finest spacing is added around it
    V3 center;
    V3 axes[3];
    float extents[3];    // half sizes
    int min_level;
    int max_level;
} ProbeVolume;

typedef struct
{
    float origin[3];
    float spacing;       // the finest probes'
    int levels;
    int cells[3];        // root bricks
    const ProbeVolume* volumes; // the job's, the ones that win first
    int volume_count;
    uint32_t* roots;     // the root cells' bricks, NO_BRICK : outside the volumes
    ProbeBrick* bricks;
    int brick_count;
    int brick_capacity;
    uint32_t* blocks;    // BRICK_CHILDREN bricks each, NO_BRICK : not subdivided there
    int block_count;
    int block_capacity;
    ProbeNode* nodes;    // the distinct probe positions
    int node_count;
    int* map;            // position -> node, open addressing, -1 : empty
    uint32_t map_mask;
    int* to_bake;        // nodes
    int bake_count;
} ProbeTree;

typedef struct
{
    uint32_t key;
    int vertex_count;
    int* part_pages;    // per part : its page, -1 for none
    int part_count;
    float* uvs;         // vertex_count * 2 ; NULL : no lightmap at all
} ObjectEntry;

struct BakeResult
{
    int page_size;
    int page_count;
    uint16_t* pages;    // page_count * page_size^2 * 4 halves

    ObjectEntry* objects;
    int object_count;

    int has_sun;              // the sun's static shadows : the pages' alpha, and the probes'
    float sun_direction[3];   // toward the sun, as it was baked

    int has_probes;
    BakeProbeVolume probes;
    uint8_t* probe_data;
    int probes_cover;         // bake_probes_cover_scene()

    int has_culling;
    float culling_origin[3];
    float culling_cell;
    int culling_cells[3];
    int culling_objects;      // bits per cell, in the objects' order
    uint8_t* culling_bits;    // per cell : (culling_objects + 7) / 8 bytes

    BakeReflectionProbe* reflection_probes; // their pixels owned
    int reflection_probe_count;
};

struct BakeJob
{
    Scene scene;
    BakeMesh* meshes;   // copies
    int mesh_count;
    SDL_Thread* thread;
    SDL_AtomicInt cancel;
    SDL_AtomicInt finished;
    const char* volatile stage;
    Work* volatile work;  // the current parallel stage, for the progress
    float stage_base;
    float stage_span;
    BakeResult* result;

    Texel* texels;
    int texel_count;
    float* direct;        // per texel : rgb, the baked lights' own light
    float* indirect;      // per texel : rgb, and the variance of its luminance : what's denoised
    float* denoised;      // the same, being written
    int* texel_map;       // a page's texel -> its index, -1 : none
    int denoise_step;     // texels between the filter's taps
    int texel_capacity;
    BakeVolume* volumes;  // copies ; none : the whole scene
    int volume_count;
    ProbeVolume* probe_volumes; // the same, ready for the tree
    ProbeTree tree;
    float* culling_objects_bounds; // 6 per mesh
};

static void run_parallel(BakeJob* job, WorkFunction function, void* context, int count, const char* stage, float base, float span)
{
    Work work;
    SDL_zero(work);
    work.function = function;
    work.context = context;
    work.count = count;
    work.cancel = &job->cancel;

    job->stage = stage;
    job->stage_base = base;
    job->stage_span = span;
    job->work = &work;

    int thread_count = SDL_clamp(SDL_GetNumLogicalCPUCores() - 1, 1, 64);
    SDL_Thread* threads[64];

    for (int i = 0; i < thread_count; i++)
    {
        threads[i] = SDL_CreateThread(worker, "bake", &work);
    }

    for (int i = 0; i < thread_count; i++)
    {
        if (threads[i])
        {
            SDL_WaitThread(threads[i], NULL);
        }
        else
        {
            worker(&work); // no thread : this one does it
        }
    }

    job->work = NULL;
}

// --- Lightmaps : charts, packing, texels -----------------------------------------------------------

typedef struct
{
    int mesh;
    int part;
    int chart;
    V3 origin, u, v;     // the chart's plane
    float min[2], max[2]; // in meters, on that plane
    float density;       // texels per meter, this chart's
    int width, height;   // texels ; 1 : narrower than a texel that way, all of it read at the texel's center
    int page, x, y;      // placement
    int* triangles;      // first indices of its triangles in the mesh's index array
    int triangle_count;
    int triangle_capacity;
} Chart;

typedef struct
{
    int page;
    int x, y;            // the next free spot on the current shelf
    int height;          // the current shelf's
} Shelf;

// No padding around the charts : their UVs run from the center of their first texel to (at most) that of
// their last, so filtering never reads outside them. A chart narrower than a texel one way is one texel
// that way, read at its center (a strip, or a dot) : such detail is most of a large modelled scene, and a
// padded texel or two of it would cost ten times as much.
static void chart_size(Chart* chart, float density, int page)
{
    float extent = SDL_max(chart->max[0] - chart->min[0], chart->max[1] - chart->min[1]);
    chart->density = density;

    // A face bigger than a page is baked coarser.
    if (extent * chart->density > (float)(page - 2))
    {
        chart->density = (float)(page - 2) / SDL_max(extent, 1e-6f);
    }

    float size[2] = { (chart->max[0] - chart->min[0]) * chart->density, (chart->max[1] - chart->min[1]) * chart->density };
    chart->width = size[0] < 1.0f ? 1 : (int)SDL_ceilf(size[0]) + 1;
    chart->height = size[1] < 1.0f ? 1 : (int)SDL_ceilf(size[1]) + 1;
}

// A point of the chart's plane, in texels from its corner : one texel wide axes keep everything at its center.
static void chart_texel(const Chart* chart, const float q[2], float out[2])
{
    out[0] = chart->width == 1 ? 0.5f : (q[0] - chart->min[0]) * chart->density + 0.5f;
    out[1] = chart->height == 1 ? 0.5f : (q[1] - chart->min[1]) * chart->density + 0.5f;
}

// Places the charts on the shelves of the current page ; 0 if they don't all fit.
static int pack_charts(Chart** charts, int count, int page, Shelf* shelf)
{
    for (int c = 0; c < count; c++)
    {
        Chart* chart = charts[c];

        if (shelf->x + chart->width > page)
        {
            shelf->x = 0;
            shelf->y += shelf->height;
            shelf->height = 0;
        }

        if (shelf->y + chart->height > page)
        {
            return 0;
        }

        chart->page = shelf->page;
        chart->x = shelf->x;
        chart->y = shelf->y;
        shelf->x += chart->width;
        shelf->height = SDL_max(shelf->height, chart->height);
    }

    return 1;
}

static int compare_charts(const void* a, const void* b)
{
    const Chart* ca = *(const Chart* const*)a;
    const Chart* cb = *(const Chart* const*)b;
    return cb->height != ca->height ? cb->height - ca->height : cb->width - ca->width;
}

static V3 mesh_position(const BakeMesh* mesh, uint32_t index)
{
    const MeshVertex* vertex = &mesh->vertices[index];
    const float p[3] = { vertex->x, vertex->y, vertex->z };
    return transform_point(mesh->model, p);
}

// The vertex's normal in world space (the model matrix's rotation and scale : close enough for the
// uniform scales of level geometry).
static V3 mesh_normal(const BakeMesh* mesh, uint32_t index)
{
    const MeshVertex* vertex = &mesh->vertices[index];
    const float* m = mesh->model;
    return v3(m[0] * vertex->nx + m[1] * vertex->ny + m[2] * vertex->nz,
        m[4] * vertex->nx + m[5] * vertex->ny + m[6] * vertex->nz,
        m[8] * vertex->nx + m[9] * vertex->ny + m[10] * vertex->nz);
}

static void project(const Chart* chart, V3 p, float out[2])
{
    V3 d = sub(p, chart->origin);
    out[0] = dot(d, chart->u);
    out[1] = dot(d, chart->v);
}

// The closest point of a 2D triangle to q, as barycentrics.
static float closest_barycentrics(const float a[2], const float b[2], const float c[2], const float q[2], float out[3])
{
    float best = 1e30f;
    float area = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);

    if (SDL_fabsf(area) > 1e-12f)
    {
        float l1 = ((q[0] - a[0]) * (c[1] - a[1]) - (q[1] - a[1]) * (c[0] - a[0])) / area;
        float l2 = ((b[0] - a[0]) * (q[1] - a[1]) - (b[1] - a[1]) * (q[0] - a[0])) / area;

        if (l1 >= 0.0f && l2 >= 0.0f && l1 + l2 <= 1.0f)
        {
            out[0] = 1.0f - l1 - l2;
            out[1] = l1;
            out[2] = l2;
            return 0.0f;
        }
    }

    // Outside : the closest point of its three edges.
    const float* corners[3] = { a, b, c };

    for (int e = 0; e < 3; e++)
    {
        const float* p0 = corners[e];
        const float* p1 = corners[(e + 1) % 3];
        float dx = p1[0] - p0[0], dy = p1[1] - p0[1];
        float l2 = dx * dx + dy * dy;
        float t = l2 > 1e-12f ? SDL_clamp(((q[0] - p0[0]) * dx + (q[1] - p0[1]) * dy) / l2, 0.0f, 1.0f) : 0.0f;
        float px = p0[0] + dx * t - q[0], py = p0[1] + dy * t - q[1];
        float d2 = px * px + py * py;

        if (d2 < best)
        {
            best = d2;
            out[0] = out[1] = out[2] = 0.0f;
            out[e] = 1.0f - t;
            out[(e + 1) % 3] = t;
        }
    }

    return SDL_sqrtf(best);
}

// A mesh's parts : its own, or the whole mesh as one.
static int mesh_parts(const BakeMesh* mesh, BakePart* whole, const BakePart** out_parts)
{
    if (mesh->parts && mesh->part_count > 0)
    {
        *out_parts = mesh->parts;
        return mesh->part_count;
    }

    whole->first_index = 0;
    whole->index_count = mesh->index_count;
    whole->lightmapped = 1;
    whole->occludes = mesh->occludes;
    *out_parts = whole;
    return 1;
}

// Where a chart's texels sample the surface : the closest point of its triangles to each texel's center.
static void add_chart_texels(BakeJob* job, const Chart* chart, float* best, Texel* found)
{
    const BakeMesh* mesh = &job->meshes[chart->mesh];
    int count = chart->width * chart->height;
    float reach = CHART_REACH / chart->density;

    for (int i = 0; i < count; i++)
    {
        best[i] = 1e30f;
    }

    for (int t = 0; t < chart->triangle_count; t++)
    {
        const uint32_t* ix = &mesh->indices[chart->triangles[t]];
        V3 p[3] = { mesh_position(mesh, ix[0]), mesh_position(mesh, ix[1]), mesh_position(mesh, ix[2]) };
        V3 n[3] = { mesh_normal(mesh, ix[0]), mesh_normal(mesh, ix[1]), mesh_normal(mesh, ix[2]) };
        V3 face = cross(sub(p[1], p[0]), sub(p[2], p[0]));
        float area = length(face);

        if (area < 1e-12f)
        {
            continue;
        }

        face = mul(face, 1.0f / area);

        float a[2], b[2], c[2];
        project(chart, p[0], a);
        project(chart, p[1], b);
        project(chart, p[2], c);

        // The texels around the triangle, within reach : texel x's center is min + x / density on that
        // plane, or the middle of a one texel wide axis.
        float lo[2] = { SDL_min(a[0], SDL_min(b[0], c[0])), SDL_min(a[1], SDL_min(b[1], c[1])) };
        float hi[2] = { SDL_max(a[0], SDL_max(b[0], c[0])), SDL_max(a[1], SDL_max(b[1], c[1])) };
        int x0 = SDL_max(0, (int)SDL_floorf((lo[0] - chart->min[0]) * chart->density - CHART_REACH));
        int y0 = SDL_max(0, (int)SDL_floorf((lo[1] - chart->min[1]) * chart->density - CHART_REACH));
        int x1 = SDL_min(chart->width - 1, (int)SDL_ceilf((hi[0] - chart->min[0]) * chart->density + CHART_REACH));
        int y1 = SDL_min(chart->height - 1, (int)SDL_ceilf((hi[1] - chart->min[1]) * chart->density + CHART_REACH));

        for (int y = y0; y <= y1; y++)
        {
            for (int x = x0; x <= x1; x++)
            {
                float q[2] = {
                    chart->width == 1 ? (chart->min[0] + chart->max[0]) * 0.5f : chart->min[0] + (float)x / chart->density,
                    chart->height == 1 ? (chart->min[1] + chart->max[1]) * 0.5f : chart->min[1] + (float)y / chart->density
                };

                float l[3];
                float d = closest_barycentrics(a, b, c, q, l);
                int i = y * chart->width + x;

                // A one texel wide axis : every triangle is within reach across it, the closest wins.
                if (d >= best[i] || (d > reach && chart->width > 1 && chart->height > 1))
                {
                    continue;
                }

                best[i] = d;
                V3 position = add(add(mul(p[0], l[0]), mul(p[1], l[1])), mul(p[2], l[2]));
                V3 normal = add(add(mul(n[0], l[0]), mul(n[1], l[1])), mul(n[2], l[2]));
                normal = dot(normal, normal) > 1e-12f ? normalize(normal) : face;

                // Shading normals turned away from the face (smoothed over a sharp edge) would sample inside.
                if (dot(normal, face) < 0.2f)
                {
                    normal = face;
                }

                Texel* texel = &found[i];
                texel->position[0] = position.x;
                texel->position[1] = position.y;
                texel->position[2] = position.z;
                texel->normal[0] = normal.x;
                texel->normal[1] = normal.y;
                texel->normal[2] = normal.z;
                texel->face[0] = face.x;
                texel->face[1] = face.y;
                texel->face[2] = face.z;
            }
        }
    }

    for (int i = 0; i < count; i++)
    {
        if (best[i] >= 1e30f)
        {
            continue;
        }

        if (job->texel_count == job->texel_capacity)
        {
            job->texel_capacity = SDL_max(4096, job->texel_capacity * 2);
            job->texels = SDL_realloc(job->texels, sizeof(Texel) * (size_t)job->texel_capacity);
        }

        Texel* texel = &job->texels[job->texel_count++];
        *texel = found[i];
        texel->page = chart->page;
        texel->size = 1.0f / chart->density;
        texel->x = chart->x + i % chart->width;
        texel->y = chart->y + i / chart->width;
    }
}

static int build_lightmaps(BakeJob* job)
{
    const BakeSettings* settings = &job->scene.settings;
    int page = settings->page_size;
    int chart_capacity = 0;
    int chart_count = 0;
    Chart* charts = NULL;
    BakeResult* result = job->result;

    // The charts : their triangles, gathered by the chart of their first vertex, part by part (a part's
    // charts all land on one page : it's drawn with one texture).
    for (int m = 0; m < job->mesh_count; m++)
    {
        const BakeMesh* mesh = &job->meshes[m];
        BakePart whole;
        const BakePart* parts = NULL;
        int part_count = mesh_parts(mesh, &whole, &parts);
        ObjectEntry* entry = &result->objects[m];

        entry->part_count = part_count;
        entry->part_pages = SDL_malloc(sizeof(int) * (size_t)part_count);

        for (int p = 0; p < part_count; p++)
        {
            entry->part_pages[p] = -1;
        }

        if (!mesh->vertex_charts)
        {
            continue;
        }

        // Chart ids → charts, for this mesh : open addressing, twice as large as its triangles.
        int table_size = 16;

        while (table_size < mesh->index_count / 3 * 2)
        {
            table_size *= 2;
        }

        int* table = SDL_malloc(sizeof(int) * (size_t)table_size);

        for (int p = 0; p < part_count; p++)
        {
            const BakePart* part = &parts[p];

            if (!part->lightmapped)
            {
                continue;
            }

            SDL_memset(table, 0xFF, sizeof(int) * (size_t)table_size);

            for (int i = part->first_index; i + 2 < part->first_index + part->index_count; i += 3)
            {
                int id = mesh->vertex_charts[mesh->indices[i]];
                uint32_t slot = ((uint32_t)id * 2654435761u) & (uint32_t)(table_size - 1);

                while (table[slot] >= 0 && charts[table[slot]].chart != id)
                {
                    slot = (slot + 1) & (uint32_t)(table_size - 1);
                }

                if (table[slot] < 0)
                {
                    if (chart_count == chart_capacity)
                    {
                        chart_capacity = SDL_max(1024, chart_capacity * 2);
                        charts = SDL_realloc(charts, sizeof(Chart) * (size_t)chart_capacity);
                    }

                    table[slot] = chart_count;
                    Chart* added = &charts[chart_count++];
                    SDL_zerop(added);
                    added->mesh = m;
                    added->part = p;
                    added->chart = id;
                }

                Chart* chart = &charts[table[slot]];

                if (chart->triangle_count == chart->triangle_capacity)
                {
                    chart->triangle_capacity = SDL_max(4, chart->triangle_capacity * 2);
                    chart->triangles = SDL_realloc(chart->triangles, sizeof(int) * (size_t)chart->triangle_capacity);
                }

                chart->triangles[chart->triangle_count++] = i;
            }
        }

        SDL_free(table);
    }

    // Each chart's plane and size.
    for (int c = 0; c < chart_count; c++)
    {
        Chart* chart = &charts[c];
        const BakeMesh* mesh = &job->meshes[chart->mesh];
        V3 normal = v3(0.0f, 0.0f, 0.0f);

        for (int t = 0; t < chart->triangle_count; t++)
        {
            const uint32_t* ix = &mesh->indices[chart->triangles[t]];
            V3 a = mesh_position(mesh, ix[0]), b = mesh_position(mesh, ix[1]), cc = mesh_position(mesh, ix[2]);
            normal = add(normal, cross(sub(b, a), sub(cc, a)));
        }

        normal = normalize(normal);
        basis(normal, &chart->u, &chart->v);
        chart->origin = mesh_position(mesh, mesh->indices[chart->triangles[0]]);

        // Turned along its principal axis : a strip running diagonally would otherwise take a page's worth
        // of empty rectangle.
        double sum[2] = { 0.0, 0.0 };
        double moments[3] = { 0.0, 0.0, 0.0 };
        int corners = chart->triangle_count * 3;

        for (int t = 0; t < chart->triangle_count; t++)
        {
            for (int k = 0; k < 3; k++)
            {
                float q[2];
                project(chart, mesh_position(mesh, mesh->indices[chart->triangles[t] + k]), q);
                sum[0] += q[0];
                sum[1] += q[1];
                moments[0] += (double)q[0] * q[0];
                moments[1] += (double)q[0] * q[1];
                moments[2] += (double)q[1] * q[1];
            }
        }

        double mean[2] = { sum[0] / corners, sum[1] / corners };
        double cxx = moments[0] / corners - mean[0] * mean[0];
        double cxy = moments[1] / corners - mean[0] * mean[1];
        double cyy = moments[2] / corners - mean[1] * mean[1];
        float angle = 0.5f * (float)SDL_atan2(2.0 * cxy, cxx - cyy);
        V3 u = add(mul(chart->u, SDL_cosf(angle)), mul(chart->v, SDL_sinf(angle)));
        chart->v = normalize(cross(normal, u));
        chart->u = normalize(u);
        chart->min[0] = chart->min[1] = 1e30f;
        chart->max[0] = chart->max[1] = -1e30f;

        for (int t = 0; t < chart->triangle_count; t++)
        {
            for (int k = 0; k < 3; k++)
            {
                float q[2];
                project(chart, mesh_position(mesh, mesh->indices[chart->triangles[t] + k]), q);

                for (int a = 0; a < 2; a++)
                {
                    chart->min[a] = SDL_min(chart->min[a], q[a]);
                    chart->max[a] = SDL_max(chart->max[a], q[a]);
                }
            }
        }

        chart_size(chart, settings->texels_per_meter, page);
    }

    // Packing. A part's charts all land on one page (it's drawn with one texture) : parts are gathered onto
    // pages, then each page's charts are shelf-packed together, tallest first. Packed part by part, every
    // part would leave a half-empty shelf behind it.
    int group_count = 0;
    int* group_first = SDL_malloc(sizeof(int) * (size_t)(chart_count + 1));

    for (int c = 0; c < chart_count; c++)
    {
        if (c == 0 || charts[c].mesh != charts[c - 1].mesh || charts[c].part != charts[c - 1].part)
        {
            group_first[group_count++] = c;
        }
    }

    group_first[group_count] = chart_count;

    Chart** order = SDL_malloc(sizeof(Chart*) * (size_t)SDL_max(1, chart_count));
    double* group_area = SDL_malloc(sizeof(double) * (size_t)SDL_max(1, group_count));

    // A part too large for a page of its own is baked coarser until it fits ; too detailed to fit even then,
    // it's left to the probes.
    for (int g = 0; g < group_count && !SDL_GetAtomicInt(&job->cancel); g++)
    {
        int first = group_first[g];
        int count = group_first[g + 1] - first;
        float density = settings->texels_per_meter;
        int packed = 0;

        for (int attempt = 0; attempt < 40 && !packed; attempt++)
        {
            for (int c = 0; c < count; c++)
            {
                order[c] = &charts[first + c];
            }

            qsort(order, (size_t)count, sizeof(Chart*), compare_charts);
            Shelf trial = { 0, 0, 0, 0 };
            packed = pack_charts(order, count, page, &trial);

            if (!packed)
            {
                density *= 0.8f;

                for (int c = 0; c < count; c++)
                {
                    chart_size(&charts[first + c], density, page);
                }
            }
        }

        group_area[g] = 0.0;

        for (int c = first; c < first + count; c++)
        {
            charts[c].page = packed ? 0 : -1;
            group_area[g] += packed ? (double)charts[c].width * (double)charts[c].height : 0.0;
        }
    }

    int page_count = 0;
    int next = 0;

    while (next < group_count && !SDL_GetAtomicInt(&job->cancel))
    {
        if (group_area[next] <= 0.0)
        {
            next++;
            continue;
        }

        // As many parts as their area says should fit, then fewer until they really do.
        int start = next;
        int end = next;
        double area = 0.0;

        while (end < group_count && (end == start || area + group_area[end] <= 0.85 * (double)page * (double)page))
        {
            area += group_area[end];
            end++;
        }

        for (;;)
        {
            int count = 0;

            for (int g = start; g < end; g++)
            {
                for (int c = group_first[g]; c < group_first[g + 1]; c++)
                {
                    if (charts[c].page >= 0)
                    {
                        order[count++] = &charts[c];
                    }
                }
            }

            qsort(order, (size_t)count, sizeof(Chart*), compare_charts);
            Shelf shelf = { page_count, 0, 0, 0 };

            if (pack_charts(order, count, page, &shelf) || end == start + 1)
            {
                break;
            }

            end = SDL_max(start + 1, end - SDL_max(1, (end - start) / 8));
        }

        for (int g = start; g < end; g++)
        {
            if (group_area[g] > 0.0)
            {
                result->objects[charts[group_first[g]].mesh].part_pages[charts[group_first[g]].part] = page_count;
            }
        }

        page_count++;
        next = end;
    }

    SDL_free(order);
    SDL_free(group_area);
    SDL_free(group_first);

    if (page_count > MAX_PAGES)
    {
        printf("The lightmaps need %d pages of %d x %d, more than %d : lower the texels per meter.\n", page_count, page, page, MAX_PAGES);
        page_count = 0;
        chart_count = 0;
    }

    result->page_size = page;
    result->page_count = page_count;
    result->pages = SDL_calloc((size_t)SDL_max(1, page_count) * (size_t)page * (size_t)page * 4, sizeof(uint16_t));

    // Each vertex's UV in its page.
    for (int m = 0; m < job->mesh_count; m++)
    {
        const BakeMesh* mesh = &job->meshes[m];
        ObjectEntry* entry = &result->objects[m];

        for (int p = 0; p < entry->part_count && page_count > 0; p++)
        {
            if (entry->part_pages[p] >= 0 && !entry->uvs)
            {
                entry->uvs = SDL_calloc((size_t)mesh->vertex_count * 2, sizeof(float));
            }
        }

        if (page_count == 0)
        {
            for (int p = 0; p < entry->part_count; p++)
            {
                entry->part_pages[p] = -1;
            }
        }
    }

    for (int c = 0; c < chart_count; c++)
    {
        const Chart* chart = &charts[c];
        const BakeMesh* mesh = &job->meshes[chart->mesh];
        ObjectEntry* entry = &result->objects[chart->mesh];

        if (chart->page < 0)
        {
            continue;
        }

        for (int t = 0; t < chart->triangle_count; t++)
        {
            for (int k = 0; k < 3; k++)
            {
                uint32_t index = mesh->indices[chart->triangles[t] + k];

                float q[2], texel[2];
                project(chart, mesh_position(mesh, index), q);
                chart_texel(chart, q, texel);
                entry->uvs[index * 2 + 0] = ((float)chart->x + texel[0]) / (float)page;
                entry->uvs[index * 2 + 1] = ((float)chart->y + texel[1]) / (float)page;
            }
        }
    }

    // The texels : each one's closest point on its chart (within reach, so that filtering at the edges reads
    // the chart's own light).
    int largest = 1;

    for (int c = 0; c < chart_count; c++)
    {
        largest = SDL_max(largest, charts[c].width * charts[c].height);
    }

    float* best = SDL_malloc(sizeof(float) * (size_t)largest);
    Texel* found = SDL_malloc(sizeof(Texel) * (size_t)largest);

    for (int c = 0; c < chart_count && !SDL_GetAtomicInt(&job->cancel); c++)
    {
        if (charts[c].page >= 0)
        {
            add_chart_texels(job, &charts[c], best, found);
        }
    }

    SDL_free(best);
    SDL_free(found);

    for (int c = 0; c < chart_count; c++)
    {
        SDL_free(charts[c].triangles);
    }

    SDL_free(charts);

    return !SDL_GetAtomicInt(&job->cancel);
}

// What fraction of the sun's disk a point sees, past the static geometry : its baked shadows.
static float sun_visibility(const Scene* scene, V3 origin, int samples, Random* random)
{
    const BakeLight* sun = scene->sun;
    V3 L = normalize(mul(v3(sun->direction[0], sun->direction[1], sun->direction[2]), -1.0f));
    V3 t, b;
    basis(L, &t, &b);
    float radius = SDL_tanf(SDL_max(sun->angular_radius, 0.0f));
    int lit = 0;

    for (int s = 0; s < samples; s++)
    {
        // A uniform point of the disk.
        float r = radius * SDL_sqrtf(((float)s + random_float(random)) / (float)samples);
        float phi = 2.0f * PI_F * random_float(random);
        V3 d = normalize(add(L, add(mul(t, r * SDL_cosf(phi)), mul(b, r * SDL_sinf(phi)))));
        lit += !trace(scene, origin, d, 1e30f, 1, NULL);
    }

    return (float)lit / (float)samples;
}

static float luminance(float r, float g, float b)
{
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

// A texel's RGBA16F in its page.
static uint16_t* texel_pixel(const BakeJob* job, const Texel* texel)
{
    size_t size = (size_t)job->result->page_size;
    return &job->result->pages[(((size_t)texel->page * size + (size_t)texel->y) * size + (size_t)texel->x) * 4];
}

static void bake_texel(void* context, int index, Random* random)
{
    BakeJob* job = (BakeJob*)context;
    const Scene* scene = &job->scene;
    const Texel* texel = &job->texels[index];
    V3 p = v3(texel->position[0], texel->position[1], texel->position[2]);
    V3 n = v3(texel->normal[0], texel->normal[1], texel->normal[2]);
    V3 face = v3(texel->face[0], texel->face[1], texel->face[2]);
    V3 origin = add(p, mul(face, 2e-3f));

    // Irradiance / PI : the baked lights' direct light, then the mean radiance of cosine-distributed
    // rays (whose pdf, cos / PI, makes their mean exactly irradiance / PI).
    V3 sum = v3(0.0f, 0.0f, 0.0f);
    double luminance_sum = 0.0;
    double squares_sum = 0.0;
    V3 brightest = v3(0.0f, 0.0f, 0.0f);
    float brightest_luminance = 0.0f;
    int samples = scene->settings.samples;

    for (int s = 0; s < samples; s++)
    {
        V3 d = cosine_sample(n, random);

        // Rays from a smoothed normal may dive under the face : skip into the face's hemisphere.
        if (dot(d, face) <= 0.0f)
        {
            d = cosine_sample(face, random);
        }

        V3 sample = radiance(scene, origin, d, scene->settings.bounces - 1, random, NULL);
        float l = luminance(sample.x, sample.y, sample.z);
        sum = add(sum, sample);
        luminance_sum += l;
        squares_sum += (double)l * l;

        if (l > brightest_luminance)
        {
            brightest = sample;
            brightest_luminance = l;
        }
    }

    // A firefly : one ray that found something so bright (a wall right by a lamp) that it alone makes most of
    // the texel's light. Counted as FIREFLY_LIMIT times the others' mean, or a chart of a texel or two, which
    // has nothing to be denoised with, would glow.
    double others = samples > 1 ? (luminance_sum - brightest_luminance) / (samples - 1) : 0.0;

    if (samples > 1 && brightest_luminance > luminance_sum * 0.5 && brightest_luminance > others * FIREFLY_LIMIT)
    {
        float kept = (float)(others * FIREFLY_LIMIT) / brightest_luminance;
        sum = add(sum, mul(brightest, kept - 1.0f));
        luminance_sum += (kept - 1.0f) * brightest_luminance;
        squares_sum += ((double)kept * kept - 1.0) * brightest_luminance * brightest_luminance;
    }

    V3 direct = direct_light(scene, p, n, 1);
    float* out_direct = &job->direct[(size_t)index * 3];
    out_direct[0] = direct.x;
    out_direct[1] = direct.y;
    out_direct[2] = direct.z;

    double mean = luminance_sum / samples;
    float* indirect = &job->indirect[(size_t)index * 4];
    indirect[0] = sum.x / (float)samples;
    indirect[1] = sum.y / (float)samples;
    indirect[2] = sum.z / (float)samples;
    indirect[3] = (float)(SDL_max(0.0, squares_sum / samples - mean * mean) / samples);

    // Alpha : the sun's static shadows, when they're baked (otherwise lit).
    float visibility = scene->sun ? sun_visibility(scene, origin, SUN_SAMPLES, random) : 1.0f;

    texel_pixel(job, texel)[3] = float_to_half(visibility);
}

// Denoising : an edge-avoiding a-trous filter (Dammertz et al. 2010), as spatiotemporal denoisers guide it
// (SVGF, Schied et al. 2017) : a texel is averaged with those around it on the same surface, as far as
// they differ by no more than the noise both should have. Only the indirect light, smooth by nature : the
// baked lights' own shadows stay sharp. Worth several times as many samples.
static void denoise_texel(void* context, int index, Random* random)
{
    (void)random;
    static const float kernel[3] = { 3.0f / 8.0f, 1.0f / 4.0f, 1.0f / 16.0f };
    BakeJob* job = (BakeJob*)context;
    const Texel* texel = &job->texels[index];
    const float* center = &job->indirect[(size_t)index * 4];
    int size = job->result->page_size;
    int step = job->denoise_step;
    int neighbors[25];
    float weights[25];
    int count = 0;
    float variance = 0.0f;
    float variance_weight = 0.0f;

    for (int dy = -2; dy <= 2; dy++)
    {
        for (int dx = -2; dx <= 2; dx++)
        {
            int x = texel->x + dx * step;
            int y = texel->y + dy * step;

            if (x < 0 || y < 0 || x >= size || y >= size)
            {
                continue;
            }

            int other = job->texel_map[((size_t)texel->page * (size_t)size + (size_t)y) * (size_t)size + (size_t)x];

            if (other < 0)
            {
                continue;
            }

            // Neighbors in the page may be another chart's : only what's as near in the world counts.
            const Texel* t = &job->texels[other];
            V3 offset = v3(t->position[0] - texel->position[0], t->position[1] - texel->position[1], t->position[2] - texel->position[2]);
            float reach = texel->size * ((float)step * SDL_sqrtf((float)(dx * dx + dy * dy)) + 1.0f) * 1.5f;
            float n = t->normal[0] * texel->normal[0] + t->normal[1] * texel->normal[1] + t->normal[2] * texel->normal[2];
            float height = SDL_fabsf(offset.x * texel->normal[0] + offset.y * texel->normal[1] + offset.z * texel->normal[2]);

            if (dot(offset, offset) > reach * reach || n < 0.8f || height > texel->size)
            {
                continue;
            }

            float w = kernel[dx < 0 ? -dx : dx] * kernel[dy < 0 ? -dy : dy] * n * n * n * n;
            neighbors[count] = other;
            weights[count++] = w;
            variance += job->indirect[(size_t)other * 4 + 3] * w;
            variance_weight += w;
        }
    }

    // How much two texels may differ from noise alone. Their variance is itself noisy : the neighborhood's.
    float l = luminance(center[0], center[1], center[2]);
    float tolerance = 3.0f * SDL_sqrtf(variance / SDL_max(variance_weight, 1e-6f)) + 1e-4f;
    float sum[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float total = 0.0f;

    for (int i = 0; i < count; i++)
    {
        const float* c = &job->indirect[(size_t)neighbors[i] * 4];
        float w = weights[i] * SDL_expf(-SDL_fabsf(luminance(c[0], c[1], c[2]) - l) / tolerance);
        sum[0] += c[0] * w;
        sum[1] += c[1] * w;
        sum[2] += c[2] * w;
        sum[3] += c[3] * w * w;
        total += w;
    }

    float* out = &job->denoised[(size_t)index * 4];

    for (int c = 0; c < 4; c++)
    {
        out[c] = total > 0.0f ? sum[c] / (c == 3 ? total * total : total) : center[c];
    }
}

// Every texel's light, denoised, into its page.
static void fill_lightmaps(BakeJob* job, size_t map_size)
{
    run_parallel(job, bake_texel, job, job->texel_count, "Lightmaps", 0.0f, 0.58f);

    SDL_memset(job->texel_map, 0xFF, sizeof(int) * map_size);
    int size = job->result->page_size;

    for (int i = 0; i < job->texel_count; i++)
    {
        const Texel* texel = &job->texels[i];
        job->texel_map[((size_t)texel->page * (size_t)size + (size_t)texel->y) * (size_t)size + (size_t)texel->x] = i;
    }

    for (int pass = 0; pass < DENOISE_PASSES; pass++)
    {
        job->denoise_step = 1 << pass;
        run_parallel(job, denoise_texel, job, job->texel_count, "Denoising", 0.58f + 0.02f * (float)pass / DENOISE_PASSES, 0.02f / DENOISE_PASSES);
        float* swap = job->indirect;
        job->indirect = job->denoised;
        job->denoised = swap;
    }

    for (int i = 0; i < job->texel_count; i++)
    {
        uint16_t* pixel = texel_pixel(job, &job->texels[i]);

        for (int c = 0; c < 3; c++)
        {
            pixel[c] = float_to_half(SDL_min(job->direct[(size_t)i * 3 + c] + job->indirect[(size_t)i * 4 + c], 60000.0f));
        }
    }
}

static void bake_lightmaps(BakeJob* job)
{
    size_t count = (size_t)SDL_max(1, job->texel_count);
    size_t map_size = (size_t)job->result->page_count * (size_t)job->result->page_size * (size_t)job->result->page_size;
    job->direct = SDL_calloc(count, sizeof(float) * 3);
    job->indirect = SDL_calloc(count, sizeof(float) * 4);
    job->denoised = SDL_calloc(count, sizeof(float) * 4);
    job->texel_map = SDL_malloc(sizeof(int) * SDL_max((size_t)1, map_size));

    if (job->direct && job->indirect && job->denoised && job->texel_map)
    {
        fill_lightmaps(job, map_size);
    }
    else
    {
        printf("Could not bake the lightmaps: out of memory\n");
        SDL_SetAtomicInt(&job->cancel, 1);
    }

    SDL_free(job->direct);
    SDL_free(job->indirect);
    SDL_free(job->denoised);
    SDL_free(job->texel_map);
    job->direct = job->indirect = job->denoised = NULL;
    job->texel_map = NULL;
}

// --- The probe volume ---------------------------------------------------------------------------

static void scene_bounds(const Scene* scene, float out_min[3], float out_max[3])
{
    for (int a = 0; a < 3; a++)
    {
        out_min[a] = 1e30f;
        out_max[a] = -1e30f;
    }

    for (int i = 0; i < scene->triangle_count; i++)
    {
        float lo[3], hi[3];
        triangle_bounds(&scene->triangles[i], lo, hi);

        for (int a = 0; a < 3; a++)
        {
            out_min[a] = SDL_min(out_min[a], lo[a]);
            out_max[a] = SDL_max(out_max[a], hi[a]);
        }
    }
}

// Positions are integers here, in finest spacings from the volume's origin : a brick of level l has its
// probes 3^l apart and is 3^(l + 1) wide, so that probes shared by several bricks have the same position.
static const int level_step[BAKE_MAX_PROBE_LEVELS + 1] = { 1, 3, 9, 27, 81 };

static uint32_t new_brick(ProbeTree* tree, int level, const int origin[3])
{
    if (tree->brick_count == tree->brick_capacity)
    {
        tree->brick_capacity = SDL_max(256, tree->brick_capacity * 2);
        tree->bricks = SDL_realloc(tree->bricks, sizeof(ProbeBrick) * (size_t)tree->brick_capacity);
    }

    ProbeBrick* brick = &tree->bricks[tree->brick_count];
    SDL_memcpy(brick->origin, origin, sizeof(brick->origin));
    brick->level = level;
    brick->block = NO_BRICK;
    return (uint32_t)tree->brick_count++;
}

static int has_child(const ProbeTree* tree, uint32_t parent, const int cell[3])
{
    uint32_t block = tree->bricks[parent].block;
    return block != NO_BRICK && tree->blocks[(size_t)block * BRICK_CHILDREN + (size_t)((cell[2] * 3 + cell[1]) * 3 + cell[0])] != NO_BRICK;
}

// A brick's child, made if it isn't there yet.
static uint32_t child_brick(ProbeTree* tree, uint32_t parent, const int cell[3])
{
    if (tree->bricks[parent].block == NO_BRICK)
    {
        if (tree->block_count == tree->block_capacity)
        {
            tree->block_capacity = SDL_max(64, tree->block_capacity * 2);
            tree->blocks = SDL_realloc(tree->blocks, sizeof(uint32_t) * BRICK_CHILDREN * (size_t)tree->block_capacity);
        }

        for (int i = 0; i < BRICK_CHILDREN; i++)
        {
            tree->blocks[tree->block_count * BRICK_CHILDREN + i] = NO_BRICK;
        }

        tree->bricks[parent].block = (uint32_t)tree->block_count++;
    }

    size_t slot = (size_t)tree->bricks[parent].block * BRICK_CHILDREN + (size_t)((cell[2] * 3 + cell[1]) * 3 + cell[0]);

    if (tree->blocks[slot] == NO_BRICK)
    {
        int level = tree->bricks[parent].level;
        int origin[3];

        for (int a = 0; a < 3; a++)
        {
            origin[a] = tree->bricks[parent].origin[a] + cell[a] * level_step[level];
        }

        uint32_t brick = new_brick(tree, level - 1, origin);
        tree->blocks[slot] = brick;
    }

    return tree->blocks[slot];
}

// --- Which volumes a brick is in

static float volume_extent(const ProbeTree* tree, const ProbeVolume* volume, int axis)
{
    // Merely touching a box isn't being in it, but the scene's own bounds always count.
    return volume->extents[axis] + (volume->automatic ? tree->spacing * 1.001f : tree->spacing * -0.001f);
}

// Whether a cube (its center, half its side) overlaps a volume : separating axes.
static int volume_touches(const ProbeTree* tree, const ProbeVolume* volume, V3 center, float half)
{
    static const V3 world[3] = { { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } };
    V3 d = sub(center, volume->center);

    for (int i = 0; i < 15; i++)
    {
        V3 axis = i < 3 ? world[i] : i < 6 ? volume->axes[i - 3] : cross(world[(i - 6) / 3], volume->axes[(i - 6) % 3]);
        float reach = half * (SDL_fabsf(axis.x) + SDL_fabsf(axis.y) + SDL_fabsf(axis.z));

        for (int a = 0; a < 3; a++)
        {
            reach += SDL_max(0.0f, volume_extent(tree, volume, a)) * SDL_fabsf(dot(volume->axes[a], axis));
        }

        // Parallel edges have a null cross product, which separates nothing.
        if (SDL_fabsf(dot(d, axis)) > reach + (i < 6 ? 0.0f : 1e-4f * half))
        {
            return 0;
        }
    }

    return 1;
}

static int volume_contains(const ProbeTree* tree, const ProbeVolume* volume, V3 center, float half)
{
    V3 d = sub(center, volume->center);

    for (int a = 0; a < 3; a++)
    {
        V3 axis = volume->axes[a];
        float reach = half * (SDL_fabsf(axis.x) + SDL_fabsf(axis.y) + SDL_fabsf(axis.z));

        if (SDL_fabsf(dot(d, axis)) + reach > volume->extents[a] + tree->spacing * (volume->automatic ? 1.001f : 0.001f))
        {
            return 0;
        }
    }

    return 1;
}

enum
{
    ALLOWED, // may be there, if there's geometry
    NEEDED   // must be there, geometry or not
};

// Whether a brick of some level may, or must, be at a place. The volumes that win come first : one that
// holds the whole brick hides the next ones. Any that only overlaps it has its say, so that each gets at
// least the density it asks for.
static int volumes_want(const ProbeTree* tree, const int origin[3], int level, int what)
{
    float half = tree->spacing * (float)level_step[level + 1] * 0.5f;
    V3 center = v3(tree->origin[0] + (float)origin[0] * tree->spacing + half, tree->origin[1] + (float)origin[1] * tree->spacing + half,
        tree->origin[2] + (float)origin[2] * tree->spacing + half);

    for (int i = 0; i < tree->volume_count; i++)
    {
        const ProbeVolume* volume = &tree->volumes[i];

        if (!volume_touches(tree, volume, center, half))
        {
            continue;
        }

        if (level >= (what == NEEDED ? volume->max_level : volume->min_level))
        {
            return 1;
        }

        if (volume_contains(tree, volume, center, half))
        {
            return 0;
        }
    }

    return 0;
}

// Down to the volumes' coarsest densities, everywhere in them. 0 : too many bricks.
static int fill_volumes(ProbeTree* tree, uint32_t index)
{
    ProbeBrick brick = tree->bricks[index];

    for (int i = 0; i < BRICK_CHILDREN && brick.level > 0; i++)
    {
        int cell[3] = { i % 3, i / 3 % 3, i / 9 };
        int origin[3];

        for (int a = 0; a < 3; a++)
        {
            origin[a] = brick.origin[a] + cell[a] * level_step[brick.level];
        }

        if (!volumes_want(tree, origin, brick.level - 1, NEEDED))
        {
            continue;
        }

        uint32_t child = child_brick(tree, index, cell);

        if (tree->brick_count > MAX_BRICKS || !fill_volumes(tree, child))
        {
            return 0;
        }
    }

    return 1;
}

// Down to the finest bricks the volumes allow, wherever they come within a finest spacing of the triangle :
// a surface, and what's looked up a little off it, is always among the finest probes. 0 : too many bricks.
static int subdivide(ProbeTree* tree, uint32_t index, const Triangle* t, const float lo[3], const float hi[3])
{
    ProbeBrick brick = tree->bricks[index];

    if (brick.level == 0)
    {
        return 1;
    }

    float size = tree->spacing * (float)level_step[brick.level]; // a child's
    float corner[3];
    int c0[3], c1[3];

    for (int a = 0; a < 3; a++)
    {
        corner[a] = tree->origin[a] + (float)brick.origin[a] * tree->spacing;
        c0[a] = SDL_max(0, (int)SDL_floorf((lo[a] - tree->spacing - corner[a]) / size));
        c1[a] = SDL_min(2, (int)SDL_floorf((hi[a] + tree->spacing - corner[a]) / size));
    }

    // How far a (margin included) child reaches from its center toward the triangle's plane.
    float reach = (size * 0.5f + tree->spacing) * (SDL_fabsf(t->normal.x) + SDL_fabsf(t->normal.y) + SDL_fabsf(t->normal.z));

    for (int z = c0[2]; z <= c1[2]; z++)
    {
        for (int y = c0[1]; y <= c1[1]; y++)
        {
            for (int x = c0[0]; x <= c1[0]; x++)
            {
                V3 center = v3(corner[0] + ((float)x + 0.5f) * size, corner[1] + ((float)y + 0.5f) * size, corner[2] + ((float)z + 0.5f) * size);

                if (SDL_fabsf(dot(t->normal, sub(center, t->v0))) > reach)
                {
                    continue;
                }

                int cell[3] = { x, y, z };
                int origin[3];

                for (int a = 0; a < 3; a++)
                {
                    origin[a] = brick.origin[a] + cell[a] * level_step[brick.level];
                }

                if (!has_child(tree, index, cell) && !volumes_want(tree, origin, brick.level - 1, ALLOWED))
                {
                    continue;
                }

                uint32_t child = child_brick(tree, index, cell);

                if (tree->brick_count > MAX_BRICKS || !subdivide(tree, child, t, lo, hi))
                {
                    return 0;
                }
            }
        }
    }

    return 1;
}

static void free_tree(ProbeTree* tree)
{
    SDL_free(tree->roots);
    SDL_free(tree->bricks);
    SDL_free(tree->blocks);
    SDL_free(tree->nodes);
    SDL_free(tree->map);
    SDL_free(tree->to_bake);
    SDL_zerop(tree);
}

// The leaf holding the point just off `p` toward `side` (each -1 or 1) : its brick and, in out_base, the
// corner of the interval of its probes around that point. NO_BRICK outside the volume.
static uint32_t find_leaf(const ProbeTree* tree, const int p[3], const int side[3], int out_base[3])
{
    int root_size = level_step[tree->levels];
    int inside[3], root[3];

    for (int a = 0; a < 3; a++)
    {
        inside[a] = side[a] < 0 ? p[a] - 1 : p[a]; // the unit cell on that side

        if (inside[a] < 0 || inside[a] >= tree->cells[a] * root_size)
        {
            return NO_BRICK;
        }

        root[a] = inside[a] / root_size;
    }

    uint32_t brick = tree->roots[(root[2] * tree->cells[1] + root[1]) * tree->cells[0] + root[0]];

    while (brick != NO_BRICK)
    {
        const ProbeBrick* b = &tree->bricks[brick];
        int step = level_step[b->level];
        int cell[3];

        for (int a = 0; a < 3; a++)
        {
            cell[a] = (inside[a] - b->origin[a]) / step;
            out_base[a] = b->origin[a] + cell[a] * step;
        }

        uint32_t child = b->block == NO_BRICK ? NO_BRICK : tree->blocks[(size_t)b->block * BRICK_CHILDREN + (size_t)((cell[2] * 3 + cell[1]) * 3 + cell[0])];

        if (child == NO_BRICK)
        {
            break;
        }

        brick = child;
    }

    return brick;
}

static uint32_t node_slot(const ProbeTree* tree, const int p[3])
{
    uint64_t h = (uint64_t)(uint32_t)p[0] * 0x9E3779B97F4A7C15ull ^ (uint64_t)(uint32_t)p[1] * 0xC2B2AE3D27D4EB4Full ^ (uint64_t)(uint32_t)p[2] * 0x165667B19E3779F9ull;
    uint32_t slot = (uint32_t)((h ^ (h >> 32)) & tree->map_mask);

    while (tree->map[slot] >= 0 && SDL_memcmp(tree->nodes[tree->map[slot]].position, p, sizeof(int) * 3) != 0)
    {
        slot = (slot + 1) & tree->map_mask;
    }

    return slot;
}

static int find_node(const ProbeTree* tree, const int p[3])
{
    return tree->map[node_slot(tree, p)];
}

static void brick_probe_position(const ProbeBrick* brick, int k, int out[3])
{
    int step = level_step[brick->level];
    out[0] = brick->origin[0] + (k % 4) * step;
    out[1] = brick->origin[1] + ((k / 4) % 4) * step;
    out[2] = brick->origin[2] + (k / 16) * step;
}

// Every distinct probe position, once. Where bricks of different densities meet, the finer one's extra
// probes would make a seam : they aren't baked, but interpolated from the coarser one's (fill_hanging()),
// so that both sides agree all along the face.
static void list_nodes(ProbeTree* tree)
{
    uint32_t map_size = 1024;

    while (map_size < (uint32_t)tree->brick_count * BRICK_PROBES * 2u)
    {
        map_size *= 2;
    }

    tree->map_mask = map_size - 1;
    tree->map = SDL_malloc(sizeof(int) * (size_t)map_size);
    SDL_memset(tree->map, 0xFF, sizeof(int) * (size_t)map_size);
    tree->nodes = SDL_calloc((size_t)tree->brick_count * BRICK_PROBES, sizeof(ProbeNode));

    for (int b = 0; b < tree->brick_count; b++)
    {
        for (int k = 0; k < BRICK_PROBES; k++)
        {
            int p[3];
            brick_probe_position(&tree->bricks[b], k, p);
            uint32_t slot = node_slot(tree, p);

            if (tree->map[slot] < 0)
            {
                SDL_memcpy(tree->nodes[tree->node_count].position, p, sizeof(p));
                tree->map[slot] = tree->node_count++;
            }
        }
    }

    tree->nodes = SDL_realloc(tree->nodes, sizeof(ProbeNode) * (size_t)tree->node_count);
    tree->to_bake = SDL_malloc(sizeof(int) * (size_t)tree->node_count);

    for (int n = 0; n < tree->node_count; n++)
    {
        ProbeNode* node = &tree->nodes[n];
        node->level = -1;

        // The coarsest leaf touching it decides.
        for (int s = 0; s < 8; s++)
        {
            int side[3] = { s & 1 ? 1 : -1, s & 2 ? 1 : -1, s & 4 ? 1 : -1 };
            int base[3];
            uint32_t leaf = find_leaf(tree, node->position, side, base);

            if (leaf != NO_BRICK && tree->bricks[leaf].level > node->level)
            {
                node->level = tree->bricks[leaf].level;
                SDL_memcpy(node->base, base, sizeof(base));
            }
        }

        int step = level_step[node->level];
        node->hanging = node->position[0] % step != 0 || node->position[1] % step != 0 || node->position[2] % step != 0;

        if (!node->hanging)
        {
            tree->to_bake[tree->bake_count++] = n;
        }
    }
}

// The job's volumes, sized, the ones that win first ; or the whole scene if it has none. Returns the finest
// density in use, a level of the settings', and in out_levels how many there are from it to the coarsest.
static int prepare_volumes(BakeJob* job, const float lo[3], const float hi[3], int* out_levels)
{
    int last = SDL_clamp(job->scene.settings.probe_levels, 1, BAKE_MAX_PROBE_LEVELS) - 1;
    int finest = last;
    int coarsest = 0;
    BakeVolume whole = { .type = BAKE_VOLUME_SCENE, .max_level = last };
    const BakeVolume* sources = job->volume_count > 0 ? job->volumes : &whole;
    int count = SDL_max(1, job->volume_count);
    job->probe_volumes = SDL_calloc((size_t)count, sizeof(ProbeVolume));
    double* ranks = SDL_malloc(sizeof(double) * (size_t)count);

    for (int i = 0; i < count; i++)
    {
        const BakeVolume* source = &sources[i];
        ProbeVolume volume;
        SDL_zero(volume);
        volume.automatic = source->type != BAKE_VOLUME_LOCAL;
        volume.min_level = SDL_clamp(source->min_level, 0, last);
        volume.max_level = SDL_clamp(source->max_level, volume.min_level, last);
        finest = SDL_min(finest, volume.min_level);
        coarsest = SDL_max(coarsest, volume.max_level);

        if (volume.automatic)
        {
            float box_lo[3], box_hi[3];

            for (int a = 0; a < 3; a++)
            {
                box_lo[a] = lo[a];
                box_hi[a] = hi[a];

                if (source->type == BAKE_VOLUME_WORLD)
                {
                    float reach = SDL_fabsf(source->half_axes[0][a]) + SDL_fabsf(source->half_axes[1][a]) + SDL_fabsf(source->half_axes[2][a]);
                    box_lo[a] = SDL_min(box_lo[a], source->center[a] - reach);
                    box_hi[a] = SDL_max(box_hi[a], source->center[a] + reach);
                }

                volume.extents[a] = (box_hi[a] - box_lo[a]) * 0.5f;
            }

            volume.center = v3((box_lo[0] + box_hi[0]) * 0.5f, (box_lo[1] + box_hi[1]) * 0.5f, (box_lo[2] + box_hi[2]) * 0.5f);
            volume.axes[0] = v3(1.0f, 0.0f, 0.0f);
            volume.axes[1] = v3(0.0f, 1.0f, 0.0f);
            volume.axes[2] = v3(0.0f, 0.0f, 1.0f);
        }
        else
        {
            volume.center = v3(source->center[0], source->center[1], source->center[2]);

            for (int a = 0; a < 3; a++)
            {
                V3 half = v3(source->half_axes[a][0], source->half_axes[a][1], source->half_axes[a][2]);
                volume.extents[a] = length(half);
                volume.axes[a] = normalize(half);
            }
        }

        // In order : the type, then the size.
        double size = (double)volume.extents[0] * (double)volume.extents[1] * (double)volume.extents[2];
        double rank = (double)source->type * 1e30 + SDL_min(size, 1e29);
        int at = i;

        while (at > 0 && ranks[at - 1] > rank)
        {
            ranks[at] = ranks[at - 1];
            job->probe_volumes[at] = job->probe_volumes[at - 1];
            at--;
        }

        ranks[at] = rank;
        job->probe_volumes[at] = volume;
    }

    SDL_free(ranks);

    for (int i = 0; i < count; i++)
    {
        job->probe_volumes[i].min_level -= finest;
        job->probe_volumes[i].max_level -= finest;
    }

    *out_levels = coarsest - finest + 1;
    return finest;
}

static int build_probes(BakeJob* job)
{
    const Scene* scene = &job->scene;
    ProbeTree* tree = &job->tree;
    float lo[3], hi[3];

    if (scene->triangle_count == 0 || scene->settings.probe_spacing <= 0.0f)
    {
        return 1;
    }

    scene_bounds(scene, lo, hi);
    int levels;
    int finest = prepare_volumes(job, lo, hi, &levels);
    int volume_count = SDL_max(1, job->volume_count);
    float asked_spacing = scene->settings.probe_spacing * (float)level_step[finest];
    float spacing = asked_spacing;
    int covered = 1;

    for (;;)
    {
        SDL_zerop(tree);
        tree->spacing = spacing;
        tree->levels = levels;
        tree->volumes = job->probe_volumes;
        tree->volume_count = volume_count;
        float root = spacing * (float)level_step[tree->levels];
        long long root_count = 1;
        covered = 1;

        // What the volumes span.
        for (int a = 0; a < 3; a++)
        {
            lo[a] = 1e30f;
            hi[a] = -1e30f;

            for (int i = 0; i < volume_count; i++)
            {
                const ProbeVolume* volume = &tree->volumes[i];
                float reach = volume->automatic ? spacing : 0.0f;

                for (int b = 0; b < 3; b++)
                {
                    reach += volume->extents[b] * SDL_fabsf(component(volume->axes[b], a));
                }

                lo[a] = SDL_min(lo[a], component(volume->center, a) - reach);
                hi[a] = SDL_max(hi[a], component(volume->center, a) + reach);
            }
        }

        for (int a = 0; a < 3; a++)
        {
            float cells = SDL_max(1.0f, SDL_ceilf((hi[a] - lo[a]) / root - 1e-4f)); // a box of so many bricks takes no more
            tree->cells[a] = (int)SDL_min(cells, 1e5f);
            tree->origin[a] = (lo[a] + hi[a]) * 0.5f - (float)tree->cells[a] * root * 0.5f; // centered on them
            root_count = SDL_min(root_count * tree->cells[a], (long long)MAX_BRICKS + 1);
        }

        int fits = root_count <= MAX_BRICKS / 2;

        if (fits)
        {
            tree->roots = SDL_malloc(sizeof(uint32_t) * (size_t)root_count);

            for (int c = 0; c < (int)root_count; c++)
            {
                int size = level_step[tree->levels];
                int origin[3] = { c % tree->cells[0] * size, c / tree->cells[0] % tree->cells[1] * size, c / (tree->cells[0] * tree->cells[1]) * size };
                tree->roots[c] = volumes_want(tree, origin, tree->levels - 1, ALLOWED) ? new_brick(tree, tree->levels - 1, origin) : NO_BRICK;
            }

            for (int c = 0; c < (int)root_count && fits; c++)
            {
                fits = tree->roots[c] == NO_BRICK || fill_volumes(tree, tree->roots[c]);
            }
        }

        for (int i = 0; i < scene->triangle_count && fits; i++)
        {
            const Triangle* t = &scene->triangles[i];
            float tlo[3], thi[3];
            int c0[3], c1[3];
            triangle_bounds(t, tlo, thi);

            for (int a = 0; a < 3; a++)
            {
                float first = (tlo[a] - tree->origin[a]) / root;
                float last = (thi[a] - tree->origin[a]) / root;
                covered &= first >= 0.0f && last <= (float)tree->cells[a];
                c0[a] = (int)SDL_clamp(SDL_floorf(first - spacing / root), 0.0f, (float)(tree->cells[a] - 1));
                c1[a] = (int)SDL_clamp(SDL_floorf(last + spacing / root), 0.0f, (float)(tree->cells[a] - 1));
            }

            for (int z = c0[2]; z <= c1[2] && fits; z++)
            {
                for (int y = c0[1]; y <= c1[1] && fits; y++)
                {
                    for (int x = c0[0]; x <= c1[0] && fits; x++)
                    {
                        uint32_t brick = tree->roots[(z * tree->cells[1] + y) * tree->cells[0] + x];
                        covered &= brick != NO_BRICK;
                        fits = brick == NO_BRICK || subdivide(tree, brick, t, tlo, thi);
                    }
                }
            }
        }

        if (fits)
        {
            break;
        }

        free_tree(tree);
        spacing *= 1.25f; // a huge scene : coarser
    }

    if (spacing > asked_spacing)
    {
        printf("Too many probes %.2f m apart for this scene : baked %.2f m apart.\n", (double)asked_spacing, (double)spacing);
    }

    job->result->probes_cover = covered;

    list_nodes(tree);
    return 1;
}

// The i-th of `count` directions evenly covering the sphere (spherical Fibonacci), turned by `rotation`.
static V3 sphere_direction(int i, int count, float rotation)
{
    float z = 1.0f - (2.0f * (float)i + 1.0f) / (float)count;
    float r = SDL_sqrtf(SDL_max(0.0f, 1.0f - z * z));
    float phi = (float)i * 2.39996323f + rotation;
    return v3(r * SDL_cosf(phi), z, r * SDL_sinf(phi));
}

// Whether a point is inside geometry (it sees the back of what's around), and the way out : past the
// nearest of those back faces.
static int buried(const Scene* scene, V3 p, float margin, float* out_distance, V3* out_exit)
{
    int backfaces = 0;
    float nearest = 1e30f;

    for (int i = 0; i < BURIED_RAYS; i++)
    {
        V3 d = sphere_direction(i, BURIED_RAYS, 0.0f);
        Hit hit;

        if (trace(scene, p, d, 1e30f, 0, &hit) && dot(scene->triangles[hit.triangle].normal, d) > 0.0f)
        {
            backfaces++;

            if (hit.t < nearest)
            {
                nearest = hit.t;
                *out_exit = add(p, mul(d, hit.t + margin));
            }
        }
    }

    *out_distance = nearest;
    return (float)backfaces >= (float)BURIED_RAYS * 0.15f;
}

static void bake_probe(void* context, int index, Random* random)
{
    BakeJob* job = (BakeJob*)context;
    const Scene* scene = &job->scene;
    const ProbeTree* tree = &job->tree;
    ProbeNode* node = &job->tree.nodes[tree->to_bake[index]];
    V3 p = v3(tree->origin[0] + (float)node->position[0] * tree->spacing, tree->origin[1] + (float)node->position[1] * tree->spacing,
        tree->origin[2] + (float)node->position[2] * tree->spacing);

    // Just inside a wall : baked from its surface instead (a virtual offset), when that's near, and only
    // counting where the free probes don't reach. Deeper, the
    // probe is left out, and dilate_probes() gives it its neighbors' light as a last resort.
    float distance;
    V3 exit = p;
    float validity = 1.0f;

    if (buried(scene, p, tree->spacing * 0.05f, &distance, &exit))
    {
        float ignored;
        V3 unused;

        if (distance > tree->spacing * VIRTUAL_OFFSET || buried(scene, exit, 0.0f, &ignored, &unused))
        {
            return;
        }

        p = exit;
        validity = OFFSET_VALIDITY;
    }

    int rays = scene->settings.probe_rays;
    float coefficients[4][4]; // red, green, blue, and the sky's share
    SDL_zeroa(coefficients);
    float rotation = random_float(random) * 2.0f * PI_F;

    for (int i = 0; i < rays; i++)
    {
        V3 d = sphere_direction(i, rays, rotation);
        V3 sky = v3(0.0f, 0.0f, 0.0f);
        V3 L = radiance(scene, p, d, scene->settings.bounces - 1, random, &sky);
        float share = 0.2126f * sky.x + 0.7152f * sky.y + 0.0722f * sky.z;
        float basis_values[4] = { 0.282095f, 0.488603f * d.y, 0.488603f * d.z, 0.488603f * d.x };

        for (int k = 0; k < 4; k++)
        {
            coefficients[k][0] += L.x * basis_values[k];
            coefficients[k][1] += L.y * basis_values[k];
            coefficients[k][2] += L.z * basis_values[k];
            coefficients[k][3] += share * basis_values[k];
        }
    }

    float weight = 4.0f * PI_F / (float)rays;

    for (int k = 0; k < 4; k++)
    {
        for (int c = 0; c < 4; c++)
        {
            coefficients[k][c] *= weight;
        }
    }

    // The baked lights' direct light : radiance from one direction, irradiance E there.
    for (int l = 0; l < scene->light_count; l++)
    {
        const BakeLight* light = &scene->lights[l];
        V3 irradiance, Ld;

        if (!light->baked || !light_at(scene, light, p, &irradiance, &Ld))
        {
            continue;
        }

        float basis_values[4] = { 0.282095f, 0.488603f * Ld.y, 0.488603f * Ld.z, 0.488603f * Ld.x };

        for (int k = 0; k < 4; k++)
        {
            coefficients[k][0] += irradiance.x * basis_values[k];
            coefficients[k][1] += irradiance.y * basis_values[k];
            coefficients[k][2] += irradiance.z * basis_values[k];
        }
    }

    // Convolved with the cosine lobe and divided by PI (Ramamoorthi & Hanrahan) : irradiance / PI, and for
    // the sky, the share of its own that arrives.
    for (int c = 0; c < 4; c++)
    {
        node->values[c * 4 + 0] = coefficients[0][c];
        node->values[c * 4 + 1] = coefficients[1][c] * (2.0f / 3.0f);
        node->values[c * 4 + 2] = coefficients[2][c] * (2.0f / 3.0f);
        node->values[c * 4 + 3] = coefficients[3][c] * (2.0f / 3.0f);
    }

    // What lights moving objects and those without a lightmap through the sun's baked shadows.
    node->values[PROBE_SUN] = scene->sun ? sun_visibility(scene, p, SUN_SAMPLES, random) : 1.0f;
    node->validity = validity;
}

// Probes left out take the light of the valid ones around them, spreading a few probes deep, with a weight
// so small that it only shows where there's nothing better : a point among buried probes alone would
// otherwise get the open sky's light.
static void dilate_probes(ProbeTree* tree)
{
    static const int offsets[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
    int* filled = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, tree->bake_count));

    for (int pass = 0; pass < DILATION_PASSES; pass++)
    {
        int filled_count = 0;

        for (int i = 0; i < tree->bake_count; i++)
        {
            ProbeNode* node = &tree->nodes[tree->to_bake[i]];

            if (node->validity > 0.0f)
            {
                continue;
            }

            float sum[PROBE_VALUES];
            SDL_zeroa(sum);
            int count = 0;

            for (int o = 0; o < 6; o++)
            {
                int p[3];

                for (int a = 0; a < 3; a++)
                {
                    p[a] = node->position[a] + offsets[o][a] * level_step[node->level];
                }

                int neighbor = find_node(tree, p);

                if (neighbor < 0 || tree->nodes[neighbor].validity <= 0.0f)
                {
                    continue;
                }

                for (int v = 0; v < PROBE_VALUES; v++)
                {
                    sum[v] += tree->nodes[neighbor].values[v];
                }

                count++;
            }

            if (count > 0)
            {
                for (int v = 0; v < PROBE_VALUES; v++)
                {
                    node->values[v] = sum[v] / (float)count;
                }

                filled[filled_count++] = tree->to_bake[i];
            }
        }

        // Only now : a pass spreads by one probe, whatever the order.
        for (int i = 0; i < filled_count; i++)
        {
            tree->nodes[filled[i]].validity = DILATED_VALIDITY;
        }

        if (filled_count == 0)
        {
            break;
        }
    }

    SDL_free(filled);
}

// The probes that only a finer brick has, on a face shared with a coarser one : the coarser one's own
// interpolation there. Weighted by validity just as the shader does, which makes both sides equal along
// the whole face, not only at the probes. From the coarsest down : they may depend on one another.
static void fill_hanging(ProbeTree* tree)
{
    for (int level = tree->levels - 1; level > 0; level--)
    {
        for (int n = 0; n < tree->node_count; n++)
        {
            ProbeNode* node = &tree->nodes[n];

            if (!node->hanging || node->level != level)
            {
                continue;
            }

            float sum[PROBE_VALUES];
            SDL_zeroa(sum);
            float total = 0.0f;

            for (int c = 0; c < 8; c++)
            {
                int p[3];
                float w = 1.0f;

                for (int a = 0; a < 3; a++)
                {
                    int far_side = (c >> a) & 1;
                    float t = (float)(node->position[a] - node->base[a]) / (float)level_step[level];
                    p[a] = node->base[a] + far_side * level_step[level];
                    w *= far_side ? t : 1.0f - t;
                }

                int source = w > 0.0f ? find_node(tree, p) : -1;

                if (source < 0)
                {
                    continue;
                }

                w *= tree->nodes[source].validity;
                total += w;

                for (int v = 0; v < PROBE_VALUES; v++)
                {
                    sum[v] += tree->nodes[source].values[v] * w;
                }
            }

            for (int v = 0; v < PROBE_VALUES; v++)
            {
                node->values[v] = total > 0.0f ? sum[v] / total : 0.0f;
            }

            node->validity = total;
        }
    }
}

// The blob the renderer reads (BakeProbeVolume) : the root cells' bricks, the blocks of children, the
// bricks' probes.
static void write_probes(BakeJob* job)
{
    ProbeTree* tree = &job->tree;
    BakeResult* result = job->result;
    const BakeSettings* settings = &job->scene.settings;

    if (tree->brick_count == 0 || SDL_GetAtomicInt(&job->cancel))
    {
        return;
    }

    dilate_probes(tree);
    fill_hanging(tree);

    uint32_t root_count = (uint32_t)(tree->cells[0] * tree->cells[1] * tree->cells[2]);
    uint32_t blocks_offset = root_count * 8u;
    uint32_t probes_offset = blocks_offset + (uint32_t)tree->block_count * BRICK_CHILDREN * 8u;
    uint32_t size = probes_offset + (uint32_t)tree->brick_count * BRICK_PROBES * PROBE_BYTES;
    result->probe_data = SDL_calloc(size, 1);

    uint32_t* references = (uint32_t*)result->probe_data;

    for (uint32_t i = 0; i < root_count + (uint32_t)tree->block_count * BRICK_CHILDREN; i++)
    {
        uint32_t brick = i < root_count ? tree->roots[i] : tree->blocks[i - root_count];
        references[i * 2] = brick;
        references[i * 2 + 1] = brick == NO_BRICK ? NO_BRICK : tree->bricks[brick].block;
    }

    uint16_t* out = (uint16_t*)(result->probe_data + probes_offset);

    for (int b = 0; b < tree->brick_count; b++)
    {
        for (int k = 0; k < BRICK_PROBES; k++)
        {
            int p[3];
            brick_probe_position(&tree->bricks[b], k, p);
            const ProbeNode* node = &tree->nodes[find_node(tree, p)];

            for (int v = 0; v < 16; v++)
            {
                *out++ = float_to_half(node->values[v]);
            }

            *out++ = float_to_half(node->validity);
            *out++ = float_to_half(node->values[PROBE_SUN]);
        }
    }

    BakeProbeVolume* volume = &result->probes;
    result->has_probes = 1;
    volume->size = size;
    SDL_memcpy(volume->origin, tree->origin, sizeof(volume->origin));
    SDL_memcpy(volume->cells, tree->cells, sizeof(volume->cells));
    volume->levels = tree->levels;
    volume->spacing = tree->spacing;
    volume->blocks_offset = blocks_offset;
    volume->probes_offset = probes_offset;

    for (int i = 0; i < 9; i++)
    {
        for (int c = 0; c < 3; c++)
        {
            volume->sky_sh[i][c] = settings->sky_sh[i][c] * settings->sky_intensity;
        }
    }

    DEBUG_LOG("[bake] probe volume : %d bricks, %d probes baked, %d interpolated between densities, %.1f MB\n", tree->brick_count, tree->bake_count,
        tree->node_count - tree->bake_count, (double)size / 1048576.0);
}

// --- Occlusion culling --------------------------------------------------------------------------

typedef struct
{
    BakeJob* job;
    int cells[3];
    float origin[3];
    float cell;
    int bytes_per_cell;
    int** object_triangles;   // per mesh : its triangles in the BVH's order
    int* object_triangle_counts;
} Culling;

static Culling culling;

static V3 random_point_on(const Scene* scene, int triangle, Random* random)
{
    const Triangle* t = &scene->triangles[triangle];
    float u = random_float(random), v = random_float(random);

    if (u + v > 1.0f)
    {
        u = 1.0f - u;
        v = 1.0f - v;
    }

    return add(add(t->v0, mul(t->e1, u)), mul(t->e2, v));
}

static void bake_culling_cell(void* context, int index, Random* random)
{
    (void)context;
    BakeJob* job = culling.job;
    const Scene* scene = &job->scene;
    uint8_t* bits = &job->result->culling_bits[(size_t)index * (size_t)culling.bytes_per_cell];

    int cx = index % culling.cells[0];
    int cy = (index / culling.cells[0]) % culling.cells[1];
    int cz = index / (culling.cells[0] * culling.cells[1]);
    float lo[3] = { culling.origin[0] + (float)cx * culling.cell, culling.origin[1] + (float)cy * culling.cell, culling.origin[2] + (float)cz * culling.cell };

    for (int m = 0; m < job->mesh_count; m++)
    {
        const float* b = &job->culling_objects_bounds[m * 6];
        int near_cell = 1;

        // Overlapping (or touching) the cell : visible, no question.
        for (int a = 0; a < 3; a++)
        {
            near_cell &= b[a] <= lo[a] + culling.cell * 1.5f && b[a + 3] >= lo[a] - culling.cell * 0.5f;
        }

        int visible = near_cell || culling.object_triangle_counts[m] == 0;

        for (int r = 0; r < CULLING_RAYS && !visible; r++)
        {
            V3 from = v3(lo[0] + random_float(random) * culling.cell, lo[1] + random_float(random) * culling.cell, lo[2] + random_float(random) * culling.cell);
            int triangle = culling.object_triangles[m][random_next(random) % (uint32_t)culling.object_triangle_counts[m]];
            V3 to = random_point_on(scene, triangle, random);
            V3 d = sub(to, from);
            float distance = length(d);

            if (distance < 1e-4f)
            {
                visible = 1;
                break;
            }

            d = mul(d, 1.0f / distance);
            Hit hit;

            if (!trace(scene, from, d, distance + 1e-3f, 0, &hit) || scene->triangles[hit.triangle].object == m || hit.t >= distance - 1e-3f)
            {
                visible = 1;
            }
        }

        if (visible)
        {
            bits[m >> 3] |= (uint8_t)(1u << (m & 7));
        }
    }
}

static int build_culling(BakeJob* job)
{
    const Scene* scene = &job->scene;
    float cell = job->scene.settings.culling_cell;
    float lo[3], hi[3];
    scene_bounds(scene, lo, hi);

    if (cell <= 0.0f || scene->triangle_count == 0)
    {
        return 1;
    }

    SDL_zero(culling);
    culling.job = job;

    for (;;)
    {
        for (int a = 0; a < 3; a++)
        {
            culling.cells[a] = SDL_max(1, (int)SDL_ceilf((hi[a] - lo[a]) / cell));
        }

        if ((long long)culling.cells[0] * culling.cells[1] * culling.cells[2] <= 32768)
        {
            break;
        }

        cell *= 1.25f;
    }

    SDL_memcpy(culling.origin, lo, sizeof(lo));
    culling.cell = cell;
    culling.bytes_per_cell = (job->mesh_count + 7) / 8;

    // Each object's triangles, to aim the rays at.
    culling.object_triangles = SDL_calloc((size_t)job->mesh_count, sizeof(int*));
    culling.object_triangle_counts = SDL_calloc((size_t)job->mesh_count, sizeof(int));

    for (int i = 0; i < scene->triangle_count; i++)
    {
        culling.object_triangle_counts[scene->triangles[i].object]++;
    }

    for (int m = 0; m < job->mesh_count; m++)
    {
        culling.object_triangles[m] = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, culling.object_triangle_counts[m]));
        culling.object_triangle_counts[m] = 0;
    }

    for (int i = 0; i < scene->triangle_count; i++)
    {
        int m = scene->triangles[i].object;
        culling.object_triangles[m][culling.object_triangle_counts[m]++] = i;
    }

    int cell_count = culling.cells[0] * culling.cells[1] * culling.cells[2];
    BakeResult* result = job->result;
    result->culling_bits = SDL_calloc((size_t)cell_count * (size_t)culling.bytes_per_cell, 1);
    result->has_culling = 1;
    SDL_memcpy(result->culling_origin, culling.origin, sizeof(culling.origin));
    result->culling_cell = cell;
    SDL_memcpy(result->culling_cells, culling.cells, sizeof(culling.cells));
    result->culling_objects = job->mesh_count;

    run_parallel(job, bake_culling_cell, NULL, cell_count, "Occlusion culling", 0.9f, 0.1f);

    for (int m = 0; m < job->mesh_count; m++)
    {
        SDL_free(culling.object_triangles[m]);
    }

    SDL_free(culling.object_triangles);
    SDL_free(culling.object_triangle_counts);

    return 1;
}

// --- The job ------------------------------------------------------------------------------------

void bake_default_settings(BakeSettings* out_settings)
{
    SDL_zerop(out_settings);
    out_settings->texels_per_meter = 8.0f;
    out_settings->page_size = 1024;
    out_settings->samples = 128;
    out_settings->bounces = 2;
    out_settings->lightmaps = 1;
    out_settings->probe_spacing = 1.0f;
    out_settings->probe_levels = 3;
    out_settings->probe_rays = 192;
    out_settings->culling_cell = 4.0f;
    out_settings->sun_shadows = 1;
    out_settings->sky_intensity = 1.0f;
}

uint32_t bake_key(const char* name)
{
    uint32_t hash = 2166136261u;

    for (const char* c = name; *c; c++)
    {
        hash = (hash ^ (uint8_t)*c) * 16777619u;
    }

    return hash;
}

static int build_scene(BakeJob* job)
{
    Scene* scene = &job->scene;
    int capacity = 0;

    for (int m = 0; m < job->mesh_count; m++)
    {
        capacity += job->meshes[m].index_count / 3;
    }

    scene->triangles = SDL_malloc(sizeof(Triangle) * (size_t)SDL_max(1, capacity));
    scene->triangle_count = 0;

    for (int m = 0; m < job->mesh_count; m++)
    {
        const BakeMesh* mesh = &job->meshes[m];
        V3 tint = v3(mesh->albedo[0], mesh->albedo[1], mesh->albedo[2]);
        BakePart whole;
        const BakePart* parts = NULL;
        int part_count = mesh_parts(mesh, &whole, &parts);

        for (int pi = 0; pi < part_count; pi++)
        for (int i = parts[pi].first_index; i + 2 < parts[pi].first_index + parts[pi].index_count; i += 3)
        {
            V3 a = mesh_position(mesh, mesh->indices[i]);
            V3 b = mesh_position(mesh, mesh->indices[i + 1]);
            V3 c = mesh_position(mesh, mesh->indices[i + 2]);
            V3 n = cross(sub(b, a), sub(c, a));

            if (dot(n, n) < 1e-16f)
            {
                continue;
            }

            Triangle* t = &scene->triangles[scene->triangle_count++];
            t->v0 = a;
            t->e1 = sub(b, a);
            t->e2 = sub(c, a);
            t->normal = normalize(n);

            for (int k = 0; k < 3; k++)
            {
                const MeshVertex* vertex = &mesh->vertices[mesh->indices[i + k]];
                V3 color = v3(SDL_clamp(vertex->r, 0.0f, 1.0f), SDL_clamp(vertex->g, 0.0f, 1.0f), SDL_clamp(vertex->b, 0.0f, 1.0f));
                t->albedo[k] = mul(hadamard(color, tint), 0.98f); // nothing reflects everything
            }

            t->emissive = v3(mesh->emissive[0], mesh->emissive[1], mesh->emissive[2]);
            t->object = m;
            t->occludes = parts[pi].occludes;
        }
    }

    scene->nodes = SDL_malloc(sizeof(Node) * (size_t)SDL_max(1, scene->triangle_count * 2));
    scene->node_count = scene->triangle_count > 0 ? 1 : 0;

    return scene->triangle_count == 0 || build_node(scene, 0, 0, scene->triangle_count);
}

static int SDLCALL bake_thread(void* data)
{
    BakeJob* job = (BakeJob*)data;
    Uint64 start = SDL_GetTicks();

    job->stage = "Preparing";

    if (build_scene(job) && (!job->scene.settings.lightmaps || build_lightmaps(job)) && build_probes(job))
    {
        find_fixtures(&job->scene);

        if (job->scene.settings.lightmaps)
        {
            bake_lightmaps(job);
        }

        run_parallel(job, bake_probe, job, job->tree.bake_count, "Probes", 0.6f, 0.3f);
        write_probes(job);

        // Every object's bounds, for occlusion culling.
        job->culling_objects_bounds = SDL_malloc(sizeof(float) * 6 * (size_t)SDL_max(1, job->mesh_count));

        for (int m = 0; m < job->mesh_count; m++)
        {
            float* b = &job->culling_objects_bounds[m * 6];
            b[0] = b[1] = b[2] = 1e30f;
            b[3] = b[4] = b[5] = -1e30f;

            for (int v = 0; v < job->meshes[m].vertex_count; v++)
            {
                V3 p = mesh_position(&job->meshes[m], (uint32_t)v);
                b[0] = SDL_min(b[0], p.x); b[1] = SDL_min(b[1], p.y); b[2] = SDL_min(b[2], p.z);
                b[3] = SDL_max(b[3], p.x); b[4] = SDL_max(b[4], p.y); b[5] = SDL_max(b[5], p.z);
            }
        }

        build_culling(job);
    }

    job->stage = SDL_GetAtomicInt(&job->cancel) ? "Cancelled" : "Done";
    DEBUG_LOG("[bake] %d texels, %d probes, %d triangles : %.1f s\n", job->texel_count, job->tree.bake_count, job->scene.triangle_count,
        (double)(SDL_GetTicks() - start) / 1000.0);

    SDL_SetAtomicInt(&job->finished, 1);
    return 0;
}

BakeJob* bake_start(const BakeMesh* meshes, int mesh_count, const BakeLight* lights, int light_count, const BakeVolume* volumes, int volume_count,
    const BakeSettings* settings)
{
    BakeJob* job = SDL_calloc(1, sizeof(BakeJob));
    job->scene.settings = *settings;
    job->scene.settings.samples = SDL_max(1, settings->samples);
    job->scene.settings.bounces = SDL_clamp(settings->bounces, 1, 8);
    job->scene.settings.probe_rays = SDL_max(16, settings->probe_rays);
    job->scene.settings.page_size = SDL_clamp(settings->page_size, 128, 8192);
    job->scene.settings.texels_per_meter = SDL_max(0.05f, settings->texels_per_meter);

    // Copies : the scene may change while the bake runs.
    job->meshes = SDL_calloc((size_t)SDL_max(1, mesh_count), sizeof(BakeMesh));
    job->mesh_count = mesh_count;

    for (int m = 0; m < mesh_count; m++)
    {
        BakeMesh* copy = &job->meshes[m];
        *copy = meshes[m];
        copy->vertices = SDL_malloc(sizeof(MeshVertex) * (size_t)SDL_max(1, meshes[m].vertex_count));
        SDL_memcpy((void*)copy->vertices, meshes[m].vertices, sizeof(MeshVertex) * (size_t)meshes[m].vertex_count);
        copy->indices = SDL_malloc(sizeof(uint32_t) * (size_t)SDL_max(1, meshes[m].index_count));
        SDL_memcpy((void*)copy->indices, meshes[m].indices, sizeof(uint32_t) * (size_t)meshes[m].index_count);

        if (meshes[m].vertex_charts)
        {
            copy->vertex_charts = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, meshes[m].vertex_count));
            SDL_memcpy((void*)copy->vertex_charts, meshes[m].vertex_charts, sizeof(int) * (size_t)meshes[m].vertex_count);
        }

        if (meshes[m].parts && meshes[m].part_count > 0)
        {
            copy->parts = SDL_malloc(sizeof(BakePart) * (size_t)meshes[m].part_count);
            SDL_memcpy((void*)copy->parts, meshes[m].parts, sizeof(BakePart) * (size_t)meshes[m].part_count);
        }
        else
        {
            copy->parts = NULL;
            copy->part_count = 0;
        }
    }

    job->scene.lights = SDL_malloc(sizeof(BakeLight) * (size_t)SDL_max(1, light_count));
    job->scene.light_clearance = SDL_calloc((size_t)SDL_max(1, light_count), sizeof(float));
    SDL_memcpy(job->scene.lights, lights, sizeof(BakeLight) * (size_t)light_count);
    job->scene.light_count = light_count;

    job->volumes = SDL_malloc(sizeof(BakeVolume) * (size_t)SDL_max(1, volume_count));
    job->volume_count = SDL_max(0, volume_count);

    for (int i = 0; i < volume_count; i++)
    {
        job->volumes[i] = volumes[i];
    }

    for (int i = 0; i < light_count && !job->scene.sun && settings->sun_shadows && settings->lightmaps; i++)
    {
        if (lights[i].type == BAKE_LIGHT_DIRECTIONAL && lights[i].static_shadows)
        {
            job->scene.sun = &job->scene.lights[i];
        }
    }

    job->result = SDL_calloc(1, sizeof(BakeResult));
    job->result->objects = SDL_calloc((size_t)SDL_max(1, mesh_count), sizeof(ObjectEntry));
    job->result->object_count = mesh_count;
    job->result->page_size = job->scene.settings.page_size; // even without any page : bake_load() checks it

    for (int m = 0; m < mesh_count; m++)
    {
        job->result->objects[m].key = meshes[m].key;
        job->result->objects[m].vertex_count = meshes[m].vertex_count;
    }

    if (job->scene.sun)
    {
        job->result->has_sun = 1;

        for (int c = 0; c < 3; c++)
        {
            job->result->sun_direction[c] = -job->scene.sun->direction[c];
        }
    }

    job->stage = "Starting";
    job->thread = SDL_CreateThread(bake_thread, "bake", job);

    if (!job->thread)
    {
        bake_thread(job);
    }

    return job;
}

float bake_progress(const BakeJob* job, const char** out_stage)
{
    if (out_stage)
    {
        *out_stage = job->stage;
    }

    if (SDL_GetAtomicInt((SDL_AtomicInt*)&job->finished))
    {
        return 1.0f;
    }

    Work* work = job->work;
    float within = work && work->count > 0 ? (float)SDL_GetAtomicInt(&work->done) / (float)work->count : 0.0f;
    return SDL_clamp(job->stage_base + job->stage_span * within, 0.0f, 1.0f);
}

int bake_done(const BakeJob* job)
{
    return SDL_GetAtomicInt((SDL_AtomicInt*)&job->finished);
}

void bake_cancel(BakeJob* job)
{
    SDL_SetAtomicInt(&job->cancel, 1);
}

BakeResult* bake_finish(BakeJob* job)
{
    if (job->thread)
    {
        SDL_WaitThread(job->thread, NULL);
    }

    BakeResult* result = SDL_GetAtomicInt(&job->cancel) ? NULL : job->result;

    if (!result)
    {
        bake_free(job->result);
    }

    for (int m = 0; m < job->mesh_count; m++)
    {
        SDL_free((void*)job->meshes[m].vertices);
        SDL_free((void*)job->meshes[m].indices);
        SDL_free((void*)job->meshes[m].vertex_charts);
        SDL_free((void*)job->meshes[m].parts);
    }

    SDL_free(job->meshes);
    SDL_free(job->scene.lights);
    SDL_free(job->volumes);
    SDL_free(job->probe_volumes);
    SDL_free(job->scene.light_clearance);
    SDL_free(job->scene.triangles);
    SDL_free(job->scene.nodes);
    SDL_free(job->texels);
    free_tree(&job->tree);
    SDL_free(job->culling_objects_bounds);
    SDL_free(job);

    return result;
}

// --- Files ----------------------------------------------------------------------------------------

typedef struct
{
    uint8_t* data;
    size_t size;
    size_t capacity;
    size_t read;
    int failed;
} Stream;

static void put(Stream* s, const void* data, size_t size)
{
    if (s->size + size > s->capacity)
    {
        s->capacity = SDL_max(s->capacity * 2, s->size + size + 4096);
        s->data = SDL_realloc(s->data, s->capacity);
    }

    SDL_memcpy(s->data + s->size, data, size);
    s->size += size;
}

static void put_u32(Stream* s, uint32_t value)
{
    put(s, &value, sizeof(value));
}

static void get(Stream* s, void* out, size_t size)
{
    if (s->failed || s->read + size > s->size)
    {
        s->failed = 1;
        SDL_memset(out, 0, size);
        return;
    }

    SDL_memcpy(out, s->data + s->read, size);
    s->read += size;
}

static uint32_t get_u32(Stream* s)
{
    uint32_t value = 0;
    get(s, &value, sizeof(value));
    return value;
}

int bake_save(const BakeResult* result, const char* path)
{
    Stream s;
    SDL_zero(s);
    put(&s, FILE_MAGIC, 8);

    put_u32(&s, (uint32_t)result->page_size);
    put_u32(&s, (uint32_t)result->page_count);
    put(&s, result->pages, (size_t)result->page_count * (size_t)result->page_size * (size_t)result->page_size * 4 * sizeof(uint16_t));

    put_u32(&s, (uint32_t)result->object_count);

    for (int i = 0; i < result->object_count; i++)
    {
        const ObjectEntry* entry = &result->objects[i];
        put_u32(&s, entry->key);
        put_u32(&s, (uint32_t)entry->vertex_count);
        put_u32(&s, entry->uvs ? (uint32_t)entry->part_count : 0u);

        if (entry->uvs)
        {
            put(&s, entry->part_pages, sizeof(int) * (size_t)entry->part_count);
            put(&s, entry->uvs, sizeof(float) * 2 * (size_t)entry->vertex_count);
        }
    }

    put_u32(&s, (uint32_t)result->has_sun);
    put(&s, result->sun_direction, sizeof(result->sun_direction));

    put_u32(&s, (uint32_t)result->has_probes);

    if (result->has_probes)
    {
        put(&s, &result->probes, sizeof(result->probes));
        put(&s, result->probe_data, result->probes.size);
    }

    put_u32(&s, (uint32_t)result->has_culling);

    if (result->has_culling)
    {
        put(&s, result->culling_origin, sizeof(result->culling_origin));
        put(&s, &result->culling_cell, sizeof(result->culling_cell));
        put(&s, result->culling_cells, sizeof(result->culling_cells));
        put_u32(&s, (uint32_t)result->culling_objects);
        put(&s, result->culling_bits, (size_t)result->culling_cells[0] * (size_t)result->culling_cells[1] * (size_t)result->culling_cells[2] *
            (size_t)((result->culling_objects + 7) / 8));
    }

    put_u32(&s, (uint32_t)result->reflection_probe_count);

    for (int i = 0; i < result->reflection_probe_count; i++)
    {
        const BakeReflectionProbe* probe = &result->reflection_probes[i];
        put_u32(&s, probe->key);
        put(&s, probe->position, sizeof(probe->position));
        put(&s, probe->box_min, sizeof(probe->box_min));
        put(&s, probe->box_max, sizeof(probe->box_max));
        put(&s, &probe->blend, sizeof(probe->blend));
        put_u32(&s, (uint32_t)probe->width);
        put_u32(&s, (uint32_t)probe->height);
        put(&s, probe->pixels, (size_t)probe->width * (size_t)probe->height * 4 * sizeof(uint16_t));
    }

    put_u32(&s, (uint32_t)result->probes_cover);

    int saved = SDL_SaveFile(path, s.data, s.size);
    SDL_free(s.data);

    if (!saved)
    {
        printf("Could not save the baked lighting '%s': %s\n", path, SDL_GetError());
    }

    return saved;
}

// BakeProbeVolume, as files before PIRBAKE3 have it.
typedef struct
{
    const void* data;
    uint32_t size;
    float origin[3];
    float cell_size;
    int cells[3];
    uint32_t offsets[3];
} OldProbeVolume;

static int valid_probe_volume(const BakeProbeVolume* volume)
{
    uint64_t roots = 1;

    for (int a = 0; a < 3; a++)
    {
        if (volume->cells[a] < 1 || volume->cells[a] > MAX_BRICKS)
        {
            return 0;
        }

        roots = SDL_min(roots * (uint64_t)volume->cells[a], (uint64_t)MAX_BRICKS + 1);
    }

    return volume->levels >= 1 && volume->levels <= BAKE_MAX_PROBE_LEVELS && volume->spacing > 0.0f && volume->size <= (1u << 30) &&
        roots <= MAX_BRICKS && volume->blocks_offset == roots * 8u && volume->probes_offset >= volume->blocks_offset && volume->probes_offset <= volume->size;
}

BakeResult* bake_load(const char* path)
{
    Stream s;
    SDL_zero(s);
    s.data = SDL_LoadFile(path, &s.size);

    if (!s.data)
    {
        return NULL;
    }

    char magic[8];
    get(&s, magic, 8);

    int version = s.failed ? 0 : SDL_memcmp(magic, FILE_MAGIC, 8) == 0 ? 3 : SDL_memcmp(magic, FILE_MAGIC_V2, 8) == 0 ? 2 : SDL_memcmp(magic, FILE_MAGIC_V1, 8) == 0 ? 1 : 0;

    if (version == 0)
    {
        SDL_free(s.data);
        return NULL;
    }

    BakeResult* result = SDL_calloc(1, sizeof(BakeResult));
    result->page_size = (int)get_u32(&s);
    result->page_count = (int)get_u32(&s);

    size_t page_bytes = (size_t)result->page_count * (size_t)result->page_size * (size_t)result->page_size * 4 * sizeof(uint16_t);

    if (result->page_size <= 0 || result->page_size > 8192 || result->page_count < 0 || result->page_count > 256)
    {
        s.failed = 1;
    }
    else
    {
        result->pages = SDL_malloc(SDL_max(page_bytes, 1));
        get(&s, result->pages, page_bytes);
    }

    result->object_count = s.failed ? 0 : (int)get_u32(&s);

    if (result->object_count < 0 || result->object_count > 1 << 20)
    {
        s.failed = 1;
        result->object_count = 0;
    }

    result->objects = SDL_calloc((size_t)SDL_max(1, result->object_count), sizeof(ObjectEntry));

    for (int i = 0; i < result->object_count && !s.failed; i++)
    {
        ObjectEntry* entry = &result->objects[i];
        entry->key = get_u32(&s);
        entry->vertex_count = (int)get_u32(&s);

        // Version 1 : one page for the whole object, -1 for none.
        int part_count = (int)get_u32(&s);
        int single_page = part_count;

        if (version == 1)
        {
            part_count = single_page >= 0 ? 1 : 0;
        }

        if (part_count < 0 || part_count > (1 << 16) || entry->vertex_count < 0 || entry->vertex_count >= (1 << 26))
        {
            s.failed = 1;
            break;
        }

        if (part_count > 0)
        {
            entry->part_count = part_count;
            entry->part_pages = SDL_malloc(sizeof(int) * (size_t)part_count);

            if (version == 1)
            {
                entry->part_pages[0] = single_page;
            }
            else
            {
                get(&s, entry->part_pages, sizeof(int) * (size_t)part_count);
            }

            entry->uvs = SDL_malloc(sizeof(float) * 2 * (size_t)SDL_max(1, entry->vertex_count));
            get(&s, entry->uvs, sizeof(float) * 2 * (size_t)entry->vertex_count);
        }
    }

    if (version >= 2 && !s.failed)
    {
        result->has_sun = (int)get_u32(&s);
        get(&s, result->sun_direction, sizeof(result->sun_direction));
    }

    result->has_probes = s.failed ? 0 : (int)get_u32(&s);

    if (result->has_probes && version < 3)
    {
        // Another layout : skipped, everything else in the file is still good.
        OldProbeVolume old;
        get(&s, &old, sizeof(old));
        s.failed |= old.size > s.size - s.read;
        s.read += s.failed ? 0 : old.size;
        result->has_probes = 0;
        printf("The baked lighting '%s' has probes in an older format : bake again to get them back.\n", path);
    }

    if (result->has_probes)
    {
        get(&s, &result->probes, sizeof(result->probes));

        if (!valid_probe_volume(&result->probes))
        {
            s.failed = 1;
        }
        else
        {
            result->probe_data = SDL_malloc(SDL_max(result->probes.size, 1u));
            get(&s, result->probe_data, result->probes.size);
        }
    }

    result->has_culling = s.failed ? 0 : (int)get_u32(&s);

    if (result->has_culling)
    {
        get(&s, result->culling_origin, sizeof(result->culling_origin));
        get(&s, &result->culling_cell, sizeof(result->culling_cell));
        get(&s, result->culling_cells, sizeof(result->culling_cells));
        result->culling_objects = (int)get_u32(&s);
        size_t bytes = (size_t)result->culling_cells[0] * (size_t)result->culling_cells[1] * (size_t)result->culling_cells[2] *
            (size_t)((result->culling_objects + 7) / 8);

        if (bytes > (1u << 28))
        {
            s.failed = 1;
        }
        else
        {
            result->culling_bits = SDL_malloc(SDL_max(bytes, 1));
            get(&s, result->culling_bits, bytes);
        }
    }

    // Reflection probes : files from before they existed simply end here.
    if (!s.failed && s.read < s.size)
    {
        int count = (int)get_u32(&s);

        if (count < 0 || count > 1024)
        {
            s.failed = 1;
        }

        result->reflection_probes = SDL_calloc((size_t)SDL_max(1, count), sizeof(BakeReflectionProbe));

        for (int i = 0; i < count && !s.failed; i++)
        {
            BakeReflectionProbe* probe = &result->reflection_probes[i];
            probe->key = get_u32(&s);
            get(&s, probe->position, sizeof(probe->position));
            get(&s, probe->box_min, sizeof(probe->box_min));
            get(&s, probe->box_max, sizeof(probe->box_max));
            get(&s, &probe->blend, sizeof(probe->blend));
            probe->width = (int)get_u32(&s);
            probe->height = (int)get_u32(&s);

            if (probe->width <= 0 || probe->height <= 0 || probe->width > 8192 || probe->height > 8192)
            {
                s.failed = 1;
                break;
            }

            size_t bytes = (size_t)probe->width * (size_t)probe->height * 4 * sizeof(uint16_t);
            uint16_t* pixels = SDL_malloc(bytes);
            get(&s, pixels, bytes);
            probe->pixels = pixels;
            result->reflection_probe_count = i + 1;
        }
    }

    // As do those from before the volumes : their probes are all around the scene.
    result->probes_cover = 1;

    if (!s.failed && s.read < s.size)
    {
        result->probes_cover = get_u32(&s) != 0;
    }

    SDL_free(s.data);

    if (s.failed)
    {
        printf("The baked lighting '%s' is damaged : ignored.\n", path);
        bake_free(result);
        return NULL;
    }

    if (result->has_probes)
    {
        result->probes.data = result->probe_data;
    }

    return result;
}

void bake_free(BakeResult* result)
{
    if (!result)
    {
        return;
    }

    for (int i = 0; i < result->object_count; i++)
    {
        SDL_free(result->objects[i].uvs);
        SDL_free(result->objects[i].part_pages);
    }

    for (int i = 0; i < result->reflection_probe_count; i++)
    {
        SDL_free((void*)result->reflection_probes[i].pixels);
    }

    SDL_free(result->reflection_probes);
    SDL_free(result->objects);
    SDL_free(result->pages);
    SDL_free(result->probe_data);
    SDL_free(result->culling_bits);
    SDL_free(result);
}

BakeResult* bake_empty(void)
{
    BakeResult* result = SDL_calloc(1, sizeof(BakeResult));
    result->page_size = 256;
    result->objects = SDL_calloc(1, sizeof(ObjectEntry));
    result->pages = SDL_calloc(1, sizeof(uint16_t));
    return result;
}

void bake_set_reflection_probe(BakeResult* result, const BakeReflectionProbe* probe)
{
    int index = -1;

    for (int i = 0; i < result->reflection_probe_count; i++)
    {
        if (result->reflection_probes[i].key == probe->key)
        {
            index = i;
            SDL_free((void*)result->reflection_probes[i].pixels);
        }
    }

    if (index < 0)
    {
        result->reflection_probes = SDL_realloc(result->reflection_probes, sizeof(BakeReflectionProbe) * (size_t)(result->reflection_probe_count + 1));
        index = result->reflection_probe_count++;
    }

    size_t bytes = (size_t)probe->width * (size_t)probe->height * 4 * sizeof(uint16_t);
    uint16_t* pixels = SDL_malloc(bytes);
    SDL_memcpy(pixels, probe->pixels, bytes);
    result->reflection_probes[index] = *probe;
    result->reflection_probes[index].pixels = pixels;
}

int bake_reflection_probe_count(const BakeResult* result)
{
    return result->reflection_probe_count;
}

const BakeReflectionProbe* bake_reflection_probe(const BakeResult* result, int index)
{
    return &result->reflection_probes[index];
}

int bake_page_count(const BakeResult* result)
{
    return result->page_count;
}

int bake_page_size(const BakeResult* result)
{
    return result->page_size;
}

const uint16_t* bake_page_pixels(const BakeResult* result, int page)
{
    return &result->pages[(size_t)page * (size_t)result->page_size * (size_t)result->page_size * 4];
}

static int find_object(const BakeResult* result, uint32_t key)
{
    for (int i = 0; i < result->object_count; i++)
    {
        if (result->objects[i].key == key)
        {
            return i;
        }
    }

    return -1;
}

int bake_object_lightmap(const BakeResult* result, uint32_t key, int vertex_count, const float** out_uvs, const int** out_part_pages,
    int* out_part_count)
{
    int i = find_object(result, key);

    if (i < 0 || !result->objects[i].uvs || result->objects[i].vertex_count != vertex_count)
    {
        return 0;
    }

    *out_uvs = result->objects[i].uvs;
    *out_part_pages = result->objects[i].part_pages;
    *out_part_count = result->objects[i].part_count;
    return 1;
}

int bake_sun_shadows(const BakeResult* result, float out_direction[3])
{
    if (!result->has_sun)
    {
        return 0;
    }

    SDL_memcpy(out_direction, result->sun_direction, sizeof(result->sun_direction));
    return 1;
}

int bake_probes_cover_scene(const BakeResult* result)
{
    return result->probes_cover;
}

int bake_probe_volume(const BakeResult* result, BakeProbeVolume* out_volume)
{
    if (!result->has_probes)
    {
        return 0;
    }

    *out_volume = result->probes;
    out_volume->data = result->probe_data;
    return 1;
}

typedef struct
{
    const BakeProbeVolume* volume;
    const uint8_t* data;
    BakeProbePoint* probes;
    BakeProbeBrick* bricks;
    int probe_count;
    int brick_count;
} LayoutWalk;

static void walk_brick(LayoutWalk* walk, uint32_t brick, uint32_t block, const float corner[3], int level)
{
    const BakeProbeVolume* volume = walk->volume;
    float spacing = volume->spacing * (float)level_step[level];

    if (brick == NO_BRICK || volume->probes_offset + ((uint64_t)brick + 1) * BRICK_PROBES * PROBE_BYTES > volume->size)
    {
        return;
    }

    // Its probes around the intervals that no finer brick covers.
    uint8_t used[BRICK_PROBES] = { 0 };
    int any_used = 0;

    for (int i = 0; i < BRICK_CHILDREN; i++)
    {
        int cell[3] = { i % 3, i / 3 % 3, i / 9 };
        uint64_t reference = volume->blocks_offset + ((uint64_t)block * BRICK_CHILDREN + (uint64_t)i) * 8u;

        if (level > 0 && block != NO_BRICK && reference + 8u <= volume->probes_offset)
        {
            uint32_t child[2];
            SDL_memcpy(child, walk->data + reference, sizeof(child));

            if (child[0] != NO_BRICK)
            {
                const float position[3] = { corner[0] + (float)cell[0] * spacing, corner[1] + (float)cell[1] * spacing, corner[2] + (float)cell[2] * spacing };
                walk_brick(walk, child[0], child[1], position, level - 1);
                continue;
            }
        }

        for (int c = 0; c < 8; c++)
        {
            used[((cell[2] + (c >> 2)) * 4 + cell[1] + ((c >> 1) & 1)) * 4 + cell[0] + (c & 1)] = 1;
        }

        any_used = 1;
    }

    if (!any_used)
    {
        return;
    }

    if (walk->bricks)
    {
        BakeProbeBrick* out = &walk->bricks[walk->brick_count];
        SDL_memcpy(out->corner, corner, sizeof(out->corner));
        out->level = (uint32_t)level;
    }

    walk->brick_count++;

    for (int p = 0; p < BRICK_PROBES; p++)
    {
        if (!used[p])
        {
            continue;
        }

        if (walk->probes)
        {
            BakeProbePoint* out = &walk->probes[walk->probe_count];
            out->position[0] = corner[0] + (float)(p % 4) * spacing;
            out->position[1] = corner[1] + (float)(p / 4 % 4) * spacing;
            out->position[2] = corner[2] + (float)(p / 16) * spacing;
            out->probe = (brick * BRICK_PROBES + (uint32_t)p) | (uint32_t)level << 30;
        }

        walk->probe_count++;
    }
}

int bake_probe_layout(const BakeResult* result, BakeProbePoint* out_probes, int* out_probe_count, BakeProbeBrick* out_bricks, int* out_brick_count)
{
    *out_probe_count = 0;
    *out_brick_count = 0;

    if (!result->has_probes)
    {
        return 0;
    }

    const BakeProbeVolume* volume = &result->probes;
    LayoutWalk walk = { volume, result->probe_data, out_probes, out_bricks, 0, 0 };
    float size = volume->spacing * (float)level_step[volume->levels];

    for (int c = 0; c < volume->cells[0] * volume->cells[1] * volume->cells[2]; c++)
    {
        int cell[3] = { c % volume->cells[0], c / volume->cells[0] % volume->cells[1], c / (volume->cells[0] * volume->cells[1]) };
        float corner[3];
        uint32_t reference[2];

        for (int a = 0; a < 3; a++)
        {
            corner[a] = volume->origin[a] + (float)cell[a] * size;
        }

        SDL_memcpy(reference, result->probe_data + (size_t)c * 8, sizeof(reference));
        walk_brick(&walk, reference[0], reference[1], corner, volume->levels - 1);
    }

    *out_probe_count = walk.probe_count;
    *out_brick_count = walk.brick_count;
    return 1;
}

int bake_object_visible(const BakeResult* result, uint32_t key, const float point[3])
{
    if (!result->has_culling)
    {
        return 1;
    }

    int cell[3];

    for (int a = 0; a < 3; a++)
    {
        cell[a] = (int)SDL_floorf((point[a] - result->culling_origin[a]) / result->culling_cell);

        if (cell[a] < 0 || cell[a] >= result->culling_cells[a])
        {
            return 1;
        }
    }

    int object = find_object(result, key);

    if (object < 0 || object >= result->culling_objects)
    {
        return 1;
    }

    size_t index = ((size_t)cell[2] * (size_t)result->culling_cells[1] + (size_t)cell[1]) * (size_t)result->culling_cells[0] + (size_t)cell[0];
    const uint8_t* bits = &result->culling_bits[index * (size_t)((result->culling_objects + 7) / 8)];

    return (bits[object >> 3] >> (object & 7)) & 1;
}
