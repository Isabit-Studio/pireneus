#include "proxy/proxy_terrain.h"

#include <math.h>

#include <SDL3/SDL.h>

#define SKIRT_SLOPE 1.5f // how far they go out, for a depth of 1

// --- Its layers -------------------------------------------------------------------------------------------------
//
// The same as terrain_evaluate() in render3d_common.slang, noise included : a proxy has the stains of what it replaces.

static float fract(float value)
{
    return value - floorf(value);
}

static float mix(float a, float b, float t)
{
    return a + (b - a) * t;
}

static float hash12(float x, float y)
{
    float a = fract(x * 0.1031f);
    float b = fract(y * 0.1031f);
    float c = a;
    float d = a * (b + 33.33f) + b * (c + 33.33f) + c * (a + 33.33f);
    return fract((a + d + b + d) * (c + d));
}

static float value_noise(float x, float y)
{
    float ix = floorf(x);
    float iy = floorf(y);
    float fx = x - ix;
    float fy = y - iy;
    float ux = fx * fx * (3.0f - 2.0f * fx);
    float uy = fy * fy * (3.0f - 2.0f * fy);
    return mix(mix(hash12(ix, iy), hash12(ix + 1.0f, iy), ux), mix(hash12(ix, iy + 1.0f), hash12(ix + 1.0f, iy + 1.0f), ux), uy);
}

static float projected_noise(const float p[3], const float projection[3], float scale, float offset)
{
    const float a[3] = { p[0] * scale + offset, p[1] * scale + offset, p[2] * scale + offset };
    return value_noise(a[2], a[1]) * projection[0] + value_noise(a[0], a[2]) * projection[1] + value_noise(a[0], a[1]) * projection[2];
}

static void find_projection(const float normal[3], float out[3])
{
    float sum = 0.0f;

    for (int axis = 0; axis < 3; axis++)
    {
        float squared = normal[axis] * normal[axis];
        out[axis] = squared * squared * squared;
        sum += out[axis];
    }

    float kept = 0.0f;

    for (int axis = 0; axis < 3; axis++)
    {
        out[axis] = SDL_max(out[axis] / SDL_max(sum, 1e-12f) - 0.04f, 0.0f);
        kept += out[axis];
    }

    for (int axis = 0; axis < 3; axis++)
    {
        out[axis] /= SDL_max(kept, 1e-12f);
    }
}

static void projected_uv(const float p[3], int axis, float scale, float out[2])
{
    out[0] = (axis == 0 ? p[2] : p[0]) * scale;
    out[1] = (axis == 1 ? p[2] : -p[1]) * scale;
}

void proxy_terrain_surface(const void* context, const ProxyPoint* point, ProxySurface* out)
{
    const ProxyTerrainLook* look = context;
    const MeshVertex* vertex = &point->vertex;
    const float p[3] = { vertex->x, vertex->y, vertex->z };
    float normal[3] = { vertex->nx, vertex->ny, vertex->nz };
    float weights[TERRAIN_LAYERS] = { vertex->r, vertex->g, vertex->b, vertex->a };
    float length = sqrtf(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);
    float sum = 0.0f;
    float slope[3] = { 0.0f, 0.0f, 0.0f }; // what the normal maps add to the normal
    float projection[3];

    for (int axis = 0; axis < 3; axis++)
    {
        normal[axis] /= SDL_max(length, 1e-12f);
    }

    for (int l = 0; l < TERRAIN_LAYERS; l++)
    {
        weights[l] = SDL_max(weights[l], 0.0f);
        sum += weights[l];
    }

    find_projection(normal, projection);
    SDL_zerop(out);
    float stains = 0.62f + 0.46f * projected_noise(p, projection, 0.045f, 17.3f) + 0.30f * projected_noise(p, projection, 0.31f, 5.7f);
    float grain = 1.0f + 0.45f * (projected_noise(p, projection, 2.3f, 3.1f) - 0.5f) * SDL_clamp(1.5f - point->footprint * 2.3f, 0.0f, 1.0f) +
        0.35f * (projected_noise(p, projection, 9.7f, 8.9f) - 0.5f) * SDL_clamp(1.5f - point->footprint * 9.7f, 0.0f, 1.0f);

    for (int l = 0; l < TERRAIN_LAYERS; l++)
    {
        const ProxyMaterial* layer = &look->layers[l];
        float weight = weights[l] / SDL_max(sum, 1e-4f);
        float footprint = point->footprint * layer->uv_scale[0];
        float albedo[3] = { 0.0f, 0.0f, 0.0f };
        float roughness = 0.0f;
        float metallic = 0.0f;
        float occlusion = 0.0f;

        if (weight < 0.004f)
        {
            continue;
        }

        for (int axis = 0; axis < 3; axis++)
        {
            float w = projection[axis];
            float uv[2];
            float base[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
            float surface[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
            float shade[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
            float tangent[4];

            if (w <= 0.0f)
            {
                continue;
            }

            projected_uv(p, axis, layer->uv_scale[0], uv);

            if (layer->textures[PROXY_BASE_COLOR])
            {
                proxy_texture_sample(layer->textures[PROXY_BASE_COLOR], uv[0], uv[1], footprint, footprint, base);
            }

            if (layer->textures[PROXY_METALLIC_ROUGHNESS])
            {
                proxy_texture_sample(layer->textures[PROXY_METALLIC_ROUGHNESS], uv[0], uv[1], footprint, footprint, surface);
            }

            if (layer->textures[PROXY_OCCLUSION])
            {
                proxy_texture_sample(layer->textures[PROXY_OCCLUSION], uv[0], uv[1], footprint, footprint, shade);
            }

            for (int c = 0; c < 3; c++)
            {
                albedo[c] += w * base[c];
            }

            roughness += w * surface[1];
            metallic += w * surface[2];
            occlusion += w * shade[0];

            if (layer->textures[PROXY_NORMAL])
            {
                proxy_texture_sample(layer->textures[PROXY_NORMAL], uv[0], uv[1], footprint, footprint, tangent);
                float x = tangent[0] * 2.0f - 1.0f;
                float y = (tangent[1] * 2.0f - 1.0f) * (layer->normal_y_down ? -1.0f : 1.0f);
                float scale = layer->normal_scale * weight * w / SDL_max(sqrtf(SDL_clamp(1.0f - x * x - y * y, 0.0f, 1.0f)), 0.2f);

                // Along the image's right, and its top.
                slope[axis == 0 ? 2 : 0] += x * scale;
                slope[axis == 1 ? 2 : 1] += (axis == 1 ? -y : y) * scale;
            }
        }

        float color = mix(1.0f, stains, look->variation[l]) * (layer->textures[PROXY_BASE_COLOR] ? 1.0f : mix(1.0f, grain, look->variation[l]));

        for (int c = 0; c < 3; c++)
        {
            out->base_color[c] += weight * albedo[c] * layer->base_color[c] * color;
        }

        out->roughness += weight * roughness * layer->roughness;
        out->metallic += weight * metallic * layer->metallic;
        out->occlusion += weight * occlusion;
    }

    float along = slope[0] * normal[0] + slope[1] * normal[1] + slope[2] * normal[2];

    for (int axis = 0; axis < 3; axis++)
    {
        out->normal[axis] = normal[axis] * (1.0f - along) + slope[axis];
    }
}

// --- Its borders ------------------------------------------------------------------------------------------------

typedef struct
{
    const ProxySource* source; // of its first triangle
    const MeshVertex* a;
    const MeshVertex* b;
    int first;                 // in its source's indices : of a
    int second;
    int count;
} Edge;

static uint32_t hash_position(uint32_t hash, const MeshVertex* vertex)
{
    uint32_t words[3];
    SDL_memcpy(words, &vertex->x, sizeof(words));

    for (int i = 0; i < 3; i++)
    {
        hash = (hash ^ words[i]) * 0x9E3779B1u;
        hash ^= hash >> 15;
    }

    return hash;
}

static int same_position(const MeshVertex* a, const MeshVertex* b)
{
    return a->x == b->x && a->y == b->y && a->z == b->z;
}

// The same terrain, at the same place : they're in the same space, and their triangles meet.
static int same_ground(const ProxySource* a, const ProxySource* b)
{
    return a->surface_context == b->surface_context && SDL_memcmp(a->transform, b->transform, sizeof(a->transform)) == 0;
}

// Those of a single triangle : a border. Returns how many there are, first in `out_edges`.
static int find_borders(const ProxySource* sources, int source_count, Edge** out_edges)
{
    int edge_count = 0;
    uint32_t size = 64;

    for (int s = 0; s < source_count; s++)
    {
        edge_count += sources[s].surface ? sources[s].index_count : 0;
    }

    while (size < (uint32_t)edge_count)
    {
        size *= 2;
    }

    Edge* edges = edge_count > 0 ? SDL_calloc(size, sizeof(Edge)) : NULL;
    *out_edges = edges;

    for (int s = 0; edges && s < source_count; s++)
    {
        const ProxySource* source = &sources[s];

        for (int i = 0; source->surface && i < source->index_count; i++)
        {
            int next = i % 3 == 2 ? i - 2 : i + 1;
            const MeshVertex* a = &source->vertices[source->indices[i]];
            const MeshVertex* b = &source->vertices[source->indices[next]];
            uint32_t slot = (hash_position(1u, a) + hash_position(1u, b)) & (size - 1);

            for (; edges[slot].count > 0; slot = (slot + 1) & (size - 1))
            {
                const Edge* edge = &edges[slot];

                if (((same_position(edge->a, a) && same_position(edge->b, b)) || (same_position(edge->a, b) && same_position(edge->b, a))) &&
                    same_ground(edge->source, source))
                {
                    break;
                }
            }

            if (edges[slot].count++ == 0)
            {
                edges[slot].source = source;
                edges[slot].a = a;
                edges[slot].b = b;
                edges[slot].first = i;
                edges[slot].second = next;
            }
        }
    }

    int borders = 0;

    for (uint32_t slot = 0; edges && slot < size; slot++)
    {
        if (edges[slot].count == 1)
        {
            edges[borders++] = edges[slot];
        }
    }

    return borders;
}

// A vertex of the borders, and which way is out : along the ground, and away from its triangles.
typedef struct
{
    const ProxySource* source;
    const MeshVertex* vertex;
    float out[3];
} BorderVertex;

static BorderVertex* border_vertex(BorderVertex* table, uint32_t size, const ProxySource* source, const MeshVertex* vertex)
{
    uint32_t slot = hash_position(1u, vertex) & (size - 1);

    while (table[slot].vertex && !(same_position(table[slot].vertex, vertex) && same_ground(table[slot].source, source)))
    {
        slot = (slot + 1) & (size - 1);
    }

    table[slot].vertex = vertex;
    table[slot].source = source;
    return &table[slot];
}

static void remove_along(float v[3], const float axis[3])
{
    float length = axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2];
    float along = (v[0] * axis[0] + v[1] * axis[1] + v[2] * axis[2]) / SDL_max(length, 1e-12f);

    for (int i = 0; i < 3; i++)
    {
        v[i] -= axis[i] * along;
    }
}

static void normalize(float v[3])
{
    float length = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);

    for (int i = 0; i < 3; i++)
    {
        v[i] /= SDL_max(length, 1e-12f);
    }
}

static BorderVertex* find_directions(const Edge* edges, int count, uint32_t* out_size)
{
    uint32_t size = 64;

    while (size < (uint32_t)count * 3)
    {
        size *= 2;
    }

    BorderVertex* table = SDL_calloc(size, sizeof(BorderVertex));
    *out_size = size;

    for (int e = 0; table && e < count; e++)
    {
        const Edge* edge = &edges[e];
        const ProxySource* source = edge->source;
        int third = edge->first / 3 * 9 + 3 - edge->first - edge->second; // its triangle's three add up to that
        const MeshVertex* c = &source->vertices[source->indices[third]];
        const float along[3] = { edge->b->x - edge->a->x, edge->b->y - edge->a->y, edge->b->z - edge->a->z };
        float out[3] = { edge->a->x - c->x, edge->a->y - c->y, edge->a->z - c->z };
        remove_along(out, along);
        normalize(out);

        for (int k = 0; k < 2; k++)
        {
            BorderVertex* vertex = border_vertex(table, size, source, k == 0 ? edge->a : edge->b);

            for (int axis = 0; axis < 3; axis++)
            {
                vertex->out[axis] += out[axis];
            }
        }
    }

    for (uint32_t i = 0; table && i < size; i++)
    {
        if (table[i].vertex)
        {
            const float normal[3] = { table[i].vertex->nx, table[i].vertex->ny, table[i].vertex->nz };
            remove_along(table[i].out, normal);
            normalize(table[i].out);
        }
    }

    return table;
}

void proxy_skirts_create(const ProxySource* sources, int source_count, float depth, ProxySkirts* out)
{
    Edge* edges;
    int border_count = find_borders(sources, source_count, &edges);
    SDL_zerop(out);
    uint32_t table_size = 0;
    BorderVertex* table = border_count > 0 ? find_directions(edges, border_count, &table_size) : NULL;
    out->sources = table ? SDL_calloc((size_t)source_count, sizeof(ProxySource)) : NULL;
    out->lightmaps = border_count > 0 ? SDL_calloc((size_t)source_count, sizeof(ProxyLightmap)) : NULL;

    for (int s = 0; out->sources && out->lightmaps && s < source_count; s++)
    {
        const ProxySource* source = &sources[s];
        int count = 0;

        for (int e = 0; e < border_count; e++)
        {
            count += edges[e].source == source;
        }

        MeshVertex* vertices = count > 0 ? SDL_malloc(sizeof(MeshVertex) * 4 * (size_t)count) : NULL;
        uint32_t* indices = count > 0 ? SDL_malloc(sizeof(uint32_t) * 6 * (size_t)count) : NULL;
        float* uvs = count > 0 && source->lightmap ? SDL_malloc(sizeof(float) * 8 * (size_t)count) : NULL;
        const float* m = source->transform;
        float local_depth = depth / SDL_max(sqrtf(m[1] * m[1] + m[5] * m[5] + m[9] * m[9]), 1e-6f);

        if (!vertices || !indices || (source->lightmap && !uvs))
        {
            SDL_free(vertices);
            SDL_free(indices);
            SDL_free(uvs);
            continue;
        }

        count = 0;

        for (int e = 0; e < border_count; e++)
        {
            static const uint32_t corners[6] = { 0, 2, 1, 1, 2, 3 }; // facing what's past the border

            if (edges[e].source != source)
            {
                continue;
            }

            for (int i = 0; i < 4; i++)
            {
                uint32_t from = source->indices[i % 2 == 0 ? edges[e].first : edges[e].second];
                MeshVertex* vertex = &vertices[count * 4 + i];
                *vertex = source->vertices[from];

                if (i >= 2)
                {
                    const float* away = border_vertex(table, table_size, source, &source->vertices[from])->out;
                    vertex->x += (away[0] * SKIRT_SLOPE - vertex->nx) * local_depth;
                    vertex->y += (away[1] * SKIRT_SLOPE - vertex->ny) * local_depth;
                    vertex->z += (away[2] * SKIRT_SLOPE - vertex->nz) * local_depth;
                }

                if (uvs)
                {
                    uvs[(count * 4 + i) * 2] = source->lightmap->uvs[from * 2];
                    uvs[(count * 4 + i) * 2 + 1] = source->lightmap->uvs[from * 2 + 1];
                }
            }

            for (int i = 0; i < 6; i++)
            {
                indices[count * 6 + i] = (uint32_t)count * 4 + corners[i];
            }

            count++;
        }

        ProxySource* skirt = &out->sources[out->count];
        *skirt = *source;
        skirt->vertices = vertices;
        skirt->indices = indices;
        skirt->index_count = count * 6;

        if (uvs)
        {
            out->lightmaps[out->count] = *source->lightmap;
            out->lightmaps[out->count].uvs = uvs;
            skirt->lightmap = &out->lightmaps[out->count];
        }

        out->count++;
    }

    SDL_free(table);
    SDL_free(edges);
}

void proxy_skirts_free(ProxySkirts* skirts)
{
    for (int i = 0; i < skirts->count; i++)
    {
        SDL_free((void*)skirts->sources[i].vertices);
        SDL_free((void*)skirts->sources[i].indices);
        SDL_free((void*)skirts->lightmaps[i].uvs);
    }

    SDL_free(skirts->sources);
    SDL_free(skirts->lightmaps);
    SDL_zerop(skirts);
}
