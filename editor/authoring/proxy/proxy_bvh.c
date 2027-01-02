#include "proxy/proxy_bvh.h"

#include <SDL3/SDL.h>

#define LEAF_SIZE 4
#define BIN_COUNT 12
#define STACK_SIZE 128

typedef struct
{
    float min[3];
    int first;               // a leaf's first triangle, else its first child : the second one follows it
    float max[3];
    int count;               // 0 : not a leaf
} Node;

typedef struct
{
    float v0[3], e1[3], e2[3];
    int source;
} Triangle;

struct ProxyBvh
{
    Node* nodes;
    int node_count;
    Triangle* triangles;
    int triangle_count;
};

typedef struct
{
    float min[3], max[3];
} Box;

static const Box empty_box = { { 1e30f, 1e30f, 1e30f }, { -1e30f, -1e30f, -1e30f } };

static void grow(Box* box, const float p[3])
{
    for (int axis = 0; axis < 3; axis++)
    {
        box->min[axis] = SDL_min(box->min[axis], p[axis]);
        box->max[axis] = SDL_max(box->max[axis], p[axis]);
    }
}

static void grow_triangle(Box* box, const Triangle* t)
{
    float b[3] = { t->v0[0] + t->e1[0], t->v0[1] + t->e1[1], t->v0[2] + t->e1[2] };
    float c[3] = { t->v0[0] + t->e2[0], t->v0[1] + t->e2[1], t->v0[2] + t->e2[2] };
    grow(box, t->v0);
    grow(box, b);
    grow(box, c);
}

static float half_area(const Box* box)
{
    float d[3] = { box->max[0] - box->min[0], box->max[1] - box->min[1], box->max[2] - box->min[2] };
    return d[0] < 0.0f ? 0.0f : d[0] * d[1] + d[1] * d[2] + d[2] * d[0];
}

static float centroid(const Triangle* t, int axis)
{
    return t->v0[axis] + (t->e1[axis] + t->e2[axis]) / 3.0f;
}

static void build(ProxyBvh* bvh, int index, int first, int count, int depth)
{
    Node* node = &bvh->nodes[index];
    Box box = empty_box;
    Box centers = empty_box;

    for (int i = first; i < first + count; i++)
    {
        float center[3] = { centroid(&bvh->triangles[i], 0), centroid(&bvh->triangles[i], 1), centroid(&bvh->triangles[i], 2) };
        grow_triangle(&box, &bvh->triangles[i]);
        grow(&centers, center);
    }

    SDL_memcpy(node->min, box.min, sizeof(node->min));
    SDL_memcpy(node->max, box.max, sizeof(node->max));
    node->first = first;
    node->count = count;

    if (count <= LEAF_SIZE || depth > STACK_SIZE / 2)
    {
        return;
    }

    // The split whose two sides cost the least to go through (binned surface area heuristic).
    float best = (float)count * half_area(&box);
    int best_axis = -1;
    int best_bin = 0;

    for (int axis = 0; axis < 3; axis++)
    {
        float extent = centers.max[axis] - centers.min[axis];

        if (extent <= 0.0f)
        {
            continue;
        }

        Box bins[BIN_COUNT];
        int counts[BIN_COUNT] = { 0 };

        for (int b = 0; b < BIN_COUNT; b++)
        {
            bins[b] = empty_box;
        }

        for (int i = first; i < first + count; i++)
        {
            int b = SDL_min(BIN_COUNT - 1, (int)((centroid(&bvh->triangles[i], axis) - centers.min[axis]) / extent * BIN_COUNT));
            counts[b]++;
            grow_triangle(&bins[b], &bvh->triangles[i]);
        }

        float right_costs[BIN_COUNT];
        Box side = empty_box;
        int side_count = 0;

        for (int b = BIN_COUNT - 1; b > 0; b--)
        {
            grow(&side, bins[b].min);
            grow(&side, bins[b].max);
            side_count += counts[b];
            right_costs[b] = side_count ? half_area(&side) * (float)side_count : 0.0f;
        }

        side = empty_box;
        side_count = 0;

        for (int b = 0; b + 1 < BIN_COUNT; b++)
        {
            if (counts[b])
            {
                grow(&side, bins[b].min);
                grow(&side, bins[b].max);
            }

            side_count += counts[b];
            float cost = (side_count ? half_area(&side) * (float)side_count : 0.0f) + right_costs[b + 1];

            if (side_count > 0 && side_count < count && cost < best)
            {
                best = cost;
                best_axis = axis;
                best_bin = b;
            }
        }
    }

    if (best_axis < 0)
    {
        return;
    }

    float extent = centers.max[best_axis] - centers.min[best_axis];
    int middle = first;

    for (int i = first; i < first + count; i++)
    {
        int b = SDL_min(BIN_COUNT - 1, (int)((centroid(&bvh->triangles[i], best_axis) - centers.min[best_axis]) / extent * BIN_COUNT));

        if (b <= best_bin)
        {
            Triangle swap = bvh->triangles[middle];
            bvh->triangles[middle++] = bvh->triangles[i];
            bvh->triangles[i] = swap;
        }
    }

    int children = bvh->node_count;
    bvh->node_count += 2;
    node->first = children;
    node->count = 0;
    build(bvh, children, first, middle - first, depth + 1);
    build(bvh, children + 1, middle, first + count - middle, depth + 1);
}

ProxyBvh* proxy_bvh_create(const float* positions, const uint32_t* indices, int triangle_count)
{
    if (triangle_count <= 0)
    {
        return NULL;
    }

    ProxyBvh* bvh = SDL_calloc(1, sizeof(ProxyBvh));
    bvh->triangle_count = triangle_count;
    bvh->triangles = SDL_malloc(sizeof(Triangle) * (size_t)triangle_count);
    bvh->nodes = SDL_malloc(sizeof(Node) * (size_t)triangle_count * 2);

    for (int t = 0; t < triangle_count; t++)
    {
        const float* a = &positions[(size_t)indices[t * 3] * 3];
        const float* b = &positions[(size_t)indices[t * 3 + 1] * 3];
        const float* c = &positions[(size_t)indices[t * 3 + 2] * 3];
        Triangle* triangle = &bvh->triangles[t];
        triangle->source = t;

        for (int axis = 0; axis < 3; axis++)
        {
            triangle->v0[axis] = a[axis];
            triangle->e1[axis] = b[axis] - a[axis];
            triangle->e2[axis] = c[axis] - a[axis];
        }
    }

    bvh->node_count = 1;
    build(bvh, 0, 0, triangle_count, 0);
    return bvh;
}

void proxy_bvh_free(ProxyBvh* bvh)
{
    if (bvh)
    {
        SDL_free(bvh->nodes);
        SDL_free(bvh->triangles);
        SDL_free(bvh);
    }
}

// --- Queries ----------------------------------------------------------------------------------------------------

static float dot(const float a[3], const float b[3])
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void cross(const float a[3], const float b[3], float out[3])
{
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

static float enter_box(const Node* node, const float origin[3], const float inverse[3], float max_t)
{
    float near_t = 0.0f;
    float far_t = max_t;

    for (int axis = 0; axis < 3; axis++)
    {
        float t0 = (node->min[axis] - origin[axis]) * inverse[axis];
        float t1 = (node->max[axis] - origin[axis]) * inverse[axis];
        near_t = SDL_max(near_t, SDL_min(t0, t1));
        far_t = SDL_min(far_t, SDL_max(t0, t1));
    }

    return near_t <= far_t ? near_t : 1e30f;
}

int proxy_bvh_raycast(const ProxyBvh* bvh, const float origin[3], const float direction[3], float max_distance, ProxyHit* out_hit)
{
    float inverse[3];
    int stack[STACK_SIZE];
    int stack_count = 0;
    int found = 0;

    for (int axis = 0; axis < 3; axis++)
    {
        float d = SDL_fabsf(direction[axis]) > 1e-12f ? direction[axis] : 1e-12f;
        inverse[axis] = 1.0f / d;
    }

    out_hit->distance = max_distance;
    stack[stack_count++] = 0;

    while (stack_count > 0)
    {
        const Node* node = &bvh->nodes[stack[--stack_count]];

        if (enter_box(node, origin, inverse, out_hit->distance) > out_hit->distance)
        {
            continue;
        }

        if (node->count == 0)
        {
            const Node* left = &bvh->nodes[node->first];
            float near_left = enter_box(left, origin, inverse, out_hit->distance);
            float near_right = enter_box(left + 1, origin, inverse, out_hit->distance);
            int left_first = near_left <= near_right;

            // The nearest is popped first.
            if (stack_count + 2 <= STACK_SIZE)
            {
                stack[stack_count++] = left_first ? node->first + 1 : node->first;
                stack[stack_count++] = left_first ? node->first : node->first + 1;
            }

            continue;
        }

        for (int i = node->first; i < node->first + node->count; i++)
        {
            const Triangle* triangle = &bvh->triangles[i];
            float p[3], q[3];
            cross(direction, triangle->e2, p);
            float determinant = dot(triangle->e1, p);

            if (determinant == 0.0f)
            {
                continue;
            }

            float scale = 1.0f / determinant;
            float s[3] = { origin[0] - triangle->v0[0], origin[1] - triangle->v0[1], origin[2] - triangle->v0[2] };
            float u = dot(s, p) * scale;
            cross(s, triangle->e1, q);
            float v = dot(direction, q) * scale;
            float t = dot(triangle->e2, q) * scale;

            if (u >= 0.0f && v >= 0.0f && u + v <= 1.0f && t >= 0.0f && t < out_hit->distance)
            {
                out_hit->distance = t;
                out_hit->triangle = triangle->source;
                out_hit->barycentric[0] = 1.0f - u - v;
                out_hit->barycentric[1] = u;
                out_hit->barycentric[2] = v;
                found = 1;
            }
        }
    }

    return found;
}

// The squared distance from a point to a triangle, and where on it (Ericson, Real-Time Collision Detection).
static float closest_on_triangle(const Triangle* t, const float point[3], float out[3])
{
    float ap[3] = { point[0] - t->v0[0], point[1] - t->v0[1], point[2] - t->v0[2] };
    float d1 = dot(t->e1, ap);
    float d2 = dot(t->e2, ap);
    float u = 0.0f, v = 0.0f;
    float d00 = dot(t->e1, t->e1);
    float d01 = dot(t->e1, t->e2);
    float d11 = dot(t->e2, t->e2);
    float d3 = d1 - d00, d4 = d2 - d01; // from the second corner
    float d5 = d1 - d01, d6 = d2 - d11; // from the third
    float va = d3 * d6 - d5 * d4;
    float vb = d5 * d2 - d1 * d6;
    float vc = d1 * d4 - d3 * d2;

    if (d1 <= 0.0f && d2 <= 0.0f)
    {
        u = v = 0.0f;
    }
    else if (d3 >= 0.0f && d4 <= d3)
    {
        u = 1.0f;
    }
    else if (d6 >= 0.0f && d5 <= d6)
    {
        v = 1.0f;
    }
    else if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f)
    {
        u = d1 - d3 != 0.0f ? d1 / (d1 - d3) : 0.0f;
    }
    else if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f)
    {
        v = d2 - d6 != 0.0f ? d2 / (d2 - d6) : 0.0f;
    }
    else if (va <= 0.0f && d4 - d3 >= 0.0f && d5 - d6 >= 0.0f)
    {
        float sum = (d4 - d3) + (d5 - d6);
        v = sum != 0.0f ? (d4 - d3) / sum : 0.0f;
        u = 1.0f - v;
    }
    else
    {
        float sum = va + vb + vc;
        u = sum != 0.0f ? vb / sum : 0.0f;
        v = sum != 0.0f ? vc / sum : 0.0f;
    }

    out[0] = 1.0f - u - v;
    out[1] = u;
    out[2] = v;

    float distance = 0.0f;

    for (int axis = 0; axis < 3; axis++)
    {
        float d = ap[axis] - t->e1[axis] * u - t->e2[axis] * v;
        distance += d * d;
    }

    return distance;
}

static float box_distance(const Node* node, const float point[3])
{
    float distance = 0.0f;

    for (int axis = 0; axis < 3; axis++)
    {
        float d = SDL_max(SDL_max(node->min[axis] - point[axis], point[axis] - node->max[axis]), 0.0f);
        distance += d * d;
    }

    return distance;
}

int proxy_bvh_closest(const ProxyBvh* bvh, const float point[3], const float normal[3], float max_distance, ProxyHit* out_hit)
{
    int stack[STACK_SIZE];
    int stack_count = 0;
    ProxyHit facing, any;
    facing.distance = any.distance = max_distance * max_distance;
    facing.triangle = any.triangle = -1;
    stack[stack_count++] = 0;

    while (stack_count > 0)
    {
        const Node* node = &bvh->nodes[stack[--stack_count]];

        if (box_distance(node, point) > facing.distance)
        {
            continue;
        }

        if (node->count == 0)
        {
            const Node* left = &bvh->nodes[node->first];
            int left_first = box_distance(left, point) <= box_distance(left + 1, point);

            if (stack_count + 2 <= STACK_SIZE)
            {
                stack[stack_count++] = left_first ? node->first + 1 : node->first;
                stack[stack_count++] = left_first ? node->first : node->first + 1;
            }

            continue;
        }

        for (int i = node->first; i < node->first + node->count; i++)
        {
            const Triangle* triangle = &bvh->triangles[i];
            float barycentric[3];
            float distance = closest_on_triangle(triangle, point, barycentric);

            if (distance >= facing.distance)
            {
                continue;
            }

            float n[3];
            cross(triangle->e1, triangle->e2, n);
            float turned = dot(n, normal);
            ProxyHit* hit = turned * turned > 0.12f * dot(n, n) ? &facing : &any;

            if (distance < hit->distance)
            {
                hit->distance = distance;
                hit->triangle = triangle->source;
                SDL_memcpy(hit->barycentric, barycentric, sizeof(barycentric));
            }
        }
    }

    *out_hit = facing.triangle >= 0 ? facing : any;
    out_hit->distance = SDL_sqrtf(out_hit->distance);
    return out_hit->triangle >= 0;
}

int proxy_bvh_near(const ProxyBvh* bvh, const float point[3], float distance)
{
    int stack[STACK_SIZE];
    int stack_count = 0;
    float limit = distance * distance;
    stack[stack_count++] = 0;

    while (stack_count > 0)
    {
        const Node* node = &bvh->nodes[stack[--stack_count]];

        if (node->count == 0)
        {
            const Node* left = &bvh->nodes[node->first];
            float to_left = box_distance(left, point);
            float to_right = box_distance(left + 1, point);
            int left_first = to_left <= to_right;

            if (SDL_max(to_left, to_right) <= limit && stack_count < STACK_SIZE)
            {
                stack[stack_count++] = left_first ? node->first + 1 : node->first;
            }

            if (SDL_min(to_left, to_right) <= limit && stack_count < STACK_SIZE)
            {
                stack[stack_count++] = left_first ? node->first : node->first + 1;
            }

            continue;
        }

        for (int i = node->first; i < node->first + node->count; i++)
        {
            float barycentric[3];

            if (closest_on_triangle(&bvh->triangles[i], point, barycentric) <= limit)
            {
                return 1;
            }
        }
    }

    return 0;
}
