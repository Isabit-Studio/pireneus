#include "terrain/terrain_bake.h"

#include <SDL3/SDL.h>

#include "bake/bake_data_internal.h"
#include "jobs/jobs.h"
#include "terrain/terrain_mesh.h"

#define REACH 0.75f // texels : how far from its triangles a chart's texels are taken as the baker left them

typedef struct
{
    uint32_t key;
    TerrainMesh mesh;
} BakedChunk;

struct TerrainBake
{
    BakedChunk* chunks;
    int count;
    int capacity;
    BakeResult* result; // terrain_bake_finish()'s
};

TerrainBake* terrain_bake_create(void)
{
    return SDL_calloc(1, sizeof(TerrainBake));
}

// --- Before the bake ------------------------------------------------------------------------------------

typedef struct
{
    const Terrain* terrain;
    const int* indices;
    BakedChunk* chunks;
    const float (*colors)[3];
} Build;

static void build_meshes(void* context, int begin, int end)
{
    const Build* build = context;

    for (int i = begin; i < end; i++)
    {
        TerrainMesh* mesh = &build->chunks[i].mesh;
        terrain_mesh_build(build->terrain, build->indices[i], TERRAIN_MESH_BAKE, mesh);

        // The baker takes vertex colors as an albedo ; the ground's say how much of each layer there is.
        for (int v = 0; v < mesh->vertex_count; v++)
        {
            MeshVertex* vertex = &mesh->vertices[v];
            float albedo[3];
            terrain_vertex_albedo(build->terrain, vertex, build->colors, albedo);
            vertex->r = albedo[0];
            vertex->g = albedo[1];
            vertex->b = albedo[2];
            vertex->a = 1.0f;
        }
    }
}

int terrain_bake_add(TerrainBake* bake, const Terrain* terrain, const char* object_name, const Mat4* matrix, const float (*layer_colors)[3],
    BakeMesh* out_meshes)
{
    int chunk_count = terrain_chunk_count(terrain);

    if (bake && bake->count + chunk_count > bake->capacity)
    {
        int capacity = bake->count + chunk_count;
        void* grown = SDL_realloc(bake->chunks, sizeof(BakedChunk) * (size_t)capacity);

        if (!grown)
        {
            return 0;
        }

        bake->chunks = grown;
        bake->capacity = capacity;
    }

    int* indices = bake ? SDL_malloc(sizeof(int) * (size_t)chunk_count) : NULL;

    if (!indices)
    {
        return 0;
    }

    BakedChunk* chunks = &bake->chunks[bake->count];
    int count = 0;
    int added = 0;

    for (int i = 0; i < chunk_count; i++)
    {
        if (terrain_chunk_has_surface(terrain, i))
        {
            indices[count++] = i;
        }
    }

    Build build = { terrain, indices, chunks, layer_colors };
    SDL_memset(chunks, 0, sizeof(BakedChunk) * (size_t)chunk_count);
    jobs_parallel_for(count, 1, build_meshes, &build);

    for (int i = 0; i < count; i++)
    {
        TerrainMesh built = chunks[i].mesh;

        if (built.index_count == 0)
        {
            terrain_mesh_free(&built);
            continue;
        }

        // Drawn with its lightmap for as long as its mesh is the same.
        chunks[added].key = terrain_chunk_bake_key(object_name, indices[i], built.hash);
        chunks[added].mesh = built;

        BakeMesh* out = &out_meshes[added];
        SDL_zerop(out);
        out->key = chunks[added].key;
        out->vertices = built.vertices;
        out->vertex_count = built.vertex_count;
        out->indices = built.indices;
        out->index_count = built.index_count;
        out->vertex_charts = built.vertex_charts;
        out->albedo[0] = out->albedo[1] = out->albedo[2] = 1.0f;
        out->occludes = 1;
        SDL_memcpy(out->model, matrix->m, sizeof(out->model));
        added++;
    }

    SDL_free(indices);
    bake->count += added;
    return added;
}

void terrain_bake_started(TerrainBake* bake)
{
    for (int i = 0; bake && i < bake->count; i++)
    {
        SDL_free(bake->chunks[i].mesh.vertices);
        bake->chunks[i].mesh.vertices = NULL;
    }
}

// --- After it -------------------------------------------------------------------------------------------
//
// The baker lights the texels that the charts' triangles cover ; the rest of their rectangle is left black. Coarser
// levels of detail take their lightmap from places among those triangles (TerrainLightmapSource), and read all that's in
// between : where a chart isn't convex, that's some of this black. It's given the light of the closest texel that has some.

// A chart's rectangle in its page, both ends included, and where its texels start among the chunk's.
typedef struct
{
    int x0, y0, x1, y1;
    size_t first;
} Rectangle;

static float segment_distance(float px, float py, const float a[2], const float b[2])
{
    float dx = b[0] - a[0];
    float dy = b[1] - a[1];
    float length = dx * dx + dy * dy;
    float t = length > 0.0f ? SDL_clamp(((px - a[0]) * dx + (py - a[1]) * dy) / length, 0.0f, 1.0f) : 0.0f;
    float x = px - a[0] - dx * t;
    float y = py - a[1] - dy * t;
    return x * x + y * y;
}

static float side(float px, float py, const float a[2], const float b[2])
{
    return (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0]);
}

static int is_covered(float px, float py, float corners[3][2])
{
    float s0 = side(px, py, corners[0], corners[1]);
    float s1 = side(px, py, corners[1], corners[2]);
    float s2 = side(px, py, corners[2], corners[0]);

    if ((s0 >= 0.0f && s1 >= 0.0f && s2 >= 0.0f) || (s0 <= 0.0f && s1 <= 0.0f && s2 <= 0.0f))
    {
        return 1;
    }

    return segment_distance(px, py, corners[0], corners[1]) <= REACH * REACH || segment_distance(px, py, corners[1], corners[2]) <= REACH * REACH ||
        segment_distance(px, py, corners[2], corners[0]) <= REACH * REACH;
}

// Spreads the covered texels' light to the others, a texel further each time. `queue` : room for all of them.
static void fill_rectangle(const Rectangle* rectangle, uint8_t* covered, int* queue, uint16_t* page, int page_size)
{
    int width = rectangle->x1 - rectangle->x0 + 1;
    int height = rectangle->y1 - rectangle->y0 + 1;
    int count = 0;

    for (int i = 0; i < width * height; i++)
    {
        static const uint16_t nothing[4];
        size_t pixel = (size_t)(rectangle->y0 + i / width) * (size_t)page_size + (size_t)(rectangle->x0 + i % width);

        // Near a triangle, but not enough for the baker.
        covered[i] = covered[i] && SDL_memcmp(&page[pixel * 4], nothing, sizeof(nothing)) != 0;

        if (covered[i])
        {
            queue[count++] = i;
        }
    }

    for (int next = 0; next < count; next++)
    {
        int x = queue[next] % width;
        int y = queue[next] / width;
        const uint16_t* from = &page[((size_t)(rectangle->y0 + y) * (size_t)page_size + (size_t)(rectangle->x0 + x)) * 4];

        for (int k = 0; k < 4; k++)
        {
            int nx = x + (k == 0) - (k == 1);
            int ny = y + (k == 2) - (k == 3);

            if (nx < 0 || ny < 0 || nx >= width || ny >= height || covered[ny * width + nx])
            {
                continue;
            }

            covered[ny * width + nx] = 1;
            queue[count++] = ny * width + nx;
            SDL_memcpy(&page[((size_t)(rectangle->y0 + ny) * (size_t)page_size + (size_t)(rectangle->x0 + nx)) * 4], from, sizeof(uint16_t) * 4);
        }
    }
}

static void fill_chunk(BakeResult* result, const BakedChunk* chunk)
{
    const TerrainMesh* mesh = &chunk->mesh;
    const float* uvs = NULL;
    const int* part_pages = NULL;
    int part_count = 0;
    int size = bake_page_size(result);

    if (!result->pages || !bake_object_lightmap(result, bake_find_object(result, chunk->key), mesh->vertex_count, &uvs, &part_pages, &part_count) ||
        part_count < 1 || part_pages[0] < 0)
    {
        return;
    }

    Rectangle* rectangles = SDL_malloc(sizeof(Rectangle) * (size_t)mesh->chart_count);
    size_t texel_count = 0;
    size_t largest = 0;

    for (int c = 0; rectangles && c < mesh->chart_count; c++)
    {
        rectangles[c].x0 = rectangles[c].y0 = size;
        rectangles[c].x1 = rectangles[c].y1 = -1;
    }

    // UVs go from the middle of a chart's first texel to, at most, that of its last one. Only its triangles' : a vertex
    // without any has no UV.
    for (int i = 0; rectangles && i < mesh->index_count; i++)
    {
        uint32_t v = mesh->indices[i];
        Rectangle* rectangle = &rectangles[mesh->vertex_charts[v]];
        float x = uvs[v * 2] * (float)size - 0.5f;
        float y = uvs[v * 2 + 1] * (float)size - 0.5f;
        rectangle->x0 = SDL_min(rectangle->x0, SDL_max(0, (int)SDL_floorf(x + 0.01f)));
        rectangle->y0 = SDL_min(rectangle->y0, SDL_max(0, (int)SDL_floorf(y + 0.01f)));
        rectangle->x1 = SDL_max(rectangle->x1, SDL_min(size - 1, (int)SDL_ceilf(x - 0.01f)));
        rectangle->y1 = SDL_max(rectangle->y1, SDL_min(size - 1, (int)SDL_ceilf(y - 0.01f)));
    }

    for (int c = 0; rectangles && c < mesh->chart_count; c++)
    {
        Rectangle* r = &rectangles[c];
        size_t area = r->x1 >= r->x0 && r->y1 >= r->y0 ? (size_t)(r->x1 - r->x0 + 1) * (size_t)(r->y1 - r->y0 + 1) : 0;
        r->first = texel_count;
        texel_count += area;
        largest = SDL_max(largest, area);
    }

    uint8_t* covered = SDL_calloc(SDL_max((size_t)1, texel_count), 1);
    int* queue = SDL_malloc(sizeof(int) * SDL_max((size_t)1, largest));

    for (int i = 0; rectangles && covered && queue && i < mesh->index_count; i += 3)
    {
        const Rectangle* r = &rectangles[mesh->vertex_charts[mesh->indices[i]]];
        float corners[3][2];

        for (int c = 0; c < 3; c++)
        {
            corners[c][0] = uvs[mesh->indices[i + c] * 2] * (float)size - 0.5f;
            corners[c][1] = uvs[mesh->indices[i + c] * 2 + 1] * (float)size - 0.5f;
        }

        int x0 = SDL_max(r->x0, (int)SDL_floorf(SDL_min(corners[0][0], SDL_min(corners[1][0], corners[2][0])) - REACH));
        int y0 = SDL_max(r->y0, (int)SDL_floorf(SDL_min(corners[0][1], SDL_min(corners[1][1], corners[2][1])) - REACH));
        int x1 = SDL_min(r->x1, (int)SDL_ceilf(SDL_max(corners[0][0], SDL_max(corners[1][0], corners[2][0])) + REACH));
        int y1 = SDL_min(r->y1, (int)SDL_ceilf(SDL_max(corners[0][1], SDL_max(corners[1][1], corners[2][1])) + REACH));

        for (int y = y0; y <= y1; y++)
        {
            for (int x = x0; x <= x1; x++)
            {
                uint8_t* texel = &covered[r->first + (size_t)(y - r->y0) * (size_t)(r->x1 - r->x0 + 1) + (size_t)(x - r->x0)];
                *texel = *texel || is_covered((float)x, (float)y, corners);
            }
        }
    }

    uint16_t* page = &result->pages[(size_t)part_pages[0] * (size_t)size * (size_t)size * 4];

    for (int c = 0; rectangles && covered && queue && c < mesh->chart_count; c++)
    {
        if (rectangles[c].x1 >= rectangles[c].x0 && rectangles[c].y1 >= rectangles[c].y0)
        {
            fill_rectangle(&rectangles[c], &covered[rectangles[c].first], queue, page, size);
        }
    }

    SDL_free(queue);
    SDL_free(covered);
    SDL_free(rectangles);
}

// Charts have their rectangles to themselves : chunks can share a page.
static void fill_chunks(void* context, int begin, int end)
{
    const TerrainBake* bake = context;

    for (int i = begin; i < end; i++)
    {
        fill_chunk(bake->result, &bake->chunks[i]);
    }
}

void terrain_bake_finish(TerrainBake* bake, BakeResult* result)
{
    if (!bake)
    {
        return;
    }

    if (result && bake->count > 0)
    {
        bake->result = result;
        bake_find_object(result, 0); // sorts them, before several threads ask
        jobs_parallel_for(bake->count, 1, fill_chunks, bake);
    }

    for (int i = 0; i < bake->count; i++)
    {
        terrain_mesh_free(&bake->chunks[i].mesh);
    }

    SDL_free(bake->chunks);
    SDL_free(bake);
}
