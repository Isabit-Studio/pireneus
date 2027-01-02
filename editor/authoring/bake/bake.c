// Baked lighting and visibility (bake.h) : a BVH over the static triangles, then path tracing, on every
// core, for the lightmaps' texels and the probes, and visibility rays for occlusion culling. Where the
// graphics card traces the texels' and the probes' rays instead (bake_gpu.c), everything before and after is
// still done here.

#include "bake/bake_internal.h"

#include <stdio.h>
#include <stdlib.h>

#include "renderer/render3d/half_float.h"
#include "debug.h"

#define LEAF_SIZE 4
#define SAH_BINS 16
#define DENOISE_PASSES 3
#define FIREFLY_LIMIT 8.0
#define FIXTURE_SIZE 0.3f // meters : a light shut in by geometry nearer than this is in its lamp
#define CHART_REACH 2.9f      // texels : how far from its triangles a chart's texels are baked, past the
                              // farthest that bicubic filtering reads (a diagonal, 2.83)
#define FOOTPRINT 1.5f        // how wide a texel's samples spread, in texels : one alone would leave slanted shadows' edges
                              // wobbling along the grid once sharpened (four times more than this), two would blur them
#define COVER_REACH 1.07f     // from a texel's center to its footprint's corners
#define SAMPLE_TRIES 4        // points drawn in a texel before settling for the surface's closest one
#define MIN_VALID 0.0625f     // a texel with fewer samples outside geometry takes its neighbors' light
#define FILL_PASSES 4         // texels : how far that light goes
#define HALO 0.25f            // how far sharpening may go past a texel's neighbors, relative to their range
#define CHART_ANGLES 48       // of a chart's edges, tried to lay it out along
#define MAX_BRICKS 131072     // 288 MB of probes
#define DILATION_PASSES 4
#define DILATED_VALIDITY 0.002f
#define CULLING_RAYS 48

// An orthonormal basis around n (Duff et al.).
static void basis(V3 n, V3* t, V3* b)
{
    float sign = n.z >= 0.0f ? 1.0f : -1.0f;
    float a = -1.0f / (sign + n.z);
    float c = n.x * n.y * a;
    *t = v3(1.0f + sign * n.x * n.x * a, sign * c, -sign * n.x);
    *b = v3(c, sign + n.y * n.y * a, -n.y);
}

// A direction around n, with a probability in proportion to its cosine, from two numbers in [0, 1).
static V3 cosine_direction(V3 n, float u1, float u2)
{
    float radius = SDL_sqrtf(u1);
    float phi = 2.0f * PI_F * u2;
    V3 t, b;
    basis(n, &t, &b);
    return normalize(add(add(mul(t, radius * SDL_cosf(phi)), mul(b, radius * SDL_sinf(phi))), mul(n, SDL_sqrtf(SDL_max(0.0f, 1.0f - u1)))));
}

static V3 cosine_sample(V3 n, Random* r)
{
    float u1 = random_float(r);
    float u2 = random_float(r);
    return cosine_direction(n, u1, u2);
}

// --- Texels' samples
//
// A texel's samples are as evenly spread as they can be, over its surface, the directions they look in and
// the sun's disk alike : points of Sobol's sequence, shuffled and scrambled differently for each texel
// (Burley, "Practical Hash-based Owen Scrambling", 2020). With as many rays, several times less noise than
// random numbers. Mirrored in lightmapper.slang.

static uint32_t hash_u32(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x21F0AAADu;
    x ^= x >> 15;
    x *= 0x735A2D97u;
    x ^= x >> 15;
    return x;
}

static uint32_t reverse_bits(uint32_t x)
{
    x = (x >> 1 & 0x55555555u) | (x & 0x55555555u) << 1;
    x = (x >> 2 & 0x33333333u) | (x & 0x33333333u) << 2;
    x = (x >> 4 & 0x0F0F0F0Fu) | (x & 0x0F0F0F0Fu) << 4;
    x = (x >> 8 & 0x00FF00FFu) | (x & 0x00FF00FFu) << 8;
    return x >> 16 | x << 16;
}

static uint32_t owen_scramble(uint32_t x, uint32_t seed)
{
    x = reverse_bits(x) + seed;
    x ^= x * 0x6C50B47Cu;
    x ^= x * 0xB82F1E52u;
    x ^= x * 0xC7AFE638u;
    x ^= x * 0x8D22F6E6u;
    return reverse_bits(x);
}

// The index-th of a texel's points in the unit square ; each `pair` of dimensions has its own.
static void sample_point(uint32_t index, uint32_t pair, uint32_t texel_seed, float out[2])
{
    uint32_t seed = hash_u32(texel_seed + pair * 0x9E3779B9u);
    index = owen_scramble(index, seed);
    uint32_t x = reverse_bits(index);
    uint32_t y = 0;

    for (uint32_t i = index, v = 1u << 31; i; i >>= 1, v ^= v >> 1)
    {
        y ^= i & 1u ? v : 0u;
    }

    out[0] = (float)(owen_scramble(x, hash_u32(seed + 1u)) >> 8) * (1.0f / 16777216.0f);
    out[1] = (float)(owen_scramble(y, hash_u32(seed + 2u)) >> 8) * (1.0f / 16777216.0f);
}

// --- The scene's triangles and their BVH ---------------------------------------------------------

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

// `depth` : how many nodes there are above this one.
static int build_node(Scene* scene, int node_index, int first, int count, int depth)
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

    // The stacks that go through the tree have a size : where it's so deep already that halving what's left
    // just fits, it's halved.
    int halvings = 0;

    while (count >> halvings > LEAF_SIZE / 2)
    {
        halvings++;
    }

    for (int a = 0; a < 3 && depth + halvings < MAX_BVH_DEPTH; a++)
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

    return build_node(scene, left, first, middle - first, depth + 1) && build_node(scene, left + 1, middle, first + count - middle, depth + 1);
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

static V3 inverse_direction(V3 direction)
{
    return v3(1.0f / (SDL_fabsf(direction.x) > 1e-12f ? direction.x : 1e-12f),
        1.0f / (SDL_fabsf(direction.y) > 1e-12f ? direction.y : 1e-12f),
        1.0f / (SDL_fabsf(direction.z) > 1e-12f ? direction.z : 1e-12f));
}

// A hit closer than `hit`, among a scene's own triangles ; with `any`, whether there's one that occludes.
static int trace_triangles(const Scene* scene, V3 origin, V3 direction, int any, Hit* hit_closest)
{
    if (scene->node_count == 0)
    {
        return 0;
    }

    V3 inverse = inverse_direction(direction);

    int stack[MAX_BVH_DEPTH + 2];
    int top = 0;
    stack[top++] = 0;
    int found = 0;
    Hit best = *hit_closest;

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
                    best.place = -1;
                    found = 1;
                }
            }

            continue;
        }

        // The nearer child is visited first.
        float t_left, t_right;
        int left_hit = ray_box(origin, inverse, &scene->nodes[node->first], best.t, &t_left);
        int right_hit = ray_box(origin, inverse, &scene->nodes[node->first + 1], best.t, &t_right);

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

    *hit_closest = best;
    return found;
}

static V3 transform_direction(const float m[12], V3 d)
{
    return v3(m[0] * d.x + m[1] * d.y + m[2] * d.z, m[4] * d.x + m[5] * d.y + m[6] * d.z, m[8] * d.x + m[9] * d.y + m[10] * d.z);
}

// The same among the crowds : through the tree of their places, then each one's own. Distances along a ray are the same in
// its space, where the direction isn't one meter long any more.
static int trace_places(const Scene* scene, V3 origin, V3 direction, int any, Hit* closest)
{
    const Scene* tree = scene->place_tree;
    V3 inverse = inverse_direction(direction);
    int stack[MAX_BVH_DEPTH + 2];
    int top = 0;
    stack[top++] = 0;
    int found = 0;

    while (top > 0)
    {
        const Node* node = &tree->nodes[stack[--top]];
        float entry;

        if (!ray_box(origin, inverse, node, closest->t, &entry))
        {
            continue;
        }

        for (int i = node->first; node->count > 0 && i < node->first + node->count; i++)
        {
            const Place* place = &scene->places[i];
            const float start[3] = { origin.x, origin.y, origin.z };

            if (trace_triangles(&scene->crowds[place->crowd], transform_point(place->to_local, start), transform_direction(place->to_local, direction), any, closest))
            {
                closest->place = i;
                found = 1;

                if (any)
                {
                    return 1;
                }
            }
        }

        if (node->count == 0)
        {
            float t_left, t_right;
            int left_hit = ray_box(origin, inverse, &tree->nodes[node->first], closest->t, &t_left);
            int right_hit = ray_box(origin, inverse, &tree->nodes[node->first + 1], closest->t, &t_right);
            int left_last = left_hit && right_hit && t_left >= t_right;

            if (left_last)
            {
                stack[top++] = node->first;
            }

            if (right_hit)
            {
                stack[top++] = node->first + 1;
            }

            if (left_hit && !left_last)
            {
                stack[top++] = node->first;
            }
        }
    }

    return found;
}

// The closest hit, or with `any`, whether something that occludes is closer than max_t.
static int trace(const Scene* scene, V3 origin, V3 direction, float max_t, int any, Hit* out_hit)
{
    Hit best = { max_t, 0.0f, 0.0f, -1, -1 };
    int found = trace_triangles(scene, origin, direction, any, &best);

    if (scene->place_tree && !(found && any))
    {
        found |= trace_places(scene, origin, direction, any, &best);
    }

    if (found && out_hit)
    {
        *out_hit = best;
    }

    return found;
}

// The triangle that was hit, and its normal in the world.
static const Triangle* hit_surface(const Scene* scene, const Hit* hit, V3* out_normal)
{
    if (hit->place < 0)
    {
        *out_normal = scene->triangles[hit->triangle].normal;
        return &scene->triangles[hit->triangle];
    }

    const Place* place = &scene->places[hit->place];
    const Triangle* t = &scene->crowds[place->crowd].triangles[hit->triangle];
    const float* m = place->normals;
    V3 n = t->normal;
    *out_normal = normalize(v3(m[0] * n.x + m[1] * n.y + m[2] * n.z, m[3] * n.x + m[4] * n.y + m[5] * n.z, m[6] * n.x + m[7] * n.y + m[8] * n.z));
    return t;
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

// Irradiance / PI from the lights, on a surface : all of them, or only the baked ones. `origin` : where the
// rays start, just off it.
static V3 direct_light(const Scene* scene, V3 origin, V3 n, int baked_only)
{
    V3 total = v3(0.0f, 0.0f, 0.0f);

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
    V3 origin = add(p, mul(n, RAY_OFFSET));

    if (!light_unshadowed(&scene->lights[chosen], origin, &irradiance, &L, &distance) ||
        trace(scene, origin, L, distance - scene->light_clearance[chosen], 1, NULL))
    {
        return v3(0.0f, 0.0f, 0.0f);
    }

    return mul(irradiance, SDL_max(dot(n, L), 0.0f) / PI_F * total / weights[chosen]);
}

// The radiance coming back along a ray : the sky, or what a diffuse surface sends back, its own direct
// light and, with bounces left, one more sample of its indirect light. `sky` (may be NULL), zero before :
// how much of the sky's radiance comes back, along the same path. `out_inside` (may be NULL) : whether the
// ray met the back of a surface, which is to say that it started inside geometry.
static V3 radiance(const Scene* scene, V3 origin, V3 direction, int bounces, Random* random, V3* sky, int* out_inside)
{
    Hit hit;
    const Triangle* t = NULL;
    V3 n = v3(0.0f, 0.0f, 0.0f);

    for (int layer = 0;; layer++)
    {
        if (!trace(scene, origin, direction, 1e30f, 0, &hit))
        {
            if (sky)
            {
                *sky = v3(1.0f, 1.0f, 1.0f);
            }

            return sky_radiance(scene, direction);
        }

        t = hit_surface(scene, &hit, &n);

        if (t->see_through <= 0.0f)
        {
            break;
        }

        // Leaves : both of their sides are the outside, and some of the light goes on between them.
        n = dot(n, direction) > 0.0f ? mul(n, -1.0f) : n;

        if (layer == MAX_LAYERS || random_float(random) >= t->see_through)
        {
            break;
        }

        origin = add(origin, mul(direction, hit.t + 1e-4f));
    }

    if (dot(n, direction) > 0.0f)
    {
        if (out_inside)
        {
            *out_inside = 1;
        }

        return v3(0.0f, 0.0f, 0.0f);
    }

    float w = 1.0f - hit.u - hit.v;
    V3 albedo = add(add(mul(t->albedo[0], w), mul(t->albedo[1], hit.u)), mul(t->albedo[2], hit.v));
    V3 p = add(origin, mul(direction, hit.t));
    V3 light = scene->light_count <= 64 ? sampled_direct_light(scene, p, n, random) : direct_light(scene, add(p, mul(n, RAY_OFFSET)), n, 0);

    if (bounces > 0)
    {
        V3 next = cosine_sample(n, random);
        light = add(light, radiance(scene, add(p, mul(n, RAY_OFFSET)), next, bounces - 1, random, sky, NULL));
    }

    if (sky)
    {
        *sky = hadamard(albedo, *sky);
    }

    return add(t->emissive, hadamard(albedo, light));
}

// --- Parallel work ------------------------------------------------------------------------------

static int SDLCALL worker(void* data)
{
    Work* work = (Work*)data;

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

        Random random = random_seed((uint64_t)index + 1); // whichever thread does it, the same result
        work->function(work->context, index, &random);
        SDL_AddAtomicInt(&work->done, 1);
    }

    return 0;
}

// --- Jobs -----------------------------------------------------------------------------------------

void run_parallel(BakeJob* job, WorkFunction function, void* context, int count, const char* stage, float base, float span)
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

// No padding around the charts : their UVs run from the center of their first texel to (at most) that of
// their last, so filtering never reads outside them. A chart narrower than a texel one way is one texel
// that way, read at its center (a strip, or a dot) : such detail is most of a large modelled scene, and a
// padded texel or two of it would cost ten times as much.
void chart_size(Chart* chart, float density, int page)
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
int pack_charts(Chart** charts, int count, int page, Shelf* shelf)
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

int compare_charts(const void* a, const void* b)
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
    whole->see_through = 0.0f;
    *out_parts = whole;
    return 1;
}

uint32_t pack_normal(V3 n)
{
    float sum = SDL_fabsf(n.x) + SDL_fabsf(n.y) + SDL_fabsf(n.z);
    float x = n.x / SDL_max(sum, 1e-12f);
    float y = n.y / SDL_max(sum, 1e-12f);

    if (n.z < 0.0f)
    {
        float folded = (1.0f - SDL_fabsf(y)) * (x >= 0.0f ? 1.0f : -1.0f);
        y = (1.0f - SDL_fabsf(x)) * (y >= 0.0f ? 1.0f : -1.0f);
        x = folded;
    }

    return (uint32_t)((x * 0.5f + 0.5f) * 65535.0f + 0.5f) | (uint32_t)((y * 0.5f + 0.5f) * 65535.0f + 0.5f) << 16;
}

static V3 unpack_normal(uint32_t packed)
{
    float x = (float)(packed & 0xFFFFu) / 65535.0f * 2.0f - 1.0f;
    float y = (float)(packed >> 16) / 65535.0f * 2.0f - 1.0f;
    float z = 1.0f - SDL_fabsf(x) - SDL_fabsf(y);
    float fold = SDL_max(-z, 0.0f);
    return normalize(v3(x + (x >= 0.0f ? -fold : fold), y + (y >= 0.0f ? -fold : fold), z));
}

void texel_footprint(const SurfaceChart* chart, const Texel* texel, float out_lo[2], float out_hi[2])
{
    const int size[2] = { chart->width, chart->height };
    const int place[2] = { texel->x - chart->x, texel->y - chart->y };

    for (int a = 0; a < 2; a++)
    {
        float half = 0.5f * FOOTPRINT / chart->density;
        float center = chart->min[a] + (float)place[a] / chart->density;
        out_lo[a] = chart->min[a];
        out_hi[a] = chart->max[a];

        // The last texel may be centered past the chart's end : the end of the surface, then.
        if (size[a] > 1)
        {
            out_hi[a] = SDL_min(chart->max[a], center + half);
            out_lo[a] = SDL_max(chart->min[a], SDL_min(center - half, out_hi[a] - half));
        }
    }
}

typedef struct
{
    int texel;       // in its chart
    int triangle;    // in the chart
} TexelTriangle;

// What baking a chart's texels takes, kept from one chart to the next.
typedef struct
{
    float* best;     // per texel : how far the closest surface is
    Texel* found;
    TexelTriangle* covers;
    int cover_count;
    int cover_capacity;
    int* counts;
} ChartScratch;

static void* grow(void* array, int count, int needed, int* capacity, size_t size)
{
    if (count + needed <= *capacity)
    {
        return array;
    }

    *capacity = SDL_max(SDL_max(4096, count + needed), *capacity + *capacity / 2);
    return SDL_realloc(array, (size_t)*capacity * size);
}

// Where a chart's texels sample the surface : the closest point of its triangles to each texel's center, and
// all the triangles that the texel covers, where its samples go.
static void add_chart_texels(BakeJob* job, const Chart* chart, ChartScratch* scratch)
{
    const BakeMesh* mesh = &job->meshes[chart->mesh];
    int count = chart->width * chart->height;
    float reach = CHART_REACH / chart->density;
    float* best = scratch->best;
    Texel* found = scratch->found;
    int first_triangle = job->surface_triangle_count;

    SurfaceChart* surface = &job->surface_charts[job->surface_chart_count];
    surface->origin = chart->origin;
    surface->axes[0] = chart->u;
    surface->axes[1] = chart->v;
    surface->axes[2] = cross(chart->u, chart->v);
    SDL_memcpy(surface->min, chart->min, sizeof(surface->min));
    SDL_memcpy(surface->max, chart->max, sizeof(surface->max));
    surface->density = chart->density;
    surface->x = chart->x;
    surface->y = chart->y;
    surface->width = chart->width;
    surface->height = chart->height;

    for (int i = 0; i < count; i++)
    {
        best[i] = 1e30f;
        scratch->counts[i] = 0;
    }

    scratch->cover_count = 0;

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

        job->surface_triangles = grow(job->surface_triangles, job->surface_triangle_count, 1, &job->surface_triangle_capacity, sizeof(SurfaceTriangle));
        int added = job->surface_triangle_count++;
        SurfaceTriangle* surface_triangle = &job->surface_triangles[added];

        for (int k = 0; k < 3; k++)
        {
            V3 d = sub(p[k], chart->origin);

            for (int a = 0; a < 3; a++)
            {
                surface_triangle->corners[k][a] = dot(d, surface->axes[a]);
            }

            V3 normal = dot(n[k], n[k]) > 1e-12f ? normalize(n[k]) : face;
            surface_triangle->normals[k] = pack_normal(v3(dot(normal, surface->axes[0]), dot(normal, surface->axes[1]), dot(normal, surface->axes[2])));
        }

        const float* a = surface_triangle->corners[0];
        const float* b = surface_triangle->corners[1];
        const float* c = surface_triangle->corners[2];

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

                // The triangles it covers. Across a one texel wide axis it's as long as the chart : whatever its
                // footprint meets along the other one.
                float half = 0.5f * FOOTPRINT / chart->density;
                int covered = chart->width > 1 && chart->height > 1 ? d <= COVER_REACH / chart->density :
                    (chart->width == 1 || (lo[0] <= q[0] + half && hi[0] >= q[0] - half)) && (chart->height == 1 || (lo[1] <= q[1] + half && hi[1] >= q[1] - half));

                if (covered)
                {
                    scratch->covers = grow(scratch->covers, scratch->cover_count, 1, &scratch->cover_capacity, sizeof(TexelTriangle));
                    TexelTriangle cover = { i, added - first_triangle };
                    scratch->covers[scratch->cover_count++] = cover;
                    scratch->counts[i]++;
                }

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
                texel->first = added;
            }
        }
    }

    // Each texel's place in the list of triangles ; one that covers none has the closest.
    job->surface_entries = grow(job->surface_entries, job->surface_entry_count, scratch->cover_count + count, &job->surface_entry_capacity, sizeof(int));
    job->texels = grow(job->texels, job->texel_count, count, &job->texel_capacity, sizeof(Texel));

    for (int i = 0; i < count; i++)
    {
        if (best[i] >= 1e30f)
        {
            scratch->counts[i] = -1;
            continue;
        }

        Texel* texel = &job->texels[job->texel_count];
        *texel = found[i];
        texel->page = chart->page;
        texel->size = 1.0f / chart->density;
        texel->x = chart->x + i % chart->width;
        texel->y = chart->y + i / chart->width;
        texel->chart = job->surface_chart_count;
        texel->first = job->surface_entry_count;
        texel->count = SDL_max(1, scratch->counts[i]);
        job->surface_entries[texel->first] = found[i].first;
        job->surface_entry_count += texel->count;
        scratch->counts[i] = job->texel_count++;
    }

    int* filled = (int*)best; // as many, and done with

    for (int i = 0; i < count; i++)
    {
        filled[i] = 0;
    }

    for (int i = 0; i < scratch->cover_count; i++)
    {
        const TexelTriangle* cover = &scratch->covers[i];

        if (scratch->counts[cover->texel] >= 0)
        {
            const Texel* texel = &job->texels[scratch->counts[cover->texel]];
            job->surface_entries[texel->first + filled[cover->texel]++] = first_triangle + cover->triangle;
        }
    }

    // A texel over lots of tiny triangles : enough of them, evenly picked.
    for (int i = 0; i < count; i++)
    {
        Texel* texel = scratch->counts[i] >= 0 ? &job->texels[scratch->counts[i]] : NULL;

        if (texel && texel->count > MAX_TEXEL_TRIANGLES)
        {
            for (int k = 0; k < MAX_TEXEL_TRIANGLES; k++)
            {
                job->surface_entries[texel->first + k] = job->surface_entries[texel->first + (int)((long long)k * texel->count / MAX_TEXEL_TRIANGLES)];
            }

            texel->count = MAX_TEXEL_TRIANGLES;
        }
    }

    job->surface_chart_count++;
}

// How a chart is turned in its page, from its corners (x and y, three per triangle) : the smallest rectangle
// around it. One of its edges lies along one side of it, and its sides are then along the texels : walls and floors
// have straight edges, and shadows along them have no stairs. Only some of a large chart's edges are
// tried ; its principal axis is, always : a strip running diagonally would otherwise take a page's worth of
// empty rectangle.
static float chart_angle(const float* points, int count)
{
    double sum[2] = { 0.0, 0.0 };
    double moments[3] = { 0.0, 0.0, 0.0 };

    for (int i = 0; i < count; i++)
    {
        const float* q = &points[i * 2];
        sum[0] += q[0];
        sum[1] += q[1];
        moments[0] += (double)q[0] * q[0];
        moments[1] += (double)q[0] * q[1];
        moments[2] += (double)q[1] * q[1];
    }

    double mean[2] = { sum[0] / count, sum[1] / count };
    double cxx = moments[0] / count - mean[0] * mean[0];
    double cxy = moments[1] / count - mean[0] * mean[1];
    double cyy = moments[2] / count - mean[1] * mean[1];
    float best_angle = 0.5f * (float)SDL_atan2(2.0 * cxy, cxx - cyy);
    float best_area = 1e30f;
    int tries = SDL_min(count, CHART_ANGLES);

    for (int i = -1; i < tries; i++)
    {
        float angle = best_angle;

        if (i >= 0)
        {
            int k = (int)((int64_t)i * count / tries);
            const float* a = &points[k * 2];
            const float* b = &points[(k % 3 == 2 ? k - 2 : k + 1) * 2];
            angle = SDL_atan2f(b[1] - a[1], b[0] - a[0]);
        }

        float c = SDL_cosf(angle), s = SDL_sinf(angle);
        float lo[2] = { 1e30f, 1e30f }, hi[2] = { -1e30f, -1e30f };

        for (int p = 0; p < count; p++)
        {
            float x = points[p * 2] * c + points[p * 2 + 1] * s;
            float y = points[p * 2 + 1] * c - points[p * 2] * s;
            lo[0] = SDL_min(lo[0], x);
            hi[0] = SDL_max(hi[0], x);
            lo[1] = SDL_min(lo[1], y);
            hi[1] = SDL_max(hi[1], y);
        }

        float area = (hi[0] - lo[0]) * (hi[1] - lo[1]);

        if (area < best_area * 0.999f)
        {
            best_area = area;
            best_angle = angle;
        }
    }

    return best_angle;
}

Chart* gather_charts(const BakeMesh* meshes, int mesh_count, int* out_count)
{
    int chart_capacity = 0;
    int chart_count = 0;
    Chart* charts = NULL;

    // Their triangles, gathered by the chart of their first vertex, part by part (a part's charts all land on
    // one page : it's drawn with one texture).
    for (int m = 0; m < mesh_count; m++)
    {
        const BakeMesh* mesh = &meshes[m];
        BakePart whole;
        const BakePart* parts = NULL;
        int part_count = mesh_parts(mesh, &whole, &parts);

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

    // Each chart's plane, and what it spans there.
    float* points = NULL;
    int point_capacity = 0;

    for (int c = 0; c < chart_count; c++)
    {
        Chart* chart = &charts[c];
        const BakeMesh* mesh = &meshes[chart->mesh];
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

        // Its corners on that plane.
        int corners = chart->triangle_count * 3;

        if (corners > point_capacity)
        {
            point_capacity = SDL_max(corners, point_capacity * 2);
            points = SDL_realloc(points, sizeof(float) * 2 * (size_t)point_capacity);
        }

        for (int k = 0; k < corners; k++)
        {
            project(chart, mesh_position(mesh, mesh->indices[chart->triangles[k / 3] + k % 3]), &points[k * 2]);
        }

        float angle = chart_angle(points, corners);
        V3 u = add(mul(chart->u, SDL_cosf(angle)), mul(chart->v, SDL_sinf(angle)));
        chart->v = normalize(cross(normal, u));
        chart->u = normalize(u);
        chart->min[0] = chart->min[1] = 1e30f;
        chart->max[0] = chart->max[1] = -1e30f;

        for (int k = 0; k < corners; k++)
        {
            float q[2];
            project(chart, mesh_position(mesh, mesh->indices[chart->triangles[k / 3] + k % 3]), q);

            for (int a = 0; a < 2; a++)
            {
                chart->min[a] = SDL_min(chart->min[a], q[a]);
                chart->max[a] = SDL_max(chart->max[a], q[a]);
            }
        }
    }

    SDL_free(points);
    *out_count = chart_count;
    return charts;
}

void free_charts(Chart* charts, int count)
{
    for (int c = 0; c < count; c++)
    {
        SDL_free(charts[c].triangles);
    }

    SDL_free(charts);
}

void chart_vertex(const Chart* chart, const BakeMesh* mesh, uint32_t vertex, float out_uv[2], uint16_t out_rect[4])
{
    float q[2], texel[2];
    project(chart, mesh_position(mesh, vertex), q);
    chart_texel(chart, q, texel);
    out_uv[0] = (float)chart->x + texel[0];
    out_uv[1] = (float)chart->y + texel[1];
    out_rect[0] = (uint16_t)chart->x;
    out_rect[1] = (uint16_t)chart->y;
    out_rect[2] = (uint16_t)(chart->x + chart->width - 1);
    out_rect[3] = (uint16_t)(chart->y + chart->height - 1);
}

int add_texels(BakeJob* job, const Chart* charts, int count)
{
    int largest = 1;

    for (int c = 0; c < count; c++)
    {
        largest = SDL_max(largest, charts[c].width * charts[c].height);
    }

    ChartScratch scratch;
    SDL_zero(scratch);
    scratch.best = SDL_malloc(sizeof(float) * (size_t)largest);
    scratch.found = SDL_malloc(sizeof(Texel) * (size_t)largest);
    scratch.counts = SDL_malloc(sizeof(int) * (size_t)largest);
    job->surface_charts = SDL_malloc(sizeof(SurfaceChart) * (size_t)SDL_max(1, count));

    for (int c = 0; c < count && !SDL_GetAtomicInt(&job->cancel); c++)
    {
        if (charts[c].page >= 0)
        {
            add_chart_texels(job, &charts[c], &scratch);
        }
    }

    SDL_free(scratch.best);
    SDL_free(scratch.found);
    SDL_free(scratch.counts);
    SDL_free(scratch.covers);
    return !SDL_GetAtomicInt(&job->cancel);
}

static int build_lightmaps(BakeJob* job)
{
    const BakeSettings* settings = &job->scene.settings;
    int page = settings->page_size;
    BakeResult* result = job->result;
    int chart_count = 0;
    Chart* charts = gather_charts(job->meshes, job->mesh_count, &chart_count);

    for (int m = 0; m < job->mesh_count; m++)
    {
        BakePart whole;
        const BakePart* parts = NULL;
        BakeObjectEntry* entry = &result->objects[m];
        entry->part_count = mesh_parts(&job->meshes[m], &whole, &parts);
        entry->part_pages = SDL_malloc(sizeof(int) * (size_t)entry->part_count);

        for (int p = 0; p < entry->part_count; p++)
        {
            entry->part_pages[p] = -1;
        }
    }

    for (int c = 0; c < chart_count; c++)
    {
        chart_size(&charts[c], settings->texels_per_meter, page);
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
    }

    // Too many, or cancelled while packing : nowhere to go.
    for (int c = 0; c < chart_count && (page_count == 0 || SDL_GetAtomicInt(&job->cancel)); c++)
    {
        charts[c].page = -1;
    }

    result->page_size = page;
    result->page_count = page_count;
    job->map_page_count = page_count;
    result->pages = SDL_calloc((size_t)SDL_max(1, page_count) * (size_t)page * (size_t)page * 4, sizeof(uint16_t));

    // Each vertex's UV in its page.
    for (int m = 0; m < job->mesh_count; m++)
    {
        const BakeMesh* mesh = &job->meshes[m];
        BakeObjectEntry* entry = &result->objects[m];

        for (int p = 0; p < entry->part_count && page_count > 0; p++)
        {
            if (entry->part_pages[p] >= 0 && !entry->uvs)
            {
                entry->uvs = SDL_calloc((size_t)mesh->vertex_count * 2, sizeof(float));
                entry->rects = SDL_calloc((size_t)mesh->vertex_count * 4, sizeof(uint16_t));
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
        BakeObjectEntry* entry = &result->objects[chart->mesh];

        if (chart->page < 0)
        {
            continue;
        }

        for (int t = 0; t < chart->triangle_count; t++)
        {
            for (int k = 0; k < 3; k++)
            {
                uint32_t index = mesh->indices[chart->triangles[t] + k];
                float uv[2];
                chart_vertex(chart, mesh, index, uv, &entry->rects[(size_t)index * 4]);
                entry->uvs[index * 2 + 0] = uv[0] / (float)page;
                entry->uvs[index * 2 + 1] = uv[1] / (float)page;
            }
        }
    }

    // The texels : each one's closest point on its chart (within reach, so that filtering at the edges reads
    // the chart's own light).
    int added = add_texels(job, charts, chart_count);
    free_charts(charts, chart_count);
    return added;
}

// Whether a point of the sun's disk, from two numbers in [0, 1), is seen past the static geometry.
static int sees_sun(const Scene* scene, V3 origin, float u1, float u2)
{
    const BakeLight* sun = scene->sun;
    V3 L = normalize(mul(v3(sun->direction[0], sun->direction[1], sun->direction[2]), -1.0f));
    V3 t, b;
    basis(L, &t, &b);
    float r = SDL_tanf(SDL_max(sun->angular_radius, 0.0f)) * SDL_sqrtf(u1);
    float phi = 2.0f * PI_F * u2;
    V3 d = normalize(add(L, add(mul(t, r * SDL_cosf(phi)), mul(b, r * SDL_sinf(phi)))));
    return !trace(scene, origin, d, 1e30f, 1, NULL);
}

// What fraction of the sun's disk a probe sees : its baked shadows.
static float sun_visibility(const Scene* scene, V3 origin, int samples, Random* random)
{
    int lit = 0;

    for (int s = 0; s < samples; s++)
    {
        float u1 = ((float)s + random_float(random)) / (float)samples;
        float u2 = random_float(random);
        lit += sees_sun(scene, origin, u1, u2);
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

// A point of the surface somewhere in a texel, from two numbers in [0, 1) : its position, and the surface's
// normals there. Where the texel sticks out of its chart's triangles, others are drawn.
static void surface_point(const BakeJob* job, const Texel* texel, const float u[2], Random* random, V3* out_position, V3* out_normal, V3* out_face)
{
    const SurfaceChart* chart = &job->surface_charts[texel->chart];
    const SurfaceTriangle* triangle = NULL;
    float lo[2], hi[2];
    float l[3] = { 1.0f, 0.0f, 0.0f };
    texel_footprint(chart, texel, lo, hi);
    float q[2] = { lo[0] + (hi[0] - lo[0]) * u[0], lo[1] + (hi[1] - lo[1]) * u[1] };

    for (int attempt = 0; attempt < SAMPLE_TRIES && !triangle; attempt++)
    {
        if (attempt > 0)
        {
            q[0] = lo[0] + (hi[0] - lo[0]) * random_float(random);
            q[1] = lo[1] + (hi[1] - lo[1]) * random_float(random);
        }

        for (int i = 0; i < texel->count && !triangle; i++)
        {
            const SurfaceTriangle* t = &job->surface_triangles[job->surface_entries[texel->first + i]];

            if (closest_barycentrics(t->corners[0], t->corners[1], t->corners[2], q, l) <= 0.0f)
            {
                triangle = t;
            }
        }
    }

    // None : the closest to the last one. Not quite on the edge, which may be where a wall stands.
    if (!triangle)
    {
        float nearest = 1e30f;

        for (int i = 0; i < texel->count; i++)
        {
            const SurfaceTriangle* t = &job->surface_triangles[job->surface_entries[texel->first + i]];
            float candidate[3];
            float d = closest_barycentrics(t->corners[0], t->corners[1], t->corners[2], q, candidate);

            if (d < nearest)
            {
                nearest = d;
                triangle = t;
                SDL_memcpy(l, candidate, sizeof(l));
            }
        }

        float to_center[2] = { 0.0f, 0.0f };

        for (int k = 0; k < 3; k++)
        {
            to_center[0] += triangle->corners[k][0] * (1.0f / 3.0f - l[k]);
            to_center[1] += triangle->corners[k][1] * (1.0f / 3.0f - l[k]);
        }

        float distance = SDL_sqrtf(to_center[0] * to_center[0] + to_center[1] * to_center[1]);
        float inward = SDL_min(0.5f, 0.1f * texel->size / SDL_max(distance, 1e-9f));

        for (int k = 0; k < 3; k++)
        {
            l[k] += (1.0f / 3.0f - l[k]) * inward;
        }
    }

    V3 corners[3];
    V3 position = chart->origin;
    V3 normal = v3(0.0f, 0.0f, 0.0f);

    for (int k = 0; k < 3; k++)
    {
        const float* corner = triangle->corners[k];
        corners[k] = add(add(mul(chart->axes[0], corner[0]), mul(chart->axes[1], corner[1])), mul(chart->axes[2], corner[2]));
        position = add(position, mul(corners[k], l[k]));
        normal = add(normal, mul(unpack_normal(triangle->normals[k]), l[k]));
    }

    normal = add(add(mul(chart->axes[0], normal.x), mul(chart->axes[1], normal.y)), mul(chart->axes[2], normal.z));

    V3 face = normalize(cross(sub(corners[1], corners[0]), sub(corners[2], corners[0])));
    normal = normalize(normal);
    *out_position = position;
    *out_face = face;

    // Shading normals turned away from the face (smoothed over a sharp edge) would sample inside.
    *out_normal = dot(normal, face) < 0.2f ? face : normal;
}

float crowd_openness(const BakeJob* job, int crowd, V3 position, V3 normal, Random* random)
{
    enum { RAYS = 32 };
    V3 origin = add(position, mul(normal, RAY_OFFSET * 4.0f));
    int open = 0;

    for (int i = 0; i < RAYS; i++)
    {
        open += !trace(&job->scene.crowds[crowd], origin, cosine_sample(normal, random), 1e30f, 1, NULL);
    }

    return (float)open / (float)RAYS;
}

// Irradiance / PI at a texel : the baked lights' direct light, and the mean radiance of cosine-distributed
// rays (whose pdf, cos / PI, makes their mean exactly irradiance / PI). Every sample starts from a point of
// its own in the texel (stochastic anti-aliasing) : what's stored is the mean over its square, and the edge of
// a shadow crosses it smoothly rather than in stairs.
static void bake_texel(void* context, int index, Random* random)
{
    (void)random;
    BakeJob* job = (BakeJob*)context;
    const Scene* scene = &job->scene;
    const Texel* texel = &job->texels[index];
    uint32_t seed = hash_u32((uint32_t)index + 1u);
    Gathered gathered;
    SDL_zero(gathered);

    for (int s = 0; s < scene->settings.samples; s++)
    {
        Random path = random_seed(((uint64_t)seed << 32) + (uint64_t)s);
        float u[2];
        V3 p, n, face;
        sample_point((uint32_t)s, 0, seed, u);
        surface_point(job, texel, u, &path, &p, &n, &face);
        V3 origin = add(p, mul(face, RAY_OFFSET));

        // Rays from a smoothed normal may dive under the face : into the face's hemisphere, then.
        sample_point((uint32_t)s, 1, seed, u);
        V3 d = cosine_direction(n, u[0], u[1]);

        if (dot(d, face) <= 0.0f)
        {
            d = cosine_direction(face, u[0], u[1]);
        }

        // A point inside other geometry (the floor under a wall) says nothing of the texel's light.
        int inside = 0;
        V3 sample = radiance(scene, origin, d, scene->settings.bounces - 1, &path, NULL, &inside);

        if (inside)
        {
            continue;
        }

        float l = luminance(sample.x, sample.y, sample.z);
        gathered.valid += 1.0f;
        gathered.indirect[0] += sample.x;
        gathered.indirect[1] += sample.y;
        gathered.indirect[2] += sample.z;
        gathered.squares += l * l;

        if (l > luminance(gathered.brightest[0], gathered.brightest[1], gathered.brightest[2]))
        {
            gathered.brightest[0] = sample.x;
            gathered.brightest[1] = sample.y;
            gathered.brightest[2] = sample.z;
        }

        if (s < scene->settings.aa_samples)
        {
            V3 direct = direct_light(scene, origin, n, 1);
            sample_point((uint32_t)s, 2, seed, u);
            gathered.direct[0] += direct.x;
            gathered.direct[1] += direct.y;
            gathered.direct[2] += direct.z;
            gathered.sun += scene->sun ? (float)sees_sun(scene, origin, u[0], u[1]) : 1.0f;
            gathered.lit_samples += 1.0f;
        }
    }

    resolve_texel(job, index, &gathered);
}

void resolve_texel(BakeJob* job, int index, const Gathered* gathered)
{
    float* direct = &job->direct[(size_t)index * 4];
    float* indirect = &job->indirect[(size_t)index * 4];
    float samples = gathered->valid;
    job->valid[index] = samples > 0.0f && gathered->lit_samples > 0.0f && samples >= (float)job->scene.settings.samples * MIN_VALID;

    if (!job->valid[index])
    {
        direct[3] = 1.0f;
        return;
    }

    for (int c = 0; c < 3; c++)
    {
        direct[c] = gathered->direct[c] / gathered->lit_samples;
    }

    // The sun's static shadows, when they're baked (otherwise lit).
    direct[3] = gathered->sun / gathered->lit_samples;

    // A firefly : one ray that found something so bright (a wall right by a lamp) that it alone makes most of
    // the texel's light. Counted as FIREFLY_LIMIT times the others' mean, or a chart of a texel or two, which
    // has nothing to be denoised with, would glow.
    double sum = luminance(gathered->indirect[0], gathered->indirect[1], gathered->indirect[2]);
    double squares = gathered->squares;
    double brightest = luminance(gathered->brightest[0], gathered->brightest[1], gathered->brightest[2]);
    double others = samples > 1.0f ? (sum - brightest) / (samples - 1.0) : 0.0;
    double removed = 0.0;

    if (samples > 1.0f && brightest > sum * 0.5 && brightest > others * FIREFLY_LIMIT)
    {
        double kept = others * FIREFLY_LIMIT / brightest;
        removed = 1.0 - kept;
        sum -= removed * brightest;
        squares += (kept * kept - 1.0) * brightest * brightest;
    }

    double mean = sum / samples;

    for (int c = 0; c < 3; c++)
    {
        indirect[c] = (gathered->indirect[c] - (float)removed * gathered->brightest[c]) / samples;
    }

    indirect[3] = (float)(SDL_max(0.0, squares / samples - mean * mean) / samples);
}

// The texel of the same chart some texels away from another one ; -1 : none.
static int chart_neighbor(const BakeJob* job, const Texel* texel, int dx, int dy)
{
    int size = job->result->page_size;
    int x = texel->x + dx;
    int y = texel->y + dy;

    if (x < 0 || y < 0 || x >= size || y >= size)
    {
        return -1;
    }

    int other = job->texel_map[((size_t)(texel->page - job->map_first_page) * (size_t)size + (size_t)y) * (size_t)size + (size_t)x];
    return other >= 0 && job->texels[other].chart == texel->chart ? other : -1;
}

// The texels that are all inside other geometry (a floor's, under a wall) take the light of those around
// them : the filtering of visible ones reads them, and black ones would draw a dark line at the foot of
// walls. Nearest first, a texel further each pass.
static void fill_invalid_texels(BakeJob* job)
{
    int count = 0;
    int* invalid = NULL;
    int capacity = 0;

    for (int i = 0; i < job->texel_count; i++)
    {
        if (!job->valid[i])
        {
            invalid = grow(invalid, count, 1, &capacity, sizeof(int));
            invalid[count++] = i;
        }
    }

    for (int pass = 0; pass < FILL_PASSES && count > 0; pass++)
    {
        int left = 0;
        int filled = 0;

        for (int i = 0; i < count; i++)
        {
            int index = invalid[i];
            float* direct = &job->direct[(size_t)index * 4];
            float* indirect = &job->indirect[(size_t)index * 4];
            float sums[8] = { 0.0f };
            float total = 0.0f;

            for (int k = 0; k < 9; k++)
            {
                int dx = k % 3 - 1, dy = k / 3 - 1;
                int other = k != 4 ? chart_neighbor(job, &job->texels[index], dx, dy) : -1;

                if (other < 0 || job->valid[other] != 1)
                {
                    continue;
                }

                float w = dx != 0 && dy != 0 ? 0.5f : 1.0f;

                for (int c = 0; c < 4; c++)
                {
                    sums[c] += job->direct[(size_t)other * 4 + c] * w;
                    sums[c + 4] += job->indirect[(size_t)other * 4 + c] * w;
                }

                total += w;
            }

            if (total <= 0.0f)
            {
                invalid[left++] = index;
                continue;
            }

            for (int c = 0; c < 4; c++)
            {
                direct[c] = sums[c] / total;
                indirect[c] = sums[c + 4] / total;
            }

            // Only read from the next pass on : this one spreads by one texel, whatever the order.
            job->valid[index] = 2;
            filled++;
        }

        for (int i = 0; i < job->texel_count && filled > 0; i++)
        {
            filled -= job->valid[i] == 2;
            job->valid[i] = job->valid[i] != 0;
        }

        count = left;
    }

    SDL_free(invalid);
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
    int step = job->filter_step;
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

            int other = job->texel_map[((size_t)(texel->page - job->map_first_page) * (size_t)size + (size_t)y) * (size_t)size + (size_t)x];

            if (other < 0 || !job->valid[other])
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

// A number in [0, 1) for each point of a grid.
static float lattice(int x, int y, int z)
{
    uint32_t h = hash_u32((uint32_t)x * 0x8DA6B343u ^ (uint32_t)y * 0xD8163841u ^ (uint32_t)z * 0xCB1AB31Fu);
    return (float)(h >> 8) * (1.0f / 16777216.0f);
}

// A smooth noise in [0, 1], about one meter from bump to bump.
static float smooth_noise(V3 p)
{
    V3 cell = v3(SDL_floorf(p.x), SDL_floorf(p.y), SDL_floorf(p.z));
    V3 f = sub(p, cell);
    f = v3(f.x * f.x * (3.0f - 2.0f * f.x), f.y * f.y * (3.0f - 2.0f * f.y), f.z * f.z * (3.0f - 2.0f * f.z));
    float sum = 0.0f;

    for (int c = 0; c < 8; c++)
    {
        int dx = c & 1, dy = c >> 1 & 1, dz = c >> 2;
        sum += lattice((int)cell.x + dx, (int)cell.y + dy, (int)cell.z + dz) * (dx ? f.x : 1.0f - f.x) * (dy ? f.y : 1.0f - f.y) * (dz ? f.z : 1.0f - f.z);
    }

    return sum;
}

// A texel's grain, between -1 and 1 and most often near 0 : mostly its own, for a fine texture, and some
// that's shared with those around it, which soils large plain walls : that one only depends on the place in the
// world, to go on across the seams between charts.
static float texel_grain(const Texel* texel, int index)
{
    uint32_t h = hash_u32((uint32_t)index ^ 0xA511E9B3u);
    float fine = (float)(h & 0xFFFFu) / 65535.0f + (float)(h >> 16) / 65535.0f - 1.0f;
    float scale = 1.0f / (texel->size * 3.0f);
    float broad = smooth_noise(v3(texel->position[0] * scale, texel->position[1] * scale, texel->position[2] * scale)) * 2.0f - 1.0f;
    return fine * 0.7f + broad * 0.5f;
}

// A texel's light and sun in the end, into its page : sharpened, with its grain.
//
// The renderer filters lightmaps with a cubic B-spline, the smoothest there is : no trace of the texels is left,
// but it blurs. Adding back a sixth of the difference with each of the four neighbors makes up for it (the
// inverse filter's first terms) ; more makes shadows and contact points crisper than they were, with a slight
// halo, kept from becoming one that shows.
static void finish_texel(void* context, int index, Random* random)
{
    (void)random;
    static const int offsets[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
    BakeJob* job = (BakeJob*)context;
    const Texel* texel = &job->texels[index];
    const BakeSettings* settings = &job->scene.settings;
    int around[4];

    for (int i = 0; i < 4; i++)
    {
        around[i] = chart_neighbor(job, texel, offsets[i][0], offsets[i][1]);
        around[i] = around[i] >= 0 && job->valid[around[i]] ? around[i] : index;
    }

    float grain = settings->grain > 0.0f ? texel_grain(texel, index) * settings->grain : 0.0f;
    uint16_t* pixel = texel_pixel(job, texel);

    for (int c = 0; c < 4; c++)
    {
        float value = job->direct[(size_t)index * 4 + c] + (c < 3 ? job->indirect[(size_t)index * 4 + c] : 0.0f);
        float lo = value, hi = value, difference = 0.0f;

        for (int i = 0; i < 4; i++)
        {
            float other = job->direct[(size_t)around[i] * 4 + c] + (c < 3 ? job->indirect[(size_t)around[i] * 4 + c] : 0.0f);
            difference += value - other;
            lo = SDL_min(lo, other);
            hi = SDL_max(hi, other);
        }

        float halo = (hi - lo) * HALO;
        float sharpened = SDL_clamp(value + difference * settings->sharpness / 6.0f, lo - halo, hi + halo);

        if (c < 3)
        {
            sharpened = SDL_clamp(sharpened * SDL_max(0.0f, 1.0f + grain), 0.0f, 60000.0f);
        }
        else
        {
            // The sun's shadows : only their soft edges have some, what's lit or shadowed stays so. They go a
            // little past 0 and 1 along those edges, which is what keeps them straight once filtered : cut off
            // here, slanted ones would have stairs. The renderer does it, after filtering.
            sharpened += grain * 4.0f * value * (1.0f - value);
        }

        pixel[c] = float_to_half(sharpened);
    }
}

// What replaces a device that couldn't do its part. 0 : nothing left.
static int next_device(BakeJob* job)
{
    if (job->device == BAKE_DEVICE_CPU || SDL_GetAtomicInt(&job->cancel))
    {
        return 0;
    }

    job->device = job->device == BAKE_DEVICE_RAYTRACING ? BAKE_DEVICE_COMPUTE : BAKE_DEVICE_CPU;
    printf("The lighting is baked %s instead.\n", job->device == BAKE_DEVICE_COMPUTE ? "with emulated ray tracing" : "on the CPU");
    return 1;
}

// Every texel's light, denoised, into its page.
static void fill_lightmaps(BakeJob* job, size_t map_size)
{
    int gathered = 0;
    float base = job->light_base;
    float span = job->light_span;

    while (!gathered && job->device != BAKE_DEVICE_CPU && !SDL_GetAtomicInt(&job->cancel))
    {
        gathered = bake_gpu_texels(job, base, span * 0.92f) || !next_device(job);
    }

    if (!gathered)
    {
        run_parallel(job, bake_texel, job, job->texel_count, "Lightmaps", base, span * 0.92f);
    }

    if (SDL_GetAtomicInt(&job->cancel))
    {
        return;
    }

    SDL_memset(job->texel_map, 0xFF, sizeof(int) * map_size);
    int size = job->result->page_size;

    for (int i = 0; i < job->texel_count; i++)
    {
        const Texel* texel = &job->texels[i];
        job->texel_map[((size_t)(texel->page - job->map_first_page) * (size_t)size + (size_t)texel->y) * (size_t)size + (size_t)texel->x] = i;
    }

    fill_invalid_texels(job);

    finish_crowd_texels(job);

    for (int pass = 0; pass < DENOISE_PASSES; pass++)
    {
        job->filter_step = 1 << pass;
        run_parallel(job, denoise_texel, job, job->texel_count, "Denoising",
            base + span * (0.92f + 0.06f * (float)pass / DENOISE_PASSES), span * 0.06f / DENOISE_PASSES);
        float* swap = job->indirect;
        job->indirect = job->denoised;
        job->denoised = swap;
    }

    run_parallel(job, finish_texel, job, job->texel_count, "Finishing", base + span * 0.98f, span * 0.02f);
}

void bake_lightmaps(BakeJob* job)
{
    size_t count = (size_t)SDL_max(1, job->texel_count);
    size_t map_size = (size_t)job->map_page_count * (size_t)job->result->page_size * (size_t)job->result->page_size;
    job->direct = SDL_calloc(count, sizeof(float) * 4);
    job->indirect = SDL_calloc(count, sizeof(float) * 4);
    job->denoised = SDL_calloc(count, sizeof(float) * 4);
    job->valid = SDL_calloc(count, 1);
    job->texel_map = SDL_malloc(sizeof(int) * SDL_max((size_t)1, map_size));

    if (job->direct && job->indirect && job->denoised && job->valid && job->texel_map)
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
    SDL_free(job->valid);
    SDL_free(job->texel_map);
    job->direct = job->indirect = job->denoised = NULL;
    job->valid = NULL;
    job->texel_map = NULL;
}

// --- The probe volume ---------------------------------------------------------------------------

// Positions are integers here, in finest spacings from the volume's origin : a brick of level l has its
// probes 3^l apart and is 3^(l + 1) wide, so that probes shared by several bricks have the same position.
static const int level_step[BAKE_MAX_PROBE_LEVELS + 1] = { 1, 3, 9, 27, 81 };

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

    for (int a = 0; scene->place_tree && a < 3; a++)
    {
        out_min[a] = SDL_min(out_min[a], scene->place_tree->nodes[0].min[a]);
        out_max[a] = SDL_max(out_max[a], scene->place_tree->nodes[0].max[a]);
    }
}

// Whether there are probes around all of the vegetation. It's given none of its own : the ground's are there, and the
// coarser ones above.
static int crowds_covered(const Scene* scene, const ProbeTree* tree)
{
    float root = tree->spacing * (float)level_step[tree->levels];

    for (int i = 0; i < scene->place_count; i++)
    {
        float lo[3], hi[3];
        int cells[2][3];
        triangle_bounds(&scene->place_tree->triangles[i], lo, hi);

        for (int a = 0; a < 3; a++)
        {
            cells[0][a] = (int)SDL_floorf((lo[a] - tree->origin[a]) / root);
            cells[1][a] = (int)SDL_floorf((hi[a] - tree->origin[a]) / root);

            if (cells[0][a] < 0 || cells[1][a] >= tree->cells[a])
            {
                return 0;
            }
        }

        for (int c = 0; c < 8; c++)
        {
            int cell = (cells[c >> 2 & 1][2] * tree->cells[1] + cells[c >> 1 & 1][1]) * tree->cells[0] + cells[c & 1][0];

            if (tree->roots[cell] == BAKE_NO_BRICK)
            {
                return 0;
            }
        }
    }

    return 1;
}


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
    brick->block = BAKE_NO_BRICK;
    return (uint32_t)tree->brick_count++;
}

static int has_child(const ProbeTree* tree, uint32_t parent, const int cell[3])
{
    uint32_t block = tree->bricks[parent].block;
    return block != BAKE_NO_BRICK && tree->blocks[(size_t)block * BAKE_BRICK_CHILDREN + (size_t)((cell[2] * 3 + cell[1]) * 3 + cell[0])] != BAKE_NO_BRICK;
}

// A brick's child, made if it isn't there yet.
static uint32_t child_brick(ProbeTree* tree, uint32_t parent, const int cell[3])
{
    if (tree->bricks[parent].block == BAKE_NO_BRICK)
    {
        if (tree->block_count == tree->block_capacity)
        {
            tree->block_capacity = SDL_max(64, tree->block_capacity * 2);
            tree->blocks = SDL_realloc(tree->blocks, sizeof(uint32_t) * BAKE_BRICK_CHILDREN * (size_t)tree->block_capacity);
        }

        for (int i = 0; i < BAKE_BRICK_CHILDREN; i++)
        {
            tree->blocks[tree->block_count * BAKE_BRICK_CHILDREN + i] = BAKE_NO_BRICK;
        }

        tree->bricks[parent].block = (uint32_t)tree->block_count++;
    }

    size_t slot = (size_t)tree->bricks[parent].block * BAKE_BRICK_CHILDREN + (size_t)((cell[2] * 3 + cell[1]) * 3 + cell[0]);

    if (tree->blocks[slot] == BAKE_NO_BRICK)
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

    for (int i = 0; i < BAKE_BRICK_CHILDREN && brick.level > 0; i++)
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
// corner of the interval of its probes around that point. BAKE_NO_BRICK outside the volume.
static uint32_t find_leaf(const ProbeTree* tree, const int p[3], const int side[3], int out_base[3])
{
    int root_size = level_step[tree->levels];
    int inside[3], root[3];

    for (int a = 0; a < 3; a++)
    {
        inside[a] = side[a] < 0 ? p[a] - 1 : p[a]; // the unit cell on that side

        if (inside[a] < 0 || inside[a] >= tree->cells[a] * root_size)
        {
            return BAKE_NO_BRICK;
        }

        root[a] = inside[a] / root_size;
    }

    uint32_t brick = tree->roots[(root[2] * tree->cells[1] + root[1]) * tree->cells[0] + root[0]];

    while (brick != BAKE_NO_BRICK)
    {
        const ProbeBrick* b = &tree->bricks[brick];
        int step = level_step[b->level];
        int cell[3];

        for (int a = 0; a < 3; a++)
        {
            cell[a] = (inside[a] - b->origin[a]) / step;
            out_base[a] = b->origin[a] + cell[a] * step;
        }

        uint32_t child = b->block == BAKE_NO_BRICK ? BAKE_NO_BRICK : tree->blocks[(size_t)b->block * BAKE_BRICK_CHILDREN + (size_t)((cell[2] * 3 + cell[1]) * 3 + cell[0])];

        if (child == BAKE_NO_BRICK)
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

    while (map_size < (uint32_t)tree->brick_count * BAKE_BRICK_PROBES * 2u)
    {
        map_size *= 2;
    }

    tree->map_mask = map_size - 1;
    tree->map = SDL_malloc(sizeof(int) * (size_t)map_size);
    SDL_memset(tree->map, 0xFF, sizeof(int) * (size_t)map_size);
    tree->nodes = SDL_calloc((size_t)tree->brick_count * BAKE_BRICK_PROBES, sizeof(ProbeNode));

    for (int b = 0; b < tree->brick_count; b++)
    {
        for (int k = 0; k < BAKE_BRICK_PROBES; k++)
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

            if (leaf != BAKE_NO_BRICK && tree->bricks[leaf].level > node->level)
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
                tree->roots[c] = volumes_want(tree, origin, tree->levels - 1, ALLOWED) ? new_brick(tree, tree->levels - 1, origin) : BAKE_NO_BRICK;
            }

            for (int c = 0; c < (int)root_count && fits; c++)
            {
                fits = tree->roots[c] == BAKE_NO_BRICK || fill_volumes(tree, tree->roots[c]);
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
                        covered &= brick != BAKE_NO_BRICK;
                        fits = brick == BAKE_NO_BRICK || subdivide(tree, brick, t, tlo, thi);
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

    job->result->probes_cover = covered && crowds_covered(scene, tree);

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

        V3 n;

        if (trace(scene, p, d, 1e30f, 0, &hit) && hit_surface(scene, &hit, &n)->see_through <= 0.0f && dot(n, d) > 0.0f)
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

V3 probe_position(const ProbeTree* tree, const ProbeNode* node)
{
    return v3(tree->origin[0] + (float)node->position[0] * tree->spacing, tree->origin[1] + (float)node->position[1] * tree->spacing,
        tree->origin[2] + (float)node->position[2] * tree->spacing);
}

// Mirrored in lightmapper.slang.
static void bake_probe(void* context, int index, Random* random)
{
    BakeJob* job = (BakeJob*)context;
    const Scene* scene = &job->scene;
    const ProbeTree* tree = &job->tree;
    ProbeNode* node = &job->tree.nodes[tree->to_bake[index]];
    V3 p = probe_position(tree, node);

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
        V3 L = radiance(scene, p, d, scene->settings.bounces - 1, random, &sky, NULL);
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

    resolve_probe(node, coefficients, scene->sun ? sun_visibility(scene, p, SUN_SAMPLES, random) : 1.0f, validity);
}

void resolve_probe(ProbeNode* node, float coefficients[4][4], float sun, float validity)
{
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
    node->values[PROBE_SUN] = sun;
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
    uint32_t probes_offset = blocks_offset + (uint32_t)tree->block_count * BAKE_BRICK_CHILDREN * 8u;
    uint32_t size = probes_offset + (uint32_t)tree->brick_count * BAKE_BRICK_PROBES * BAKE_PROBE_BYTES;
    result->probe_data = SDL_calloc(size, 1);

    uint32_t* references = (uint32_t*)result->probe_data;

    for (uint32_t i = 0; i < root_count + (uint32_t)tree->block_count * BAKE_BRICK_CHILDREN; i++)
    {
        uint32_t brick = i < root_count ? tree->roots[i] : tree->blocks[i - root_count];
        references[i * 2] = brick;
        references[i * 2 + 1] = brick == BAKE_NO_BRICK ? BAKE_NO_BRICK : tree->bricks[brick].block;
    }

    uint16_t* out = (uint16_t*)(result->probe_data + probes_offset);

    for (int b = 0; b < tree->brick_count; b++)
    {
        for (int k = 0; k < BAKE_BRICK_PROBES; k++)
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

static void trace_culling_cell(void* context, int index, Random* random)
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
            Hit hit = { distance + 1e-3f, 0.0f, 0.0f, -1, -1 };

            // Nothing is hidden behind vegetation.
            if (!trace_triangles(scene, from, d, 0, &hit) || scene->triangles[hit.triangle].object == m || hit.t >= distance - 1e-3f)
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

    run_parallel(job, trace_culling_cell, NULL, cell_count, "Occlusion culling", 0.9f, 0.1f);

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
    out_settings->crowd_memory = 128;
    out_settings->samples = 256;
    out_settings->aa_samples = 64;
    out_settings->sharpness_enabled = 1;
    out_settings->sharpness = 1.25f;
    out_settings->grain_enabled = 1;
    out_settings->grain = 0.05f;
    out_settings->bounces = 2;
    out_settings->lightmaps = 1;
    out_settings->probe_spacing = 1.0f;
    out_settings->probe_levels = 3;
    out_settings->probe_rays = 192;
    out_settings->culling_cell = 4.0f;
    out_settings->sun_shadows = 1;
    out_settings->sky_intensity = 1.0f;
}

static void add_triangles(Scene* scene, const BakeMesh* mesh, int object)
{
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
        t->object = object;
        t->occludes = parts[pi].occludes;
        t->see_through = parts[pi].see_through;
    }
}

static int build_tree(Scene* scene)
{
    scene->nodes = SDL_malloc(sizeof(Node) * (size_t)SDL_max(1, scene->triangle_count * 2));
    scene->node_count = scene->triangle_count > 0 ? 1 : 0;

    return scene->nodes && (scene->triangle_count == 0 || build_node(scene, 0, 0, scene->triangle_count, 0));
}

// A place's matrices, from the one that leads to the world. 0 if it has no inverse.
static int set_place(Place* place, const float m[12])
{
    V3 a = v3(m[0], m[1], m[2]), b = v3(m[4], m[5], m[6]), c = v3(m[8], m[9], m[10]);
    V3 cofactors[3] = { cross(b, c), cross(c, a), cross(a, b) };
    float determinant = dot(a, cofactors[0]);

    if (SDL_fabsf(determinant) < 1e-18f)
    {
        return 0;
    }

    SDL_memcpy(place->to_world, m, sizeof(place->to_world));

    for (int row = 0; row < 3; row++)
    {
        for (int k = 0; k < 3; k++)
        {
            place->to_local[row * 4 + k] = component(cofactors[k], row) / determinant;
            place->normals[row * 3 + k] = component(cofactors[row], k);
        }

        place->to_local[row * 4 + 3] = -(place->to_local[row * 4] * m[3] + place->to_local[row * 4 + 1] * m[7] + place->to_local[row * 4 + 2] * m[11]);
    }

    return 1;
}

static int build_places(BakeJob* job)
{
    Scene* scene = &job->scene;
    int capacity = 0;
    scene->crowds = SDL_calloc((size_t)SDL_max(1, job->crowd_count), sizeof(Scene));
    scene->crowd_count = job->crowd_count;

    for (int c = 0; c < job->crowd_count; c++)
    {
        const BakeCrowd* crowd = &job->crowds[c];
        scene->crowds[c].triangles = SDL_malloc(sizeof(Triangle) * (size_t)SDL_max(1, crowd->mesh.index_count / 3));
        add_triangles(&scene->crowds[c], &crowd->mesh, 0);
        capacity += crowd->count;

        if (!build_tree(&scene->crowds[c]))
        {
            return 0;
        }
    }

    Place* places = SDL_malloc(sizeof(Place) * (size_t)SDL_max(1, capacity));
    Scene* tree = SDL_calloc(1, sizeof(Scene));
    scene->places = SDL_malloc(sizeof(Place) * (size_t)SDL_max(1, capacity));
    tree->triangles = SDL_calloc((size_t)SDL_max(1, capacity), sizeof(Triangle));

    for (int c = 0; c < job->crowd_count; c++)
    {
        const Scene* source = &scene->crowds[c];

        for (int i = 0; source->triangle_count > 0 && i < job->crowds[c].count; i++)
        {
            Place* place = &places[tree->triangle_count];
            V3 lo = v3(1e30f, 1e30f, 1e30f);
            V3 hi = v3(-1e30f, -1e30f, -1e30f);

            if (!set_place(place, job->crowds[c].places[i]))
            {
                continue;
            }

            for (int k = 0; k < 8; k++)
            {
                const Node* root = &source->nodes[0];
                const float corner[3] = { k & 1 ? root->max[0] : root->min[0], k & 2 ? root->max[1] : root->min[1], k & 4 ? root->max[2] : root->min[2] };
                V3 p = transform_point(place->to_world, corner);
                lo = v3(SDL_min(lo.x, p.x), SDL_min(lo.y, p.y), SDL_min(lo.z, p.z));
                hi = v3(SDL_max(hi.x, p.x), SDL_max(hi.y, p.y), SDL_max(hi.z, p.z));
            }

            // A "triangle" from one corner of its box to the other, and back.
            Triangle* box = &tree->triangles[tree->triangle_count];
            box->v0 = lo;
            box->e1 = box->e2 = sub(hi, lo);
            box->object = tree->triangle_count++;
            place->crowd = c;
            place->index = i;
        }
    }

    int built = build_tree(tree);

    for (int i = 0; i < tree->triangle_count; i++)
    {
        scene->places[i] = places[tree->triangles[i].object];
    }

    SDL_free(places);
    scene->place_count = tree->triangle_count;
    scene->place_tree = tree;
    return built;
}

static void free_scene(Scene* scene)
{
    for (int c = 0; c < scene->crowd_count; c++)
    {
        SDL_free(scene->crowds[c].triangles);
        SDL_free(scene->crowds[c].nodes);
    }

    if (scene->place_tree)
    {
        SDL_free(scene->place_tree->triangles);
        SDL_free(scene->place_tree->nodes);
        SDL_free(scene->place_tree);
    }

    SDL_free(scene->crowds);
    SDL_free(scene->places);
    SDL_free(scene->lights);
    SDL_free(scene->light_clearance);
    SDL_free(scene->triangles);
    SDL_free(scene->nodes);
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
        add_triangles(scene, &job->meshes[m], m);
    }

    int has_places = 0;

    for (int c = 0; c < job->crowd_count; c++)
    {
        has_places |= job->crowds[c].count > 0 && job->crowds[c].mesh.index_count > 0;
    }

    return build_tree(scene) && (!has_places || build_places(job));
}

static void bake_probes(BakeJob* job)
{
    int baked = 0;

    while (!baked && job->device != BAKE_DEVICE_CPU && !SDL_GetAtomicInt(&job->cancel))
    {
        baked = bake_gpu_probes(job, 0.6f, 0.3f) || !next_device(job);
    }

    if (!baked)
    {
        run_parallel(job, bake_probe, job, job->tree.bake_count, "Probes", 0.6f, 0.3f);
    }
}

static int SDLCALL bake_thread(void* data)
{
    BakeJob* job = (BakeJob*)data;
    Uint64 start = SDL_GetTicks();

    job->stage = "Preparing";

    if (build_scene(job) && (!job->scene.settings.lightmaps || build_lightmaps(job)) && place_crowds(job) && build_probes(job))
    {
        find_fixtures(&job->scene);

        if (job->scene.settings.lightmaps)
        {
            double crowd_share = (double)crowd_texel_count(job) / (double)SDL_max(1, crowd_texel_count(job) + job->texel_count);
            job->light_span = 0.6f * (1.0f - (float)crowd_share);
            bake_lightmaps(job);
            job->light_base = job->light_span;
            job->light_span = 0.6f - job->light_base;
            light_crowds(job);
        }

        bake_probes(job);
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

static void copy_mesh(BakeMesh* copy, const BakeMesh* mesh)
{
    *copy = *mesh;
    copy->vertices = SDL_malloc(sizeof(MeshVertex) * (size_t)SDL_max(1, mesh->vertex_count));
    SDL_memcpy((void*)copy->vertices, mesh->vertices, sizeof(MeshVertex) * (size_t)mesh->vertex_count);
    copy->indices = SDL_malloc(sizeof(uint32_t) * (size_t)SDL_max(1, mesh->index_count));
    SDL_memcpy((void*)copy->indices, mesh->indices, sizeof(uint32_t) * (size_t)mesh->index_count);

    if (mesh->vertex_charts)
    {
        copy->vertex_charts = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, mesh->vertex_count));
        SDL_memcpy((void*)copy->vertex_charts, mesh->vertex_charts, sizeof(int) * (size_t)mesh->vertex_count);
    }

    if (mesh->parts && mesh->part_count > 0)
    {
        copy->parts = SDL_malloc(sizeof(BakePart) * (size_t)mesh->part_count);
        SDL_memcpy((void*)copy->parts, mesh->parts, sizeof(BakePart) * (size_t)mesh->part_count);
    }
    else
    {
        copy->parts = NULL;
        copy->part_count = 0;
    }
}

static void free_mesh(BakeMesh* mesh)
{
    SDL_free((void*)mesh->vertices);
    SDL_free((void*)mesh->indices);
    SDL_free((void*)mesh->vertex_charts);
    SDL_free((void*)mesh->parts);
}

BakeJob* bake_start(const BakeMesh* meshes, int mesh_count, const BakeCrowd* crowds, int crowd_count, const BakeLight* lights, int light_count,
    const BakeVolume* volumes, int volume_count, const BakeSettings* settings)
{
    BakeJob* job = SDL_calloc(1, sizeof(BakeJob));
    job->scene.settings = *settings;
    job->scene.settings.samples = SDL_clamp(settings->samples, 1, 65536);
    job->scene.settings.aa_samples = SDL_clamp(settings->aa_samples, 1, job->scene.settings.samples);
    job->scene.settings.sharpness = settings->sharpness_enabled ? SDL_clamp(settings->sharpness, 0.0f, 4.0f) : 0.0f;
    job->scene.settings.grain = settings->grain_enabled ? SDL_clamp(settings->grain, 0.0f, 1.0f) : 0.0f;
    bake_gpu_open(job, settings->device);
    job->scene.settings.bounces = SDL_clamp(settings->bounces, 1, 8);
    job->scene.settings.probe_rays = SDL_max(16, settings->probe_rays);
    job->scene.settings.page_size = SDL_clamp(settings->page_size, 128, 8192);
    job->scene.settings.texels_per_meter = SDL_max(0.05f, settings->texels_per_meter);

    // Copies : the scene may change while the bake runs.
    job->meshes = SDL_calloc((size_t)SDL_max(1, mesh_count), sizeof(BakeMesh));
    job->mesh_count = mesh_count;

    for (int m = 0; m < mesh_count; m++)
    {
        copy_mesh(&job->meshes[m], &meshes[m]);
    }

    job->crowds = SDL_calloc((size_t)SDL_max(1, crowd_count), sizeof(BakeCrowd));
    job->crowd_count = crowd_count;

    for (int c = 0; c < crowd_count; c++)
    {
        static const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
        BakeCrowd* copy = &job->crowds[c];
        *copy = crowds[c];
        copy_mesh(&copy->mesh, &crowds[c].mesh);
        SDL_memcpy(copy->mesh.model, identity, sizeof(identity));
        copy->places = SDL_malloc(sizeof(float) * 12 * (size_t)SDL_max(1, copy->count));
        SDL_memcpy((void*)copy->places, crowds[c].places, sizeof(float) * 12 * (size_t)copy->count);
        copy->groups = SDL_malloc(sizeof(BakeCrowdGroup) * (size_t)SDL_max(1, copy->group_count));
        SDL_memcpy((void*)copy->groups, crowds[c].groups, sizeof(BakeCrowdGroup) * (size_t)copy->group_count);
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
    job->result->objects = SDL_calloc((size_t)SDL_max(1, mesh_count), sizeof(BakeObjectEntry));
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
        job->device = BAKE_DEVICE_CPU; // nobody to wait for the graphics card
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

BakeDevice bake_device(const BakeJob* job)
{
    return job->device;
}

void bake_update(BakeJob* job)
{
    bake_gpu_update(job);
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
    // The bake's thread may still be waiting for the graphics card, which is this one's to run.
    while (!bake_done(job) && job->device != BAKE_DEVICE_CPU)
    {
        bake_gpu_update(job);
        SDL_Delay(1);
    }

    if (job->thread)
    {
        SDL_WaitThread(job->thread, NULL);
    }

    bake_gpu_release(job);

    BakeResult* result = SDL_GetAtomicInt(&job->cancel) ? NULL : job->result;

    if (!result)
    {
        bake_free(job->result);
    }

    for (int m = 0; m < job->mesh_count; m++)
    {
        free_mesh(&job->meshes[m]);
    }

    for (int c = 0; c < job->crowd_count; c++)
    {
        free_mesh(&job->crowds[c].mesh);
        SDL_free((void*)job->crowds[c].places);
        SDL_free((void*)job->crowds[c].groups);
    }

    free_crowds(job);
    SDL_free(job->crowds);
    SDL_free(job->meshes);
    free_scene(&job->scene);
    SDL_free(job->volumes);
    SDL_free(job->probe_volumes);
    SDL_free(job->texels);
    SDL_free(job->surface_charts);
    SDL_free(job->surface_triangles);
    SDL_free(job->surface_entries);
    free_tree(&job->tree);
    SDL_free(job->culling_objects_bounds);
    SDL_free(job);

    return result;
}
