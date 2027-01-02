#include "proxy/proxy_bake.h"

#include <SDL3/SDL.h>

#include "proxy/proxy_bvh.h"
#include "proxy/proxy_simplify.h"
#include "proxy/proxy_unwrap.h"
#include "renderer/render3d/half_float.h"

// Texels around each chart and tile, that repeat their border : for filtering, and the first levels. Even, as the
// rectangles are, so that the lightmap's texels (twice as wide) never belong to two of them.
#define PADDING 2
// Large charts have more of it : seen at a grazing angle, a pixel on their border covers many texels past it.
#define MAX_PADDING 8
#define LIGHTMAP_SCALE 2
#define CUTOUT_ALPHA 0.5f
// What's cut out : how many layers of it are enough across a cell a few pieces wide. A tree has dozens, that hide each
// other.
#define CUTOUT_LAYERS 1.0f
#define TILE_STEPS 8.0f
// How much wider than asked the texels may be when that makes the texture half as large.
#define TEXEL_SLACK 1.25f
// To tell whether a triangle can be seen : at least, and for those larger than what the surface may move by, one for each
// square of that size, up to a limit. A wall that goes through others may only show in a corner.
#define HIDDEN_RAYS 48
#define MAX_HIDDEN_RAYS 4096
#define MAX_THREADS 64

typedef struct
{
    int source;
    int first;               // its triangle's first index, in the source's
} SourceTriangle;

typedef struct
{
    const ProxySource* sources;
    int source_count;
    const ProxySettings* settings;
    ProxyMesh* out;
    float (*normal_matrices)[9]; // per source
    float* source_scales;    // per source : how much larger it is in the proxy

    SourceTriangle* triangles; // the opaque sources', in the BVH's order
    int triangle_count;
    ProxyBvh* bvh;
    ProxyBvh* proxy_bvh;     // the proxy's own opaque triangles
    float reach;             // how far along its normal a texel looks for what it stands for

    int opaque_vertex_count;
    float texel_size;
    int* texel_triangles;    // per texel : the proxy's triangle that covers it, -1 : none, or -2 - tile
    float (*texel_points)[2]; // where in it : the weights of its second and third corners
    float (*emissive)[3];
    float (*light)[4];
    SDL_AtomicInt next_row;
    SDL_AtomicInt unlit_texels;
    SDL_AtomicInt lit_texels;
} Baker;

void proxy_default_material(ProxyMaterial* material)
{
    SDL_zerop(material);
    material->base_color[0] = material->base_color[1] = material->base_color[2] = material->base_color[3] = 1.0f;
    material->roughness = 0.5f;
    material->normal_scale = 1.0f;
    material->occlusion_strength = 1.0f;
    material->uv_scale[0] = material->uv_scale[1] = 1.0f;
}

void proxy_default_settings(ProxySettings* settings)
{
    SDL_zerop(settings);
    settings->max_error = 0.05f;
    settings->texel_size = 0.05f;
    settings->max_texture_size = 2048;
    settings->drop_size = 0.1f;
    settings->remove_hidden = 1;
    settings->cutout_size = 0.4f;
    settings->samples = 4;
    settings->lightmap = 1;
}

static int cancelled(const Baker* b)
{
    return b->settings->cancelled && SDL_GetAtomicInt(b->settings->cancelled);
}

// --- Vectors ----------------------------------------------------------------------------------------------------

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

static float normalize(float v[3])
{
    float length = SDL_sqrtf(dot(v, v));

    for (int axis = 0; length > 0.0f && axis < 3; axis++)
    {
        v[axis] /= length;
    }

    return length;
}

static void transform_point(const float m[16], const float p[3], float out[3])
{
    for (int row = 0; row < 3; row++)
    {
        out[row] = m[row * 4] * p[0] + m[row * 4 + 1] * p[1] + m[row * 4 + 2] * p[2] + m[row * 4 + 3];
    }
}

static void rotate(const float m[9], const float v[3], float out[3])
{
    for (int row = 0; row < 3; row++)
    {
        out[row] = m[row * 3] * v[0] + m[row * 3 + 1] * v[1] + m[row * 3 + 2] * v[2];
    }
}

// Normals transform by the cofactors of the upper 3x3, as render3d_add() has it.
static void normal_matrix(const float m[16], float out[9])
{
    float a = m[0], b = m[1], c = m[2];
    float d = m[4], e = m[5], f = m[6];
    float g = m[8], h = m[9], i = m[10];
    float cofactors[9] = { e * i - f * h, f * g - d * i, d * h - e * g, c * h - b * i, a * i - c * g, b * g - a * h, b * f - c * e, c * d - a * f, a * e - b * d };
    float sign = a * cofactors[0] + b * cofactors[1] + c * cofactors[2] < 0.0f ? -1.0f : 1.0f;

    for (int n = 0; n < 9; n++)
    {
        out[n] = cofactors[n] * sign;
    }
}

static float uniform_scale(const float m[16])
{
    float c0[3] = { m[0], m[4], m[8] };
    float c1[3] = { m[1], m[5], m[9] };
    float c2[3] = { m[2], m[6], m[10] };
    return (SDL_sqrtf(dot(c0, c0)) + SDL_sqrtf(dot(c1, c1)) + SDL_sqrtf(dot(c2, c2))) / 3.0f;
}

static uint32_t next_random(uint32_t* state)
{
    *state = *state * 747796405u + 2891336453u;
    uint32_t word = ((*state >> ((*state >> 28) + 4)) ^ *state) * 277803737u;
    return (word >> 22) ^ word;
}

static float random_float(uint32_t* state)
{
    return (float)(next_random(state) >> 8) / 16777216.0f;
}

// --- The sources' surfaces --------------------------------------------------------------------------------------

static int is_cutout(const ProxySource* source)
{
    return !source->surface && source->material && source->material->alpha_cutoff > 0.0f;
}

static void interpolate(const ProxySource* source, int first, const float weights[3], MeshVertex* out)
{
    const float* corners[3];
    float* to = &out->x;

    for (int k = 0; k < 3; k++)
    {
        corners[k] = &source->vertices[source->indices[first + k]].x;
    }

    for (int i = 0; i < (int)(sizeof(MeshVertex) / sizeof(float)); i++)
    {
        to[i] = corners[0][i] * weights[0] + corners[1][i] * weights[1] + corners[2][i] * weights[2];
    }

    out->tw = corners[0][15];
}

// How much of the texture a meter of the mesh covers, along u and v.
static void uv_density(const ProxySource* source, int first, float out[2])
{
    const MeshVertex* a = &source->vertices[source->indices[first]];
    const MeshVertex* b = &source->vertices[source->indices[first + 1]];
    const MeshVertex* c = &source->vertices[source->indices[first + 2]];
    float e1[3] = { b->x - a->x, b->y - a->y, b->z - a->z };
    float e2[3] = { c->x - a->x, c->y - a->y, c->z - a->z };
    float n[3];
    cross(e1, e2, n);
    float area = SDL_sqrtf(dot(n, n));
    float uv_area = SDL_fabsf((b->u - a->u) * (c->v - a->v) - (c->u - a->u) * (b->v - a->v));
    out[0] = out[1] = area > 1e-20f ? SDL_sqrtf(uv_area / area) : 0.0f;
}

// What the renderer's shaders compute from a material (evaluate_surface(), in render3d_common.slang).
static void material_surface(const ProxyMaterial* material, const MeshVertex* vertex, const float footprint[2], ProxySurface* out, float* out_alpha)
{
    float u = vertex->u * material->uv_scale[0] + material->uv_offset[0];
    float v = vertex->v * material->uv_scale[1] + material->uv_offset[1];
    float fu = footprint[0] * SDL_fabsf(material->uv_scale[0]);
    float fv = footprint[1] * SDL_fabsf(material->uv_scale[1]);
    float texel[4];
    const float* color = &vertex->r;
    *out_alpha = material->base_color[3];

    for (int c = 0; c < 3; c++)
    {
        out->base_color[c] = material->base_color[c] * (material->ignore_vertex_color ? 1.0f : color[c]);
        out->emissive[c] = material->emissive[c];
        out->normal[c] = (&vertex->nx)[c];
    }

    if (material->textures[PROXY_BASE_COLOR])
    {
        proxy_texture_sample(material->textures[PROXY_BASE_COLOR], u, v, fu, fv, texel);
        out->base_color[0] *= texel[0];
        out->base_color[1] *= texel[1];
        out->base_color[2] *= texel[2];
        *out_alpha *= texel[3];
    }

    out->metallic = material->metallic;
    out->roughness = material->roughness;

    if (material->textures[PROXY_METALLIC_ROUGHNESS])
    {
        proxy_texture_sample(material->textures[PROXY_METALLIC_ROUGHNESS], u, v, fu, fv, texel);
        out->roughness *= texel[1];
        out->metallic *= texel[2];
    }

    if (material->textures[PROXY_EMISSIVE])
    {
        proxy_texture_sample(material->textures[PROXY_EMISSIVE], u, v, fu, fv, texel);
        out->emissive[0] *= texel[0];
        out->emissive[1] *= texel[1];
        out->emissive[2] *= texel[2];
    }

    out->occlusion = 1.0f;

    if (material->textures[PROXY_OCCLUSION])
    {
        proxy_texture_sample(material->textures[PROXY_OCCLUSION], u, v, fu, fv, texel);
        out->occlusion += (texel[0] - 1.0f) * material->occlusion_strength;
    }

    if (material->textures[PROXY_NORMAL])
    {
        float n[3] = { vertex->nx, vertex->ny, vertex->nz };
        normalize(n);
        float along = dot(&vertex->tx, n);
        float t[3] = { vertex->tx - n[0] * along, vertex->ty - n[1] * along, vertex->tz - n[2] * along };
        normalize(t);
        float b[3];
        cross(n, t, b);

        proxy_texture_sample(material->textures[PROXY_NORMAL], u, v, fu, fv, texel);
        float x = texel[0] * 2.0f - 1.0f;
        float y = (texel[1] * 2.0f - 1.0f) * (material->normal_y_down ? -1.0f : 1.0f) * (vertex->tw < 0.0f ? -1.0f : 1.0f);
        float z = SDL_sqrtf(SDL_max(0.0f, 1.0f - x * x - y * y));

        for (int c = 0; c < 3; c++)
        {
            out->normal[c] = (t[c] * x + b[c] * y) * material->normal_scale + n[c] * z;
        }
    }
}

static void source_surface(const Baker* baker, int index, int first, const float weights[3], float footprint, ProxySurface* out)
{
    const ProxySource* source = &baker->sources[index];
    ProxyPoint point;
    float normal[3];
    interpolate(source, first, weights, &point.vertex);
    point.footprint = footprint / baker->source_scales[index];

    if (source->surface)
    {
        source->surface(source->surface_context, &point, out);
    }
    else
    {
        float density[2];
        float alpha;
        uv_density(source, first, density);
        density[0] *= point.footprint;
        density[1] *= point.footprint;
        material_surface(source->material, &point.vertex, density, out, &alpha);
    }

    SDL_memcpy(normal, out->normal, sizeof(normal));
    rotate(baker->normal_matrices[index], normal, out->normal);
    normalize(out->normal);
}

// A lightmap's charts have no border around them : only what's between the triangle's own texels can be read.
static int source_light(const ProxySource* source, int first, const float weights[3], float out[4])
{
    const ProxyLightmap* lightmap = source->lightmap;

    if (!lightmap || !lightmap->pixels)
    {
        return 0;
    }

    float uv[2] = { 0.0f, 0.0f };
    float low[2] = { 1e30f, 1e30f };
    float high[2] = { -1e30f, -1e30f };
    const int size[2] = { lightmap->width, lightmap->height };

    for (int k = 0; k < 3; k++)
    {
        const float* corner = &lightmap->uvs[(size_t)source->indices[first + k] * 2];

        for (int axis = 0; axis < 2; axis++)
        {
            uv[axis] += corner[axis] * weights[k];
            low[axis] = SDL_min(low[axis], corner[axis]);
            high[axis] = SDL_max(high[axis], corner[axis]);
        }
    }

    int base[2], next[2];
    float blend[2];

    for (int axis = 0; axis < 2; axis++)
    {
        float position = SDL_clamp(uv[axis], low[axis], high[axis]) * (float)size[axis] - 0.5f;
        base[axis] = SDL_clamp((int)SDL_floorf(position + 1e-3f), 0, size[axis] - 1);
        blend[axis] = SDL_clamp(position - (float)base[axis], 0.0f, 1.0f);
        next[axis] = blend[axis] > 1e-2f ? SDL_min(base[axis] + 1, size[axis] - 1) : base[axis];
    }

    SDL_memset(out, 0, sizeof(float) * 4);

    for (int j = 0; j < 2; j++)
    {
        for (int i = 0; i < 2; i++)
        {
            const uint16_t* texel = &lightmap->pixels[((size_t)(j ? next[1] : base[1]) * (size_t)size[0] + (size_t)(i ? next[0] : base[0])) * 4];
            float weight = (i ? blend[0] : 1.0f - blend[0]) * (j ? blend[1] : 1.0f - blend[1]);

            for (int c = 0; c < 4; c++)
            {
                out[c] += weight * half_to_float(texel[c]);
            }
        }
    }

    return 1;
}

// --- Geometry ---------------------------------------------------------------------------------------------------

// A source's triangles in the proxy's space, with only the vertices they use.
static void append_source(const ProxySource* source, ProxyGeometry* geometry, int* vertex_capacity)
{
    int table_size = 16;

    while (table_size < source->index_count * 2)
    {
        table_size *= 2;
    }

    int* table = SDL_malloc(sizeof(int) * (size_t)table_size);
    uint32_t* keys = SDL_malloc(sizeof(uint32_t) * (size_t)table_size);
    SDL_memset(table, 0xFF, sizeof(int) * (size_t)table_size);

    for (int i = 0; i < source->index_count; i++)
    {
        uint32_t index = source->indices[i];
        uint32_t slot = (index * 2654435761u >> 7) & (uint32_t)(table_size - 1);

        while (table[slot] >= 0 && keys[slot] != index)
        {
            slot = (slot + 1) & (uint32_t)(table_size - 1);
        }

        if (table[slot] < 0)
        {
            if (geometry->vertex_count == *vertex_capacity)
            {
                *vertex_capacity = SDL_max(1024, *vertex_capacity * 2);
                geometry->positions = SDL_realloc(geometry->positions, sizeof(float) * 3 * (size_t)*vertex_capacity);
            }

            transform_point(source->transform, &source->vertices[index].x, &geometry->positions[(size_t)geometry->vertex_count * 3]);
            table[slot] = geometry->vertex_count++;
            keys[slot] = index;
        }

        geometry->indices[geometry->index_count++] = (uint32_t)table[slot];
    }

    SDL_free(table);
    SDL_free(keys);
}

// Which sides of its triangles can be seen from outside of the proxy. Those with none go away : rooms behind their walls,
// the ground under a building. Those seen from behind rather than from the front are turned around : once simplified, a
// thin panel is a single sheet, that may have kept its inner side, and it's the outer one that must be baked.
static void keep_visible(const Baker* b, ProxyGeometry* geometry)
{
    int triangle_count = geometry->index_count / 3;
    ProxyBvh* bvh = proxy_bvh_create(geometry->positions, geometry->indices, triangle_count);
    int kept = 0;
    float size = 0.0f;

    if (!bvh)
    {
        return;
    }

    for (int axis = 0; axis < 3; axis++)
    {
        float low = 1e30f, high = -1e30f;

        for (int v = 0; v < geometry->vertex_count; v++)
        {
            low = SDL_min(low, geometry->positions[v * 3 + axis]);
            high = SDL_max(high, geometry->positions[v * 3 + axis]);
        }

        size += high - low;
    }

    for (int t = 0; t < triangle_count; t++)
    {
        uint32_t* ix = &geometry->indices[t * 3];
        const float* a = &geometry->positions[(size_t)ix[0] * 3];
        const float* p1 = &geometry->positions[(size_t)ix[1] * 3];
        const float* p2 = &geometry->positions[(size_t)ix[2] * 3];
        float e1[3] = { p1[0] - a[0], p1[1] - a[1], p1[2] - a[2] };
        float e2[3] = { p2[0] - a[0], p2[1] - a[1], p2[2] - a[2] };
        float n[3];
        cross(e1, e2, n);
        float area = normalize(n) * 0.5f;

        if (area <= 0.0f || cancelled(b))
        {
            continue;
        }

        float square = SDL_max(b->settings->max_error * b->settings->max_error, 1e-12f);
        int ray_count = (int)SDL_clamp(area / square, (float)HIDDEN_RAYS, (float)MAX_HIDDEN_RAYS);
        int seen[2] = { 0, 0 };
        int is_near = 0; // the outside
        uint32_t random = (uint32_t)t * 2654435761u + 1u;

        float first_u = random_float(&random);
        float first_v = random_float(&random);

        // Enough once both sides are known to be seen : neither is turned around then. Past the first ones, once it's seen.
        for (int r = 0; r < ray_count && (seen[0] < 4 || seen[1] < 1) && (r < HIDDEN_RAYS || seen[0] + seen[1] + is_near == 0); r++)
        {
            // Evenly over the triangle (Roberts' R2 sequence), the same points for both sides.
            float u = first_u + (float)(r / 2) * 0.7548777f;
            float v = first_v + (float)(r / 2) * 0.5698403f;
            u -= SDL_floorf(u);
            v -= SDL_floorf(v);

            if (u + v > 1.0f)
            {
                u = 1.0f - u;
                v = 1.0f - v;
            }

            // Around the normal, on one side then on the other.
            int side = r & 1;
            float angle = random_float(&random) * 2.0f * SDL_PI_F;
            float z = random_float(&random) * 2.0f - 1.0f;
            float ring = SDL_sqrtf(SDL_max(0.0f, 1.0f - z * z));
            float direction[3] = { ring * SDL_cosf(angle) + n[0] * 1.001f, z + n[1] * 1.001f, ring * SDL_sinf(angle) + n[2] * 1.001f };
            float origin[3];

            for (int axis = 0; axis < 3; axis++)
            {
                direction[axis] = side ? -direction[axis] : direction[axis];
                origin[axis] = a[axis] + e1[axis] * u + e2[axis] * v + n[axis] * (side ? -1.0f : 1.0f) * size * 1e-5f;
            }

            ProxyHit hit;
            normalize(direction);
            int is_hidden = proxy_bvh_raycast(bvh, origin, direction, size * 2.0f, &hit);
            seen[side] += !is_hidden;

            if (is_hidden && side == 0 && !is_near && hit.distance < b->settings->crack_size)
            {
                for (int axis = 0; axis < 3; axis++)
                {
                    origin[axis] += direction[axis] * b->settings->crack_size;
                }

                is_near = !proxy_bvh_raycast(bvh, origin, direction, size * 2.0f, &hit);
            }
        }

        if (seen[0] + seen[1] == 0 && !is_near && b->settings->remove_hidden)
        {
            continue;
        }

        uint32_t corners[3] = { ix[0], ix[1], ix[2] };

        if (seen[1] > seen[0] * 3 && !is_near)
        {
            corners[1] = ix[2];
            corners[2] = ix[1];
        }

        SDL_memcpy(&geometry->indices[kept * 3], corners, sizeof(corners));
        kept++;
    }

    geometry->index_count = kept * 3;
    proxy_bvh_free(bvh);
}

// --- Cutouts ----------------------------------------------------------------------------------------------------

typedef struct
{
    int source;
    int first;               // its index in the source
    float position[3][3];
    float uv[3][2];          // the material's own, its scale and offset applied, near its tile's
    int tile;
    int piece;
} CutoutTriangle;

// Triangles connected to each other : a leaf, or a bunch of them.
typedef struct
{
    float min[3], max[3];
    float area;              // without its holes
    int cell;                // the first piece of those around it
} CutoutPiece;

typedef struct
{
    CutoutTriangle* triangles;
    int count;
    int capacity;
    CutoutPiece* pieces;
    int piece_count;
    int piece_capacity;
    ProxyTile* tiles;
    int* tile_sources;       // the first source with this material
    float* tile_density;     // meters per unit of UV, on average
    int tile_count;
} Cutouts;

static int find_tile(Cutouts* cutouts, int source, uint64_t id)
{
    for (int t = 0; id && t < cutouts->tile_count; t++)
    {
        if (cutouts->tiles[t].id == id)
        {
            return t;
        }
    }

    int tile = cutouts->tile_count++;
    cutouts->tiles = SDL_realloc(cutouts->tiles, sizeof(ProxyTile) * (size_t)cutouts->tile_count);
    cutouts->tile_sources = SDL_realloc(cutouts->tile_sources, sizeof(int) * (size_t)cutouts->tile_count);
    cutouts->tile_density = SDL_realloc(cutouts->tile_density, sizeof(float) * (size_t)cutouts->tile_count);
    SDL_zero(cutouts->tiles[tile]);
    cutouts->tiles[tile].id = id;
    cutouts->tiles[tile].uv_min[0] = cutouts->tiles[tile].uv_min[1] = 1e30f;
    cutouts->tiles[tile].uv_max[0] = cutouts->tiles[tile].uv_max[1] = -1e30f;
    cutouts->tile_sources[tile] = source;
    return tile;
}

static int find_root(int* parents, int v)
{
    while (parents[v] != v)
    {
        parents[v] = parents[parents[v]];
        v = parents[v];
    }

    return v;
}

// A source's leaves and the like, by connected pieces.
static void append_cutout(const Baker* b, int index, Cutouts* cutouts)
{
    const ProxySource* source = &b->sources[index];
    const ProxyMaterial* material = source->material;
    ProxyGeometry geometry;
    int capacity = 0;
    SDL_zero(geometry);
    geometry.indices = SDL_malloc(sizeof(uint32_t) * (size_t)SDL_max(1, source->index_count));
    append_source(source, &geometry, &capacity);

    int* welded = proxy_weld(geometry.positions, 3, geometry.vertex_count);
    int* parents = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, geometry.vertex_count));
    int* pieces = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, geometry.vertex_count));
    int tile = find_tile(cutouts, index, material->id);

    for (int v = 0; v < geometry.vertex_count; v++)
    {
        parents[v] = v;
        pieces[v] = -1;
    }

    for (int i = 0; i < geometry.index_count; i++)
    {
        int a = find_root(parents, welded[geometry.indices[i]]);
        int c = find_root(parents, welded[geometry.indices[i - i % 3]]);
        parents[a] = c;
    }

    for (int i = 0; i + 2 < geometry.index_count; i += 3)
    {
        int root = find_root(parents, welded[geometry.indices[i]]);

        if (pieces[root] < 0)
        {
            if (cutouts->piece_count == cutouts->piece_capacity)
            {
                cutouts->piece_capacity = SDL_max(256, cutouts->piece_capacity * 2);
                cutouts->pieces = SDL_realloc(cutouts->pieces, sizeof(CutoutPiece) * (size_t)cutouts->piece_capacity);
            }

            CutoutPiece* piece = &cutouts->pieces[cutouts->piece_count];
            pieces[root] = cutouts->piece_count++;
            piece->min[0] = piece->min[1] = piece->min[2] = 1e30f;
            piece->max[0] = piece->max[1] = piece->max[2] = -1e30f;
            piece->area = 0.0f;
        }

        if (cutouts->count == cutouts->capacity)
        {
            cutouts->capacity = SDL_max(1024, cutouts->capacity * 2);
            cutouts->triangles = SDL_realloc(cutouts->triangles, sizeof(CutoutTriangle) * (size_t)cutouts->capacity);
        }

        CutoutTriangle* triangle = &cutouts->triangles[cutouts->count++];
        CutoutPiece* piece = &cutouts->pieces[pieces[root]];
        float low[2] = { 1e30f, 1e30f };
        float high[2] = { -1e30f, -1e30f };
        triangle->source = index;
        triangle->first = i;
        triangle->tile = tile;
        triangle->piece = pieces[root];

        for (int k = 0; k < 3; k++)
        {
            const MeshVertex* vertex = &source->vertices[source->indices[i + k]];
            SDL_memcpy(triangle->position[k], &geometry.positions[(size_t)geometry.indices[i + k] * 3], sizeof(float) * 3);
            triangle->uv[k][0] = vertex->u * material->uv_scale[0] + material->uv_offset[0];
            triangle->uv[k][1] = vertex->v * material->uv_scale[1] + material->uv_offset[1];

            for (int axis = 0; axis < 3; axis++)
            {
                piece->min[axis] = SDL_min(piece->min[axis], triangle->position[k][axis]);
                piece->max[axis] = SDL_max(piece->max[axis], triangle->position[k][axis]);
            }

            for (int axis = 0; axis < 2; axis++)
            {
                low[axis] = SDL_min(low[axis], triangle->uv[k][axis]);
                high[axis] = SDL_max(high[axis], triangle->uv[k][axis]);
            }
        }

        // How much of it isn't cut out : its texture's alpha, on a level where it's a texel or two.
        float e1[3], e2[3], n[3];
        float texel[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

        for (int axis = 0; axis < 3; axis++)
        {
            e1[axis] = triangle->position[1][axis] - triangle->position[0][axis];
            e2[axis] = triangle->position[2][axis] - triangle->position[0][axis];
        }

        if (material->textures[PROXY_BASE_COLOR])
        {
            proxy_texture_sample(material->textures[PROXY_BASE_COLOR], (triangle->uv[0][0] + triangle->uv[1][0] + triangle->uv[2][0]) / 3.0f,
                (triangle->uv[0][1] + triangle->uv[1][1] + triangle->uv[2][1]) / 3.0f, (high[0] - low[0]) * 0.5f, (high[1] - low[1]) * 0.5f, texel);
        }

        cross(e1, e2, n);
        piece->area += SDL_sqrtf(dot(n, n)) * 0.5f * texel[3];

        // The texture repeats : back to its first copy, where the tile is.
        for (int axis = 0; axis < 2; axis++)
        {
            float whole = SDL_floorf(low[axis] + 1e-3f);

            for (int k = 0; k < 3; k++)
            {
                float* uv = &triangle->uv[k][axis];
                *uv = SDL_min(*uv - whole, 2.0f); // a tile of two copies at most : past them, its border
            }
        }
    }

    proxy_geometry_free(&geometry);
    SDL_free(welded);
    SDL_free(parents);
    SDL_free(pieces);
}

static float piece_size(const CutoutPiece* piece)
{
    float d[3] = { piece->max[0] - piece->min[0], piece->max[1] - piece->min[1], piece->max[2] - piece->min[2] };
    return SDL_sqrtf(dot(d, d));
}

// Fewer pieces, larger, that cover as much (Cook et al., Stochastic Simplification of Aggregate Detail) ; fewer still where
// they're many layers deep. Large ones with nothing behind, a fence or a curtain, all stay.
static void prune_cutouts(const Baker* b, Cutouts* cutouts)
{
    float wanted = b->settings->cutout_size;
    int table_size = 16;

    if (wanted <= 0.0f || cutouts->piece_count == 0)
    {
        return;
    }

    while (table_size < cutouts->piece_count * 2)
    {
        table_size *= 2;
    }

    int* table = SDL_malloc(sizeof(int) * (size_t)table_size);
    int (*cells)[3] = SDL_malloc(sizeof(int) * 3 * (size_t)cutouts->piece_count);
    float* areas = SDL_calloc((size_t)cutouts->piece_count, sizeof(float));
    float* stretches = SDL_malloc(sizeof(float) * (size_t)cutouts->piece_count);
    float cell = wanted * 2.0f;
    SDL_memset(table, 0xFF, sizeof(int) * (size_t)table_size);

    for (int p = 0; p < cutouts->piece_count; p++)
    {
        CutoutPiece* piece = &cutouts->pieces[p];

        for (int axis = 0; axis < 3; axis++)
        {
            cells[p][axis] = (int)SDL_floorf((piece->min[axis] + piece->max[axis]) * 0.5f / cell);
        }

        uint32_t slot = ((uint32_t)cells[p][0] * 73856093u ^ (uint32_t)cells[p][1] * 19349663u ^ (uint32_t)cells[p][2] * 83492791u) & (uint32_t)(table_size - 1);

        while (table[slot] >= 0 && SDL_memcmp(cells[table[slot]], cells[p], sizeof(cells[p])) != 0)
        {
            slot = (slot + 1) & (uint32_t)(table_size - 1);
        }

        if (table[slot] < 0)
        {
            table[slot] = p;
        }

        piece->cell = table[slot];
        areas[table[slot]] += piece->area;
    }

    for (int p = 0; p < cutouts->piece_count; p++)
    {
        const CutoutPiece* piece = &cutouts->pieces[p];
        float size = piece_size(piece);

        // Seen from any side, a piece shows half of its area on average. Those larger than the cell cover others too.
        float around = SDL_max(cell, size);
        float layers = areas[piece->cell] * 0.5f / (around * around);
        float enough = SDL_min(1.0f, CUTOUT_LAYERS / SDL_max(layers, 1e-6f));
        float ratio = size / wanted;
        float keep = SDL_clamp(enough * SDL_min(1.0f, ratio * ratio), 1.0f / 256.0f, 1.0f);

        // By where it is : the same pieces each time it's baked.
        float center[3] = { piece->min[0] + piece->max[0], piece->min[1] + piece->max[1], piece->min[2] + piece->max[2] };
        uint32_t bits[3];
        SDL_memcpy(bits, center, sizeof(bits));
        uint32_t random = bits[0] * 73856093u ^ bits[1] * 19349663u ^ bits[2] * 83492791u;
        next_random(&random);
        stretches[p] = random_float(&random) < keep ? SDL_sqrtf(SDL_max(1.0f, enough / keep)) : 0.0f;
    }

    int kept = 0;

    for (int i = 0; i < cutouts->count; i++)
    {
        CutoutTriangle triangle = cutouts->triangles[i];
        const CutoutPiece* piece = &cutouts->pieces[triangle.piece];
        float stretch = stretches[triangle.piece];

        if (stretch <= 0.0f)
        {
            continue;
        }

        for (int k = 0; k < 3; k++)
        {
            for (int axis = 0; axis < 3; axis++)
            {
                float center = (piece->min[axis] + piece->max[axis]) * 0.5f;
                triangle.position[k][axis] = center + (triangle.position[k][axis] - center) * stretch;
            }
        }

        cutouts->triangles[kept++] = triangle;
    }

    cutouts->count = kept;
    SDL_free(table);
    SDL_free(cells);
    SDL_free(areas);
    SDL_free(stretches);
}

// What the tiles hold of their textures, and how large it's seen, once their triangles are in place.
static void measure_tiles(Cutouts* cutouts)
{
    double* areas = SDL_calloc((size_t)SDL_max(1, cutouts->tile_count) * 2, sizeof(double));

    for (int i = 0; i < cutouts->count; i++)
    {
        const CutoutTriangle* t = &cutouts->triangles[i];
        ProxyTile* tile = &cutouts->tiles[t->tile];
        float e1[3], e2[3], n[3];

        for (int axis = 0; axis < 3; axis++)
        {
            e1[axis] = t->position[1][axis] - t->position[0][axis];
            e2[axis] = t->position[2][axis] - t->position[0][axis];
        }

        for (int k = 0; k < 6; k++)
        {
            tile->uv_min[k & 1] = SDL_min(tile->uv_min[k & 1], t->uv[k >> 1][k & 1]);
            tile->uv_max[k & 1] = SDL_max(tile->uv_max[k & 1], t->uv[k >> 1][k & 1]);
        }

        cross(e1, e2, n);
        areas[t->tile * 2] += SDL_sqrtf(dot(n, n));
        areas[t->tile * 2 + 1] += SDL_fabsf((t->uv[1][0] - t->uv[0][0]) * (t->uv[2][1] - t->uv[0][1]) - (t->uv[2][0] - t->uv[0][0]) * (t->uv[1][1] - t->uv[0][1]));
    }

    for (int t = 0; t < cutouts->tile_count; t++)
    {
        ProxyTile* tile = &cutouts->tiles[t];

        for (int axis = 0; axis < 2; axis++)
        {
            int unused = tile->uv_min[axis] > tile->uv_max[axis]; // none of its triangles was kept

            // Rounded out : proxies that show about the same of a material have the same tile, and share it in a coarser one.
            tile->uv_min[axis] = unused ? 0.0f : SDL_floorf(tile->uv_min[axis] * TILE_STEPS + 1e-3f) / TILE_STEPS;
            tile->uv_max[axis] = unused ? 1.0f : SDL_max(tile->uv_min[axis] + 1.0f / TILE_STEPS, SDL_ceilf(tile->uv_max[axis] * TILE_STEPS - 1e-3f) / TILE_STEPS);
        }

        cutouts->tile_density[t] = areas[t * 2 + 1] > 0.0 ? (float)SDL_sqrt(areas[t * 2] / areas[t * 2 + 1]) : 0.0f;
    }

    SDL_free(areas);
}

// A cutout material at a point of its texture, and how much of the texel its holes leave.
static void bake_tile_texel(const ProxyMaterial* material, const float uv[2], const float footprint[2], uint32_t* random, ProxySurface* out, float* out_coverage)
{
    ProxyMaterial flat = *material;
    MeshVertex vertex;
    int covered = 0;
    float ignored;
    flat.uv_scale[0] = flat.uv_scale[1] = 1.0f;
    flat.uv_offset[0] = flat.uv_offset[1] = 0.0f;
    SDL_zero(vertex);
    vertex.r = vertex.g = vertex.b = vertex.a = 1.0f;
    vertex.nz = vertex.tx = vertex.tw = 1.0f;
    vertex.u = uv[0];
    vertex.v = uv[1];
    material_surface(&flat, &vertex, footprint, out, &ignored);

    // The holes are finer than it.
    const float fine[2] = { footprint[0] * 0.25f, footprint[1] * 0.25f };

    for (int s = 0; s < 16; s++)
    {
        float texel[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

        if (material->textures[PROXY_BASE_COLOR])
        {
            proxy_texture_sample(material->textures[PROXY_BASE_COLOR], uv[0] + (((float)(s & 3) + random_float(random)) * 0.25f - 0.5f) * footprint[0],
                uv[1] + (((float)(s >> 2) + random_float(random)) * 0.25f - 0.5f) * footprint[1], fine[0], fine[1], texel);
        }

        covered += texel[3] * material->base_color[3] >= material->alpha_cutoff;
    }

    *out_coverage = (float)covered / 16.0f;
}

// Triangles that show the same tile come one after the other.
static void sort_by_tile(Cutouts* cutouts)
{
    CutoutTriangle* sorted = SDL_malloc(sizeof(CutoutTriangle) * (size_t)SDL_max(1, cutouts->count));
    int first = 0;

    for (int i = 0; i < cutouts->count; i++)
    {
        cutouts->tiles[cutouts->triangles[i].tile].index_count += 3;
    }

    for (int t = 0; t < cutouts->tile_count; t++)
    {
        cutouts->tiles[t].first_index = first;
        first += cutouts->tiles[t].index_count;
        cutouts->tiles[t].index_count = 0;
    }

    for (int i = 0; i < cutouts->count; i++)
    {
        ProxyTile* tile = &cutouts->tiles[cutouts->triangles[i].tile];
        sorted[(tile->first_index + tile->index_count) / 3] = cutouts->triangles[i];
        tile->index_count += 3;
    }

    SDL_free(cutouts->triangles);
    cutouts->triangles = sorted;
}

// --- Layout -----------------------------------------------------------------------------------------------------

static void size_rect(const float texels[2], int max_padding, ProxyRect* out)
{
    int width = SDL_max(1, (int)SDL_ceilf(texels[0] - 1e-3f));
    int height = SDL_max(1, (int)SDL_ceilf(texels[1] - 1e-3f));
    out->padding = SDL_clamp(SDL_min(width, height) / 16, PADDING, max_padding) & ~1;
    out->width = (width + out->padding * 2 + 1) & ~1;
    out->height = (height + out->padding * 2 + 1) & ~1;
}

// The smallest texture that holds the charts and the tiles, with texels this wide. 0 : none does.
static int find_layout(const Baker* b, const ProxyCharts* charts, const Cutouts* cutouts, float texel_size, ProxyRect* rects, int out_size[2])
{
    int count = charts->chart_count + cutouts->tile_count;
    int max_size = SDL_max(64, b->settings->max_texture_size);
    double area = 0.0;

    for (int i = 0; i < count; i++)
    {
        float size[2];

        if (i < charts->chart_count)
        {
            size[0] = charts->charts[i].size[0] / texel_size;
            size[1] = charts->charts[i].size[1] / texel_size;
        }
        else
        {
            const ProxyTile* tile = &cutouts->tiles[i - charts->chart_count];
            float scale = cutouts->tile_density[i - charts->chart_count] / texel_size;
            size[0] = SDL_clamp((tile->uv_max[0] - tile->uv_min[0]) * scale, 4.0f, (float)max_size * 0.5f);
            size[1] = SDL_clamp((tile->uv_max[1] - tile->uv_min[1]) * scale, 4.0f, (float)max_size * 0.5f);
        }

        if (size[0] >= (float)max_size || size[1] >= (float)max_size)
        {
            return 0;
        }

        size_rect(size, i < charts->chart_count ? MAX_PADDING : PADDING, &rects[i]);
        area += (double)rects[i].width * rects[i].height;
    }

    // Widths, then twice as high : 64 x 64, 64 x 128, 128 x 128...
    for (int width = 64, height = 64; width <= max_size && height <= max_size; )
    {
        if ((double)width * height >= area && proxy_pack(rects, count, width, height))
        {
            out_size[0] = width;
            out_size[1] = height;
            return 1;
        }

        if (width == height)
        {
            height *= 2;
        }
        else
        {
            width *= 2;
        }
    }

    return 0;
}

// Wider texels if the largest texture isn't enough, or if a bit wider ones fit in a smaller one.
static ProxyRect* layout(Baker* b, const ProxyCharts* charts, const Cutouts* cutouts)
{
    int count = SDL_max(1, charts->chart_count + cutouts->tile_count);
    ProxyRect* rects = SDL_malloc(sizeof(ProxyRect) * (size_t)count);
    ProxyRect* tried = SDL_malloc(sizeof(ProxyRect) * (size_t)count);
    float texel_size = SDL_max(b->settings->texel_size, 1e-5f);
    int size[2];
    int found = 0;

    while (!found && !cancelled(b) && texel_size < 1e6f)
    {
        found = find_layout(b, charts, cutouts, texel_size, rects, size);
        texel_size *= found ? 1.0f : 1.06f;
    }

    b->texel_size = texel_size;

    for (float wider = texel_size * 1.06f; found && wider <= b->settings->texel_size * TEXEL_SLACK; wider *= 1.06f)
    {
        int smaller[2];

        if (find_layout(b, charts, cutouts, wider, tried, smaller) && smaller[0] * smaller[1] < size[0] * size[1])
        {
            SDL_memcpy(rects, tried, sizeof(ProxyRect) * (size_t)count);
            SDL_memcpy(size, smaller, sizeof(size));
            b->texel_size = wider;
        }
    }

    SDL_free(tried);

    if (!found)
    {
        SDL_free(rects);
        return NULL;
    }

    b->out->width = size[0];
    b->out->height = size[1];
    return rects;
}

// --- The mesh ---------------------------------------------------------------------------------------------------

// Vertices of the charts' triangles : smooth inside of a chart, a hard edge between two. The tangents follow the
// texture, whose v goes down.
static void build_opaque(Baker* b, const ProxyGeometry* geometry, const ProxyCharts* charts, const ProxyRect* rects)
{
    ProxyMesh* out = b->out;
    int triangle_count = geometry->index_count / 3;
    int* first_copy = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, geometry->vertex_count));
    int* next_copy = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, geometry->index_count));
    int* copy_chart = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, geometry->index_count));
    SDL_memset(first_copy, 0xFF, sizeof(int) * (size_t)SDL_max(1, geometry->vertex_count));
    out->vertices = SDL_calloc((size_t)SDL_max(1, geometry->index_count), sizeof(MeshVertex));
    out->light_rects = SDL_malloc(sizeof(uint16_t) * 4 * (size_t)SDL_max(1, geometry->index_count));

    for (int t = 0; t < triangle_count; t++)
    {
        int chart_index = charts->triangle_charts[t];
        const ProxyChart* chart = &charts->charts[chart_index];
        const ProxyRect* rect = &rects[chart_index];
        int corners[3];

        for (int k = 0; k < 3; k++)
        {
            int source = (int)geometry->indices[t * 3 + k];
            int v = first_copy[source];

            while (v >= 0 && copy_chart[v] != chart_index)
            {
                v = next_copy[v];
            }

            if (v < 0)
            {
                const float* p = &geometry->positions[(size_t)source * 3];
                v = out->vertex_count++;
                next_copy[v] = first_copy[source];
                first_copy[source] = v;
                copy_chart[v] = chart_index;

                MeshVertex* vertex = &out->vertices[v];
                vertex->x = p[0];
                vertex->y = p[1];
                vertex->z = p[2];
                vertex->r = vertex->g = vertex->b = vertex->a = 1.0f;
                vertex->u = ((float)(rect->x + rect->padding) + (dot(p, chart->axis_u) - chart->min[0]) / b->texel_size) / (float)out->width;
                vertex->v = ((float)(rect->y + rect->padding) + (dot(p, chart->axis_v) - chart->min[1]) / b->texel_size) / (float)out->height;
                SDL_memcpy(&vertex->tx, chart->axis_u, sizeof(float) * 3);
                vertex->tw = -1.0f;

                // Its padding included, which repeats its border.
                uint16_t* light_rect = &out->light_rects[v * 4];
                light_rect[0] = (uint16_t)(rect->x / LIGHTMAP_SCALE);
                light_rect[1] = (uint16_t)(rect->y / LIGHTMAP_SCALE);
                light_rect[2] = (uint16_t)((rect->x + rect->width) / LIGHTMAP_SCALE - 1);
                light_rect[3] = (uint16_t)((rect->y + rect->height) / LIGHTMAP_SCALE - 1);
            }

            corners[k] = v;
            out->indices[out->index_count++] = (uint32_t)v;
        }

        const MeshVertex* a = &out->vertices[corners[0]];
        const MeshVertex* c1 = &out->vertices[corners[1]];
        const MeshVertex* c2 = &out->vertices[corners[2]];
        float e1[3] = { c1->x - a->x, c1->y - a->y, c1->z - a->z };
        float e2[3] = { c2->x - a->x, c2->y - a->y, c2->z - a->z };
        float n[3];
        cross(e1, e2, n);

        for (int k = 0; k < 3; k++)
        {
            out->vertices[corners[k]].nx += n[0];
            out->vertices[corners[k]].ny += n[1];
            out->vertices[corners[k]].nz += n[2];
        }
    }

    for (int v = 0; v < out->vertex_count; v++)
    {
        MeshVertex* vertex = &out->vertices[v];

        if (normalize(&vertex->nx) <= 0.0f)
        {
            SDL_memcpy(&vertex->nx, charts->charts[copy_chart[v]].normal, sizeof(float) * 3);
        }

        float along = dot(&vertex->tx, &vertex->nx);
        vertex->tx -= vertex->nx * along;
        vertex->ty -= vertex->ny * along;
        vertex->tz -= vertex->nz * along;
        normalize(&vertex->tx);
    }

    out->opaque_index_count = out->index_count;
    b->opaque_vertex_count = out->vertex_count;
    SDL_free(first_copy);
    SDL_free(next_copy);
    SDL_free(copy_chart);
}

static void build_cutouts(Baker* b, const Cutouts* cutouts, const ProxyRect* rects)
{
    ProxyMesh* out = b->out;
    int base = out->vertex_count;

    for (int t = 0; t < cutouts->tile_count; t++)
    {
        out->tiles[t].first_index += out->index_count;
    }

    MeshVertex* corners = SDL_malloc(sizeof(MeshVertex) * (size_t)cutouts->count * 3);

    for (int i = 0; i < cutouts->count; i++)
    {
        const CutoutTriangle* triangle = &cutouts->triangles[i];
        const ProxySource* source = &b->sources[triangle->source];
        const ProxyTile* tile = &cutouts->tiles[triangle->tile];
        const ProxyRect* rect = &rects[triangle->tile];
        float scale[2] = { (float)(rect->width - PADDING * 2) / SDL_max(1e-6f, tile->uv_max[0] - tile->uv_min[0]),
            (float)(rect->height - PADDING * 2) / SDL_max(1e-6f, tile->uv_max[1] - tile->uv_min[1]) };

        for (int k = 0; k < 3; k++)
        {
            MeshVertex* vertex = &corners[i * 3 + k];
            const MeshVertex* from = &source->vertices[source->indices[triangle->first + k]];
            *vertex = *from;
            SDL_memcpy(&vertex->x, triangle->position[k], sizeof(float) * 3);
            vertex->u = ((float)(rect->x + PADDING) + (triangle->uv[k][0] - tile->uv_min[0]) * scale[0]) / (float)out->width;
            vertex->v = ((float)(rect->y + PADDING) + (triangle->uv[k][1] - tile->uv_min[1]) * scale[1]) / (float)out->height;
            rotate(b->normal_matrices[triangle->source], &from->nx, &vertex->nx);
            normalize(&vertex->nx);

            // Directions along the surface go through the matrix itself.
            const float* m = source->transform;
            vertex->tx = m[0] * from->tx + m[1] * from->ty + m[2] * from->tz;
            vertex->ty = m[4] * from->tx + m[5] * from->ty + m[6] * from->tz;
            vertex->tz = m[8] * from->tx + m[9] * from->ty + m[10] * from->tz;
            normalize(&vertex->tx);

            if (source->material->ignore_vertex_color)
            {
                vertex->r = vertex->g = vertex->b = vertex->a = 1.0f;
            }
        }
    }

    // The same vertices as the sources had, rather than three per triangle.
    int count = cutouts->count * 3;
    int table_size = 16;

    while (table_size < count * 2)
    {
        table_size *= 2;
    }

    int* table = SDL_malloc(sizeof(int) * (size_t)table_size);
    SDL_memset(table, 0xFF, sizeof(int) * (size_t)table_size);
    out->vertices = SDL_realloc(out->vertices, sizeof(MeshVertex) * (size_t)SDL_max(1, base + count));

    for (int i = 0; i < count; i++)
    {
        const uint32_t* bits = (const uint32_t*)&corners[i];
        uint32_t hash = 2166136261u;

        for (int k = 0; k < (int)(sizeof(MeshVertex) / sizeof(uint32_t)); k++)
        {
            hash = (hash ^ bits[k]) * 16777619u;
        }

        uint32_t slot = (hash ^ (hash >> 15)) & (uint32_t)(table_size - 1);

        while (table[slot] >= 0 && SDL_memcmp(&out->vertices[table[slot]], &corners[i], sizeof(MeshVertex)) != 0)
        {
            slot = (slot + 1) & (uint32_t)(table_size - 1);
        }

        if (table[slot] < 0)
        {
            table[slot] = out->vertex_count;
            out->vertices[out->vertex_count++] = corners[i];
        }

        out->indices[out->index_count++] = (uint32_t)table[slot];
    }

    SDL_free(table);
    SDL_free(corners);
}

// --- Texels -----------------------------------------------------------------------------------------------------

// Which triangle each texel belongs to : the one its center is in, or the closest of those that touch it.
static void rasterize(Baker* b)
{
    const ProxyMesh* out = b->out;
    size_t texel_count = (size_t)out->width * (size_t)out->height;
    float* distances = SDL_malloc(sizeof(float) * texel_count);

    for (size_t i = 0; i < texel_count; i++)
    {
        distances[i] = 1e30f;
        b->texel_triangles[i] = -1;
    }

    for (int t = 0; t < out->opaque_index_count / 3; t++)
    {
        float p[3][2];

        for (int k = 0; k < 3; k++)
        {
            const MeshVertex* vertex = &out->vertices[out->indices[t * 3 + k]];
            p[k][0] = vertex->u * (float)out->width;
            p[k][1] = vertex->v * (float)out->height;
        }

        float e1[2] = { p[1][0] - p[0][0], p[1][1] - p[0][1] };
        float e2[2] = { p[2][0] - p[0][0], p[2][1] - p[0][1] };
        float area = e1[0] * e2[1] - e1[1] * e2[0];
        int x0 = SDL_max(0, (int)SDL_floorf(SDL_min(SDL_min(p[0][0], p[1][0]), p[2][0]) - 0.5f));
        int x1 = SDL_min(out->width - 1, (int)SDL_floorf(SDL_max(SDL_max(p[0][0], p[1][0]), p[2][0]) + 0.5f));
        int y0 = SDL_max(0, (int)SDL_floorf(SDL_min(SDL_min(p[0][1], p[1][1]), p[2][1]) - 0.5f));
        int y1 = SDL_min(out->height - 1, (int)SDL_floorf(SDL_max(SDL_max(p[0][1], p[1][1]), p[2][1]) + 0.5f));

        for (int y = y0; y <= y1; y++)
        {
            for (int x = x0; x <= x1; x++)
            {
                float c[2] = { (float)x + 0.5f, (float)y + 0.5f };
                float d[2] = { c[0] - p[0][0], c[1] - p[0][1] };
                float u = -1.0f, v = -1.0f;
                float distance = 0.0f;

                if (SDL_fabsf(area) > 1e-12f)
                {
                    u = (d[0] * e2[1] - d[1] * e2[0]) / area;
                    v = (e1[0] * d[1] - e1[1] * d[0]) / area;
                }

                if (u < 0.0f || v < 0.0f || u + v > 1.0f)
                {
                    // The closest point of its three edges.
                    distance = 1e30f;

                    for (int k = 0; k < 3; k++)
                    {
                        const float* from = p[k];
                        const float* to = p[(k + 1) % 3];
                        float edge[2] = { to[0] - from[0], to[1] - from[1] };
                        float length = edge[0] * edge[0] + edge[1] * edge[1];
                        float along = length > 0.0f ? SDL_clamp(((c[0] - from[0]) * edge[0] + (c[1] - from[1]) * edge[1]) / length, 0.0f, 1.0f) : 0.0f;
                        float dx = from[0] + edge[0] * along - c[0];
                        float dy = from[1] + edge[1] * along - c[1];

                        if (dx * dx + dy * dy < distance)
                        {
                            distance = dx * dx + dy * dy;
                            u = k == 0 ? along : k == 1 ? 1.0f - along : 0.0f;
                            v = k == 1 ? along : k == 2 ? 1.0f - along : 0.0f;
                        }
                    }
                }

                size_t texel = (size_t)y * (size_t)out->width + (size_t)x;

                if (distance < distances[texel] && distance < 0.6f)
                {
                    distances[texel] = distance;
                    b->texel_triangles[texel] = t;
                    b->texel_points[texel][0] = u;
                    b->texel_points[texel][1] = v;
                }
            }
        }
    }

    SDL_free(distances);
}

typedef struct
{
    float base_color[3];
    float normal[3];
    float emissive[3];
    float metallic, roughness, occlusion;
    float light[4];
    float light_weight;
} Gathered;

// The source a point of the proxy stands for : the first one met coming from outside, or the closest. Thin things that
// the proxy went without, a window's bars, are still seen on what's behind them.
static void gather_sample(const Baker* b, const float position[3], const float normal[3], Gathered* sum)
{
    float front = b->reach * 2.0f;
    float origin[3], direction[3];
    ProxyHit hit;

    for (int axis = 0; axis < 3; axis++)
    {
        origin[axis] = position[axis] + normal[axis] * b->reach * 1e-2f;
    }

    // Half of the way to what the proxy has in front of it, which has its own texels.
    if (proxy_bvh_raycast(b->proxy_bvh, origin, normal, front, &hit))
    {
        front = hit.distance * 0.5f;
    }

    for (int axis = 0; axis < 3; axis++)
    {
        origin[axis] = position[axis] + normal[axis] * front;
        direction[axis] = -normal[axis];
    }

    if (!proxy_bvh_raycast(b->bvh, origin, direction, front + b->reach, &hit) && !proxy_bvh_closest(b->bvh, position, normal, 1e6f, &hit))
    {
        return;
    }

    const SourceTriangle* triangle = &b->triangles[hit.triangle];
    ProxySurface surface;
    source_surface(b, triangle->source, triangle->first, hit.barycentric, b->texel_size, &surface);

    // Both sides of a surface are drawn : the normal is the one on the proxy's.
    float side = dot(surface.normal, normal) < 0.0f ? -1.0f : 1.0f;

    for (int c = 0; c < 3; c++)
    {
        sum->base_color[c] += surface.base_color[c];
        sum->emissive[c] += surface.emissive[c];
        sum->normal[c] += surface.normal[c] * side;
    }

    sum->metallic += surface.metallic;
    sum->roughness += surface.roughness;
    sum->occlusion += surface.occlusion;

    float light[4];

    if (b->light && source_light(&b->sources[triangle->source], triangle->first, hit.barycentric, light))
    {
        for (int c = 0; c < 4; c++)
        {
            sum->light[c] += light[c];
        }

        sum->light_weight += 1.0f;
    }
}

static uint8_t to_byte(float value)
{
    return (uint8_t)(SDL_clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
}

static void write_texel(Baker* b, size_t texel, const Gathered* sum, float alpha, const float tangent_normal[3])
{
    const ProxyMesh* out = b->out;

    for (int c = 0; c < 3; c++)
    {
        out->base_color[texel * 4 + (size_t)c] = to_byte(proxy_linear_to_srgb(sum->base_color[c]));
        out->normal[texel * 4 + (size_t)c] = to_byte(tangent_normal[c] * 0.5f + 0.5f);
        b->emissive[texel][c] = sum->emissive[c];
    }

    out->base_color[texel * 4 + 3] = to_byte(alpha);
    out->normal[texel * 4 + 3] = 255;
    out->surface[texel * 4] = to_byte(sum->occlusion);
    out->surface[texel * 4 + 1] = to_byte(sum->roughness);
    out->surface[texel * 4 + 2] = to_byte(sum->metallic);
    out->surface[texel * 4 + 3] = 255;
}

static void bake_opaque_texel(Baker* b, int x, int y, size_t texel)
{
    const ProxyMesh* out = b->out;
    const uint32_t* indices = &out->indices[b->texel_triangles[texel] * 3];
    const MeshVertex* corners[3] = { &out->vertices[indices[0]], &out->vertices[indices[1]], &out->vertices[indices[2]] };
    float e1[2] = { (corners[1]->u - corners[0]->u) * (float)out->width, (corners[1]->v - corners[0]->v) * (float)out->height };
    float e2[2] = { (corners[2]->u - corners[0]->u) * (float)out->width, (corners[2]->v - corners[0]->v) * (float)out->height };
    float area = e1[0] * e2[1] - e1[1] * e2[0];
    int sample_count = SDL_clamp(b->settings->samples, 1, 16);
    uint32_t random = (uint32_t)x * 1973u + (uint32_t)y * 9277u + 26699u;
    float normal[3] = { 0.0f, 0.0f, 0.0f };
    float tangent[3] = { 0.0f, 0.0f, 0.0f };
    float face[3];
    float edge1[3] = { corners[1]->x - corners[0]->x, corners[1]->y - corners[0]->y, corners[1]->z - corners[0]->z };
    float edge2[3] = { corners[2]->x - corners[0]->x, corners[2]->y - corners[0]->y, corners[2]->z - corners[0]->z };
    Gathered sum;
    SDL_zero(sum);
    cross(edge1, edge2, face);

    for (int s = 0; s < sample_count; s++)
    {
        float u = b->texel_points[texel][0];
        float v = b->texel_points[texel][1];

        // Spread over the texel (R2 sequence), kept inside of the triangle.
        if (sample_count > 1 && SDL_fabsf(area) > 1e-9f)
        {
            float jx = 0.7548777f * (float)s + random_float(&random) * 0.25f;
            float jy = 0.5698403f * (float)s + random_float(&random) * 0.25f;
            jx = jx - SDL_floorf(jx) - 0.5f;
            jy = jy - SDL_floorf(jy) - 0.5f;
            u = SDL_clamp(u + (jx * e2[1] - jy * e2[0]) / area, 0.0f, 1.0f);
            v = SDL_clamp(v + (e1[0] * jy - e1[1] * jx) / area, 0.0f, 1.0f);

            if (u + v > 1.0f)
            {
                float over = u + v;
                u /= over;
                v /= over;
            }
        }

        float weights[3] = { 1.0f - u - v, u, v };
        float position[3] = { 0.0f, 0.0f, 0.0f };
        float smooth[3] = { 0.0f, 0.0f, 0.0f };

        for (int k = 0; k < 3; k++)
        {
            for (int axis = 0; axis < 3; axis++)
            {
                position[axis] += (&corners[k]->x)[axis] * weights[k];
                smooth[axis] += (&corners[k]->nx)[axis] * weights[k];
                tangent[axis] += (&corners[k]->tx)[axis] * weights[k];
            }
        }

        normalize(smooth);
        normal[0] += smooth[0];
        normal[1] += smooth[1];
        normal[2] += smooth[2];

        float flat[3] = { face[0], face[1], face[2] };
        gather_sample(b, position, normalize(flat) > 0.0f ? flat : smooth, &sum);
    }

    float scale = 1.0f / (float)sample_count;

    for (int c = 0; c < 3; c++)
    {
        sum.base_color[c] *= scale;
        sum.emissive[c] *= scale;
    }

    sum.metallic *= scale;
    sum.roughness *= scale;
    sum.occlusion *= scale;

    // In the space the shaders rebuild from the vertices' normals and tangents.
    float n[3] = { normal[0], normal[1], normal[2] };
    float t[3] = { tangent[0], tangent[1], tangent[2] };
    float binormal[3];
    normalize(n);
    float along = dot(t, n);
    t[0] -= n[0] * along;
    t[1] -= n[1] * along;
    t[2] -= n[2] * along;
    normalize(t);
    cross(n, t, binormal);

    // Normals that disagree (a rough surface, smaller than the texel) : as rough as they are spread.
    float length = normalize(sum.normal) * scale;
    float spread = SDL_clamp((1.0f - length) * 0.5f, 0.0f, 0.25f);
    sum.roughness = SDL_sqrtf(SDL_sqrtf(SDL_min(1.0f, sum.roughness * sum.roughness * sum.roughness * sum.roughness + spread)));

    float local[3] = { dot(sum.normal, t), -dot(sum.normal, binormal), dot(sum.normal, n) };

    if (local[2] < 0.1f || length <= 0.0f)
    {
        local[2] = 0.1f;
        local[0] = length > 0.0f ? local[0] : 0.0f;
        local[1] = length > 0.0f ? local[1] : 0.0f;
    }

    normalize(local);
    write_texel(b, texel, &sum, 1.0f, local);

    if (b->light)
    {
        for (int c = 0; c < 4; c++)
        {
            b->light[texel][c] = sum.light_weight > 0.0f ? sum.light[c] / sum.light_weight : -1.0f;
        }

        SDL_AddAtomicInt(sum.light_weight > 0.0f ? &b->lit_texels : &b->unlit_texels, 1);
    }
}

static void bake_cutout_texel(Baker* b, int x, int y, size_t texel)
{
    const ProxyMesh* out = b->out;
    const ProxyTile* tile = &out->tiles[-2 - b->texel_triangles[texel]];
    const ProxyMaterial* material = (const ProxyMaterial*)b->sources[(int)b->texel_points[texel][0]].material;
    float footprint[2] = { (tile->uv_max[0] - tile->uv_min[0]) / (float)tile->width, (tile->uv_max[1] - tile->uv_min[1]) / (float)tile->height };
    float uv[2] = { tile->uv_min[0] + ((float)(x - tile->x) + 0.5f) * footprint[0], tile->uv_min[1] + ((float)(y - tile->y) + 0.5f) * footprint[1] };
    uint32_t random = (uint32_t)x * 1973u + (uint32_t)y * 9277u + 26699u;
    ProxySurface surface;
    Gathered sum;
    float coverage;
    SDL_zero(sum);
    bake_tile_texel(material, uv, footprint, &random, &surface, &coverage);
    SDL_memcpy(sum.base_color, surface.base_color, sizeof(sum.base_color));
    SDL_memcpy(sum.emissive, surface.emissive, sizeof(sum.emissive));
    sum.metallic = surface.metallic;
    sum.roughness = surface.roughness;
    sum.occlusion = surface.occlusion;
    normalize(surface.normal);
    write_texel(b, texel, &sum, coverage, surface.normal);

    for (int c = 0; b->light && c < 4; c++)
    {
        b->light[texel][c] = -1.0f;
    }
}

static int SDLCALL bake_rows(void* context)
{
    Baker* b = context;

    for (int y; !cancelled(b) && (y = SDL_AddAtomicInt(&b->next_row, 1)) < b->out->height;)
    {
        for (int x = 0; x < b->out->width; x++)
        {
            size_t texel = (size_t)y * (size_t)b->out->width + (size_t)x;

            if (b->texel_triangles[texel] >= 0)
            {
                bake_opaque_texel(b, x, y, texel);
            }
            else if (b->texel_triangles[texel] < -1)
            {
                bake_cutout_texel(b, x, y, texel);
            }
        }
    }

    return 0;
}

// Every texel nothing was baked in takes the closest one that was : filtering and smaller levels read past the charts.
static void fill_gaps(Baker* b)
{
    const ProxyMesh* out = b->out;
    int width = out->width;
    int height = out->height;
    int count = width * height;
    int* queue = SDL_malloc(sizeof(int) * (size_t)count);
    int* from = SDL_malloc(sizeof(int) * (size_t)count);
    int head = 0;
    int tail = 0;

    for (int i = 0; i < count; i++)
    {
        from[i] = b->texel_triangles[i] != -1 ? i : -1;

        if (from[i] >= 0)
        {
            queue[tail++] = i;
        }
    }

    while (head < tail)
    {
        int i = queue[head++];
        int x = i % width;
        int y = i / width;
        const int neighbors[4] = { x > 0 ? i - 1 : -1, x + 1 < width ? i + 1 : -1, y > 0 ? i - width : -1, y + 1 < height ? i + width : -1 };

        for (int k = 0; k < 4; k++)
        {
            int n = neighbors[k];

            if (n >= 0 && from[n] < 0)
            {
                from[n] = from[i];
                queue[tail++] = n;
                SDL_memcpy(&out->base_color[(size_t)n * 4], &out->base_color[(size_t)from[i] * 4], 4);
                SDL_memcpy(&out->normal[(size_t)n * 4], &out->normal[(size_t)from[i] * 4], 4);
                SDL_memcpy(&out->surface[(size_t)n * 4], &out->surface[(size_t)from[i] * 4], 4);
                SDL_memcpy(b->emissive[n], b->emissive[from[i]], sizeof(b->emissive[n]));
            }
        }
    }

    // The light has gaps of its own : sources without a lightmap. They take their neighbors'.
    if (b->light)
    {
        head = tail = 0;

        for (int i = 0; i < count; i++)
        {
            from[i] = b->texel_triangles[i] >= 0 && b->light[i][0] >= 0.0f ? i : -1;

            if (from[i] >= 0)
            {
                queue[tail++] = i;
            }
        }

        while (head < tail)
        {
            int i = queue[head++];
            int x = i % width;
            int y = i / width;
            const int neighbors[4] = { x > 0 ? i - 1 : -1, x + 1 < width ? i + 1 : -1, y > 0 ? i - width : -1, y + 1 < height ? i + width : -1 };

            for (int k = 0; k < 4; k++)
            {
                int n = neighbors[k];

                if (n >= 0 && from[n] < 0)
                {
                    from[n] = from[i];
                    queue[tail++] = n;
                    SDL_memcpy(b->light[n], b->light[from[i]], sizeof(b->light[n]));
                }
            }
        }
    }

    SDL_free(queue);
    SDL_free(from);
}

static void finish_emissive(Baker* b)
{
    ProxyMesh* out = b->out;
    size_t texel_count = (size_t)out->width * (size_t)out->height;
    float largest = 0.0f;

    for (size_t i = 0; i < texel_count; i++)
    {
        for (int c = 0; c < 3; c++)
        {
            largest = SDL_max(largest, b->emissive[i][c]);
        }
    }

    out->emissive_scale = largest;

    if (largest <= 1e-3f)
    {
        out->emissive_scale = 0.0f;
        return;
    }

    out->emissive = SDL_malloc(texel_count * 4);

    for (size_t i = 0; i < texel_count; i++)
    {
        for (int c = 0; c < 3; c++)
        {
            out->emissive[i * 4 + (size_t)c] = to_byte(proxy_linear_to_srgb(b->emissive[i][c] / largest));
        }

        out->emissive[i * 4 + 3] = 255;
    }
}

static void finish_light(Baker* b)
{
    ProxyMesh* out = b->out;

    // Mostly without a lightmap : the probes light it, as they do its sources.
    if (SDL_GetAtomicInt(&b->lit_texels) <= SDL_GetAtomicInt(&b->unlit_texels))
    {
        return;
    }

    // What's cut out isn't drawn with it, but shares the vertices.
    out->light_rects = SDL_realloc(out->light_rects, sizeof(uint16_t) * 4 * (size_t)out->vertex_count);
    SDL_memset(&out->light_rects[b->opaque_vertex_count * 4], 0, sizeof(uint16_t) * 4 * (size_t)(out->vertex_count - b->opaque_vertex_count));

    out->light_width = out->width / LIGHTMAP_SCALE;
    out->light_height = out->height / LIGHTMAP_SCALE;
    out->light = SDL_malloc(sizeof(uint16_t) * 4 * (size_t)out->light_width * (size_t)out->light_height);

    for (int y = 0; y < out->light_height; y++)
    {
        for (int x = 0; x < out->light_width; x++)
        {
            float sum[4] = { 0.0f };
            float weight = 0.0f;

            // The baked texels first : the gaps' only where there's nothing else.
            for (int pass = 0; pass < 2 && weight == 0.0f; pass++)
            {
                for (int j = 0; j < LIGHTMAP_SCALE; j++)
                {
                    for (int i = 0; i < LIGHTMAP_SCALE; i++)
                    {
                        size_t texel = (size_t)(y * LIGHTMAP_SCALE + j) * (size_t)out->width + (size_t)(x * LIGHTMAP_SCALE + i);

                        if (pass == 1 || b->texel_triangles[texel] >= 0)
                        {
                            for (int c = 0; c < 4; c++)
                            {
                                sum[c] += SDL_max(0.0f, b->light[texel][c]);
                            }

                            weight += 1.0f;
                        }
                    }
                }
            }

            for (int c = 0; c < 4; c++)
            {
                out->light[((size_t)y * (size_t)out->light_width + (size_t)x) * 4 + (size_t)c] = float_to_half(SDL_min(sum[c] / weight, c == 3 ? 1.0f : 65000.0f));
            }
        }
    }
}

// --- Baking -----------------------------------------------------------------------------------------------------

static void prepare_sources(Baker* b)
{
    b->normal_matrices = SDL_malloc(sizeof(float) * 9 * (size_t)b->source_count);
    b->source_scales = SDL_malloc(sizeof(float) * (size_t)b->source_count);

    for (int s = 0; s < b->source_count; s++)
    {
        normal_matrix(b->sources[s].transform, b->normal_matrices[s]);
        b->source_scales[s] = SDL_max(1e-6f, uniform_scale(b->sources[s].transform));
    }
}

static void merge_opaque(Baker* b, ProxyGeometry* geometry)
{
    int index_count = 0;
    int capacity = 0;

    for (int s = 0; s < b->source_count; s++)
    {
        index_count += is_cutout(&b->sources[s]) ? 0 : b->sources[s].index_count;
    }

    b->triangle_count = index_count / 3;
    b->triangles = SDL_malloc(sizeof(SourceTriangle) * (size_t)SDL_max(1, b->triangle_count));
    geometry->indices = SDL_malloc(sizeof(uint32_t) * (size_t)SDL_max(1, index_count));

    for (int s = 0; s < b->source_count; s++)
    {
        const ProxySource* source = &b->sources[s];

        if (is_cutout(source))
        {
            continue;
        }

        for (int i = 0; i + 2 < source->index_count; i += 3)
        {
            SourceTriangle* triangle = &b->triangles[(geometry->index_count + i) / 3];
            triangle->source = s;
            triangle->first = i;
        }

        append_source(source, geometry, &capacity);
    }

    b->bvh = proxy_bvh_create(geometry->positions, geometry->indices, geometry->index_count / 3);
}

static void simplify_opaque(Baker* b, ProxyGeometry* geometry, float* out_error)
{
    ProxySimplifySettings simplify;
    SDL_zero(simplify);
    simplify.max_error = b->settings->max_error;
    simplify.weld_distance = b->settings->max_error * 0.25f;
    simplify.drop_size = b->settings->drop_size;
    simplify.max_triangles = b->settings->max_triangles;
    simplify.source = b->bvh;
    *out_error = proxy_simplify(geometry, &simplify);

    // What's hidden is easier to tell, and quicker, once simplified ; what's left without it may simplify further.
    if (b->settings->max_error > 0.0f && !cancelled(b))
    {
        int before = geometry->index_count;
        keep_visible(b, geometry);

        if (geometry->index_count < before * 9 / 10)
        {
            simplify.weld_distance = 0.0f;
            simplify.max_error = SDL_max(simplify.max_error, *out_error);
            *out_error = SDL_max(*out_error, proxy_simplify(geometry, &simplify));
        }
    }
}

static void bake_texels(Baker* b, const ProxyRect* tile_rects, const Cutouts* cutouts)
{
    ProxyMesh* out = b->out;
    size_t texel_count = (size_t)out->width * (size_t)out->height;
    out->base_color = SDL_calloc(texel_count, 4);
    out->normal = SDL_calloc(texel_count, 4);
    out->surface = SDL_calloc(texel_count, 4);
    b->texel_triangles = SDL_malloc(sizeof(int) * texel_count);
    b->texel_points = SDL_malloc(sizeof(float) * 2 * texel_count);
    b->emissive = SDL_calloc(texel_count, sizeof(float) * 3);

    int has_light = 0;

    for (int s = 0; s < b->source_count; s++)
    {
        has_light = has_light || (b->sources[s].lightmap && !is_cutout(&b->sources[s]));
    }

    if (has_light && b->settings->lightmap && out->opaque_index_count > 0)
    {
        b->light = SDL_calloc(texel_count, sizeof(float) * 4);
    }

    rasterize(b);

    for (int t = 0; t < out->tile_count; t++)
    {
        ProxyTile* tile = &out->tiles[t];
        tile->x = tile_rects[t].x + PADDING;
        tile->y = tile_rects[t].y + PADDING;
        tile->width = tile_rects[t].width - PADDING * 2;
        tile->height = tile_rects[t].height - PADDING * 2;

        for (int y = tile->y; y < tile->y + tile->height; y++)
        {
            for (int x = tile->x; x < tile->x + tile->width; x++)
            {
                size_t texel = (size_t)y * (size_t)out->width + (size_t)x;
                b->texel_triangles[texel] = -2 - t;
                b->texel_points[texel][0] = (float)cutouts->tile_sources[t];
            }
        }
    }

    int thread_count = b->settings->thread_count > 0 ? b->settings->thread_count : SDL_GetNumLogicalCPUCores();
    SDL_Thread* threads[MAX_THREADS];
    thread_count = SDL_clamp(thread_count, 1, MAX_THREADS);

    for (int t = 1; t < thread_count; t++)
    {
        threads[t] = SDL_CreateThread(bake_rows, "proxy bake", b);
    }

    bake_rows(b);

    for (int t = 1; t < thread_count; t++)
    {
        SDL_WaitThread(threads[t], NULL);
    }

    if (!cancelled(b))
    {
        fill_gaps(b);
        finish_emissive(b);

        if (b->light)
        {
            finish_light(b);
        }
    }

    SDL_free(b->texel_triangles);
    SDL_free(b->texel_points);
    SDL_free(b->emissive);
    SDL_free(b->light);
}

// What the alphas are multiplied by so that as many of them pass the test as the material covers, for a level of the
// base color (Castano, Computing Alpha Mipmaps).
static float coverage_scale(const uint8_t* rgba, int width, int x0, int y0, int w, int h, float coverage)
{
    int histogram[256] = { 0 };

    for (int y = y0; y < y0 + h; y++)
    {
        for (int x = x0; x < x0 + w; x++)
        {
            histogram[rgba[((size_t)y * (size_t)width + (size_t)x) * 4 + 3]]++;
        }
    }

    int wanted = (int)(coverage * (float)(w * h) + 0.5f);
    int passing = 0;
    int threshold = 255;

    for (; threshold > 1 && passing + histogram[threshold] <= wanted; threshold--)
    {
        passing += histogram[threshold];
    }

    return CUTOUT_ALPHA * 255.0f / SDL_max(1.0f, (float)threshold);
}

static float tile_coverage(const ProxyMesh* mesh, const ProxyTile* tile)
{
    double sum = 0.0;

    for (int y = tile->y; y < tile->y + tile->height; y++)
    {
        for (int x = tile->x; x < tile->x + tile->width; x++)
        {
            sum += mesh->base_color[((size_t)y * (size_t)mesh->width + (size_t)x) * 4 + 3];
        }
    }

    return (float)(sum / 255.0 / ((double)tile->width * tile->height));
}

int proxy_bake(const ProxySource* sources, int source_count, const ProxySettings* settings, ProxyMesh* out)
{
    SDL_zerop(out);

    if (source_count <= 0)
    {
        return 0;
    }

    Baker b;
    SDL_zero(b);
    b.sources = sources;
    b.source_count = source_count;
    b.settings = settings;
    b.out = out;
    prepare_sources(&b);

    ProxyGeometry geometry;
    ProxyCharts charts;
    Cutouts cutouts;
    ProxyRect* rects = NULL;
    float error = 0.0f;
    SDL_zero(geometry);
    SDL_zero(charts);
    SDL_zero(cutouts);

    merge_opaque(&b, &geometry);

    for (int s = 0; s < source_count && !cancelled(&b); s++)
    {
        if (is_cutout(&sources[s]))
        {
            append_cutout(&b, s, &cutouts);
        }
    }

    prune_cutouts(&b, &cutouts);
    measure_tiles(&cutouts);
    sort_by_tile(&cutouts);

    if (!cancelled(&b) && geometry.index_count > 0)
    {
        simplify_opaque(&b, &geometry, &error);
    }

    // Far enough for what the surface moved by, not for what's merely near it.
    b.reach = SDL_max(error * 2.0f, settings->max_error * 0.5f) + 1e-3f;
    int index_count = geometry.index_count + cutouts.count * 3;

    if (!cancelled(&b) && index_count > 0)
    {
        proxy_charts_create(&geometry, SDL_max(settings->texel_size, 1e-5f), &charts);
        rects = layout(&b, &charts, &cutouts);
    }

    if (rects)
    {
        out->indices = SDL_malloc(sizeof(uint32_t) * (size_t)index_count);
        out->tiles = cutouts.tiles;
        out->tile_count = cutouts.tile_count;
        b.proxy_bvh = proxy_bvh_create(geometry.positions, geometry.indices, geometry.index_count / 3);
        build_opaque(&b, &geometry, &charts, rects);

        if (cutouts.count > 0)
        {
            build_cutouts(&b, &cutouts, rects + charts.chart_count);
        }

        bake_texels(&b, rects + charts.chart_count, &cutouts);

        if (!out->light)
        {
            SDL_free(out->light_rects);
            out->light_rects = NULL;
        }

        cutouts.tiles = NULL;
        out->error = error;
        out->texel_size = b.texel_size;

        for (int axis = 0; axis < 3; axis++)
        {
            out->bounds[axis] = 1e30f;
            out->bounds[axis + 3] = -1e30f;
        }

        for (int v = 0; v < out->vertex_count; v++)
        {
            for (int axis = 0; axis < 3; axis++)
            {
                float p = (&out->vertices[v].x)[axis];
                out->bounds[axis] = SDL_min(out->bounds[axis], p);
                out->bounds[axis + 3] = SDL_max(out->bounds[axis + 3], p);
            }
        }
    }

    proxy_geometry_free(&geometry);
    proxy_charts_free(&charts);
    proxy_bvh_free(b.bvh);
    proxy_bvh_free(b.proxy_bvh);
    SDL_free(rects);
    SDL_free(cutouts.triangles);
    SDL_free(cutouts.pieces);
    SDL_free(cutouts.tiles);
    SDL_free(cutouts.tile_sources);
    SDL_free(cutouts.tile_density);
    SDL_free(b.triangles);
    SDL_free(b.normal_matrices);
    SDL_free(b.source_scales);

    if (!rects || cancelled(&b))
    {
        proxy_mesh_free(out);
        return 0;
    }

    return 1;
}

void proxy_mesh_free(ProxyMesh* mesh)
{
    SDL_free(mesh->vertices);
    SDL_free(mesh->indices);
    SDL_free(mesh->base_color);
    SDL_free(mesh->normal);
    SDL_free(mesh->surface);
    SDL_free(mesh->emissive);
    SDL_free(mesh->tiles);
    SDL_free(mesh->light);
    SDL_free(mesh->light_rects);
    SDL_zerop(mesh);
}

void proxy_mesh_image(const ProxyMesh* mesh, ProxyTextureSlot slot, PbrImage* out)
{
    const uint8_t* pixels = slot == PROXY_BASE_COLOR ? mesh->base_color : slot == PROXY_NORMAL ? mesh->normal : slot == PROXY_EMISSIVE ? mesh->emissive : mesh->surface;
    pbr_image_from_pixels(pixels, mesh->width, mesh->height, slot == PROXY_BASE_COLOR || slot == PROXY_EMISSIVE, out);

    // Averaged alphas get closer to one another from level to level, until whole tiles are on one side of the test.
    for (int t = 0; slot == PROXY_BASE_COLOR && t < mesh->tile_count; t++)
    {
        const ProxyTile* tile = &mesh->tiles[t];
        float coverage = tile_coverage(mesh, tile);

        for (int level = 0; level < out->mip_count; level++)
        {
            int width = SDL_max(1, mesh->width >> level);
            int height = SDL_max(1, mesh->height >> level);
            int x0 = SDL_min(tile->x >> level, width - 1);
            int y0 = SDL_min(tile->y >> level, height - 1);
            int w = SDL_clamp(tile->width >> level, 1, width - x0);
            int h = SDL_clamp(tile->height >> level, 1, height - y0);
            float scale = coverage_scale(out->mips[level], width, x0, y0, w, h, coverage);

            // Its padding too, which the filtering reads.
            int padding = (PADDING + (1 << level) - 1) >> level;

            for (int y = SDL_max(0, y0 - padding); y < SDL_min(height, y0 + h + padding); y++)
            {
                for (int x = SDL_max(0, x0 - padding); x < SDL_min(width, x0 + w + padding); x++)
                {
                    uint8_t* alpha = &out->mips[level][((size_t)y * (size_t)width + (size_t)x) * 4 + 3];
                    *alpha = to_byte((float)*alpha / 255.0f * scale);
                }
            }
        }
    }
}

// A rectangle of a proxy's texture, as one of its own.
static ProxyTexture* crop(const ProxyMesh* mesh, const uint8_t* pixels, const ProxyTile* tile, int srgb)
{
    uint8_t* cropped = SDL_malloc((size_t)tile->width * (size_t)tile->height * 4);

    for (int y = 0; y < tile->height; y++)
    {
        SDL_memcpy(&cropped[(size_t)y * (size_t)tile->width * 4], &pixels[((size_t)(tile->y + y) * (size_t)mesh->width + (size_t)tile->x) * 4], (size_t)tile->width * 4);
    }

    ProxyTexture* texture = proxy_texture_from_pixels(cropped, tile->width, tile->height, srgb);
    SDL_free(cropped);
    return texture;
}

static uint64_t hash_bytes(uint64_t hash, const void* data, size_t size)
{
    for (size_t i = 0; i < size; i++)
    {
        hash = (hash ^ ((const uint8_t*)data)[i]) * 1099511628211ull;
    }

    return hash;
}

static void add_mesh_source(const ProxyMesh* mesh, ProxyMeshSources* out, const ProxyTile* tile, int first_index, int index_count)
{
    if (index_count == 0)
    {
        return;
    }

    const uint8_t* pixels[4] = { mesh->base_color, mesh->normal, mesh->surface, mesh->emissive };
    ProxyTile whole;
    SDL_zero(whole);
    whole.width = mesh->width;
    whole.height = mesh->height;

    ProxyMaterial* material = &out->materials[out->count];
    ProxyTexture* textures[4];
    proxy_default_material(material);
    material->roughness = material->metallic = 1.0f;

    for (int i = 0; i < 4; i++)
    {
        textures[i] = pixels[i] ? crop(mesh, pixels[i], tile ? tile : &whole, i == 0 || i == 3) : NULL;
        out->textures[out->texture_count++] = textures[i];
    }

    material->textures[PROXY_BASE_COLOR] = textures[0];
    material->textures[PROXY_NORMAL] = textures[1];
    material->textures[PROXY_METALLIC_ROUGHNESS] = textures[2];
    material->textures[PROXY_OCCLUSION] = textures[2];
    material->textures[PROXY_EMISSIVE] = textures[3];
    material->emissive[0] = material->emissive[1] = material->emissive[2] = mesh->emissive_scale;

    if (tile)
    {
        material->alpha_cutoff = CUTOUT_ALPHA;
        material->uv_scale[0] = (float)mesh->width / (float)tile->width;
        material->uv_scale[1] = (float)mesh->height / (float)tile->height;
        material->uv_offset[0] = -(float)tile->x / (float)tile->width;
        material->uv_offset[1] = -(float)tile->y / (float)tile->height;
        material->id = tile->id ? hash_bytes(hash_bytes(tile->id, tile->uv_min, sizeof(tile->uv_min)), tile->uv_max, sizeof(tile->uv_max)) : 0;
    }

    ProxySource* source = &out->sources[out->count++];
    source->vertices = mesh->vertices;
    source->indices = &mesh->indices[first_index];
    source->index_count = index_count;
    source->transform[0] = source->transform[5] = source->transform[10] = source->transform[15] = 1.0f;
    source->material = material;
    source->lightmap = !tile && mesh->light ? &out->lightmap : NULL;
}

void proxy_mesh_sources(const ProxyMesh* mesh, ProxyMeshSources* out)
{
    SDL_zerop(out);
    out->sources = SDL_calloc((size_t)mesh->tile_count + 1, sizeof(ProxySource));
    out->materials = SDL_calloc((size_t)mesh->tile_count + 1, sizeof(ProxyMaterial));
    out->textures = SDL_calloc(((size_t)mesh->tile_count + 1) * 4, sizeof(ProxyTexture*));

    if (mesh->light)
    {
        out->lightmap_uvs = SDL_malloc(sizeof(float) * 2 * (size_t)mesh->vertex_count);

        for (int v = 0; v < mesh->vertex_count; v++)
        {
            out->lightmap_uvs[v * 2] = mesh->vertices[v].u;
            out->lightmap_uvs[v * 2 + 1] = mesh->vertices[v].v;
        }

        out->lightmap.uvs = out->lightmap_uvs;
        out->lightmap.pixels = mesh->light;
        out->lightmap.width = mesh->light_width;
        out->lightmap.height = mesh->light_height;
    }

    add_mesh_source(mesh, out, NULL, 0, mesh->opaque_index_count);

    for (int t = 0; t < mesh->tile_count; t++)
    {
        add_mesh_source(mesh, out, &mesh->tiles[t], mesh->tiles[t].first_index, mesh->tiles[t].index_count);
    }
}

void proxy_mesh_sources_free(ProxyMeshSources* sources)
{
    for (int i = 0; i < sources->texture_count; i++)
    {
        proxy_texture_free(sources->textures[i]);
    }

    SDL_free(sources->sources);
    SDL_free(sources->materials);
    SDL_free(sources->textures);
    SDL_free(sources->lightmap_uvs);
    SDL_zerop(sources);
}
