#include "detail/mesh_detail_build.h"

#include <SDL3/SDL.h>

#include "detail/mesh_simplify.h"
#include "jobs/jobs.h"

#define CLUSTER_TRIANGLES 512      // at most
#define CLUSTER_LEAST 16           // it's not worth being more precise than that
#define CLUSTER_REPEATS 1.0f       // how many times a cluster may be as large as its texture : a street is near by one end only
#define DENSITY_SHARE 0.1f         // of a cluster's area : what has even larger texels doesn't count
#define PIECE_SIZE (3 << 20)       // bytes, about : enough for a read to be worth it, little enough to come quickly
#define BASE_SIZE (64 << 10)       // what's always there, if the coarsest level isn't more than that
#define WHOLE_SIZE (192 << 10)     // pieces smaller than this are always there

// --- How dense textures are -------------------------------------------------------------------------------

typedef struct
{
    float bounds[6];
    float center[3];
    float area;
    float density;
} Triangle;

typedef struct
{
    DetailCluster* clusters;
    int count;
    int capacity;
} Clusters;

// Texture coordinates per meter, in the direction where the texture is the most stretched.
static float triangle_density(const MeshVertex* a, const MeshVertex* b, const MeshVertex* c, float* out_area)
{
    const float e1[3] = { b->x - a->x, b->y - a->y, b->z - a->z };
    const float e2[3] = { c->x - a->x, c->y - a->y, c->z - a->z };
    float length = SDL_sqrtf(e1[0] * e1[0] + e1[1] * e1[1] + e1[2] * e1[2]);
    *out_area = 0.0f;

    if (length <= 0.0f)
    {
        return 0.0f;
    }

    // In its plane : e1 along x.
    float x = (e1[0] * e2[0] + e1[1] * e2[1] + e1[2] * e2[2]) / length;
    float y = SDL_sqrtf(SDL_max(0.0f, e2[0] * e2[0] + e2[1] * e2[1] + e2[2] * e2[2] - x * x));
    *out_area = length * y * 0.5f;

    if (y <= length * 1e-5f)
    {
        return 0.0f;
    }

    // How the coordinates change along x and y ; the smallest stretch of that 2x2 matrix.
    const float du[2] = { b->u - a->u, c->u - a->u };
    const float dv[2] = { b->v - a->v, c->v - a->v };
    float ux = du[0] / length;
    float vx = dv[0] / length;
    float uy = (du[1] - ux * x) / y;
    float vy = (dv[1] - vx * x) / y;
    float sum = ux * ux + uy * uy + vx * vx + vy * vy;
    float determinant = SDL_fabsf(ux * vy - uy * vx);
    float smallest = SDL_sqrtf(SDL_max(0.0f, (sum - SDL_sqrtf(SDL_max(0.0f, sum * sum - 4.0f * determinant * determinant))) * 0.5f));
    return SDL_max(smallest, SDL_sqrtf(determinant) * 0.25f);
}

static int SDLCALL compare_density(const void* a, const void* b)
{
    float x = ((const Triangle*)a)->density;
    float y = ((const Triangle*)b)->density;
    return x < y ? -1 : x > y;
}

static int SDLCALL compare_center(void* context, const void* a, const void* b)
{
    int axis = *(const int*)context;
    float x = ((const Triangle*)a)->center[axis];
    float y = ((const Triangle*)b)->center[axis];
    return x < y ? -1 : x > y;
}

static void add_cluster(Clusters* clusters, Triangle* triangles, int count, const float bounds[6])
{
    if (clusters->count == clusters->capacity)
    {
        int capacity = SDL_max(4, clusters->capacity * 2);
        DetailCluster* grown = SDL_realloc(clusters->clusters, sizeof(DetailCluster) * (size_t)capacity);

        if (!grown)
        {
            return;
        }

        clusters->clusters = grown;
        clusters->capacity = capacity;
    }

    DetailCluster* cluster = &clusters->clusters[clusters->count++];
    float area = 0.0f;
    float below = 0.0f;
    cluster->density = 0.0f;
    SDL_memcpy(cluster->bounds, bounds, sizeof(cluster->bounds));
    SDL_qsort(triangles, (size_t)count, sizeof(Triangle), compare_density);

    // A single color all over has no density : it's never too coarse.
    for (int t = 0; t < count; t++)
    {
        area += triangles[t].density > 0.0f ? triangles[t].area : 0.0f;
    }

    for (int t = 0; t < count && area > 0.0f && below <= area * DENSITY_SHARE; t++)
    {
        if (triangles[t].density > 0.0f)
        {
            below += triangles[t].area;
            cluster->density = triangles[t].density;
        }
    }
}

static void split_clusters(Clusters* clusters, Triangle* triangles, int count)
{
    float bounds[6] = { 1e30f, 1e30f, 1e30f, -1e30f, -1e30f, -1e30f };
    float area = 0.0f;
    float density = 0.0f;
    int axis = 0;

    for (int t = 0; t < count; t++)
    {
        for (int a = 0; a < 3; a++)
        {
            bounds[a] = SDL_min(bounds[a], triangles[t].bounds[a]);
            bounds[a + 3] = SDL_max(bounds[a + 3], triangles[t].bounds[a + 3]);
        }

        area += triangles[t].area;
        density += triangles[t].area * triangles[t].density;
    }

    for (int a = 1; a < 3; a++)
    {
        axis = bounds[a + 3] - bounds[a] > bounds[axis + 3] - bounds[axis] ? a : axis;
    }

    // `density / area` : how many times a meter of it has the whole texture.
    if (count <= CLUSTER_LEAST || (count <= CLUSTER_TRIANGLES && (bounds[axis + 3] - bounds[axis]) * density <= CLUSTER_REPEATS * area))
    {
        add_cluster(clusters, triangles, count, bounds);
        return;
    }

    SDL_qsort_r(triangles, (size_t)count, sizeof(Triangle), compare_center, &axis);
    split_clusters(clusters, triangles, count / 2);
    split_clusters(clusters, triangles + count / 2, count - count / 2);
}

static void find_clusters(const MeshVertex* vertices, const uint32_t* indices, int index_count, Clusters* out_clusters)
{
    Triangle* triangles = SDL_malloc(sizeof(Triangle) * (size_t)SDL_max(1, index_count / 3));
    int count = 0;

    for (int i = 0; triangles && i + 2 < index_count; i += 3)
    {
        const MeshVertex* a = &vertices[indices[i]];
        const MeshVertex* b = &vertices[indices[i + 1]];
        const MeshVertex* c = &vertices[indices[i + 2]];
        Triangle* triangle = &triangles[count];
        triangle->density = triangle_density(a, b, c, &triangle->area);

        if (triangle->area > 0.0f)
        {
            for (int axis = 0; axis < 3; axis++)
            {
                const float at[3] = { (&a->x)[axis], (&b->x)[axis], (&c->x)[axis] };
                triangle->bounds[axis] = SDL_min(SDL_min(at[0], at[1]), at[2]);
                triangle->bounds[axis + 3] = SDL_max(SDL_max(at[0], at[1]), at[2]);
                triangle->center[axis] = (at[0] + at[1] + at[2]) / 3.0f;
            }

            count++;
        }
    }

    if (count > 0)
    {
        split_clusters(out_clusters, triangles, count);
    }

    SDL_free(triangles);
}

// --- Each part, on its own ----------------------------------------------------------------------------------

typedef struct
{
    Clusters clusters;
    SimplifiedLevel levels[MESH_DETAIL_MAX_LEVELS];
    int level_count;
    float center[3];
    size_t size;           // bytes, about
} Part;

typedef struct
{
    const MeshVertex* vertices;
    const uint32_t* indices;
    const DetailSource* sources;
    const uint8_t* is_locked;
    const int* charts;
    Part* parts;
    int max_levels;        // 0 : only the clusters
} PartJob;

static void build_parts(void* context, int begin, int end)
{
    const PartJob* job = context;

    for (int p = begin; p < end; p++)
    {
        const DetailSource* source = &job->sources[p];
        const uint32_t* indices = &job->indices[source->first_index];
        Part* part = &job->parts[p];
        float low[3] = { 1e30f, 1e30f, 1e30f };
        float high[3] = { -1e30f, -1e30f, -1e30f };
        find_clusters(job->vertices, indices, source->index_count, &part->clusters);

        if (job->max_levels == 0)
        {
            continue;
        }

        part->level_count = mesh_simplify(job->vertices, indices, source->index_count, job->is_locked, job->charts, part->levels, job->max_levels);
        part->size = (size_t)source->index_count * (sizeof(uint32_t) * 2 + sizeof(MeshVertex) / 4);

        for (int i = 0; i < source->index_count; i++)
        {
            const float* position = &job->vertices[indices[i]].x;

            for (int axis = 0; axis < 3; axis++)
            {
                low[axis] = SDL_min(low[axis], position[axis]);
                high[axis] = SDL_max(high[axis], position[axis]);
            }
        }

        for (int axis = 0; axis < 3; axis++)
        {
            part->center[axis] = (low[axis] + high[axis]) * 0.5f;
        }
    }
}

static uint32_t hash_position(const MeshVertex* vertex)
{
    const float position[3] = { vertex->x + 0.0f, vertex->y + 0.0f, vertex->z + 0.0f };
    uint32_t bits[3];
    SDL_memcpy(bits, position, sizeof(bits));
    uint32_t hash = bits[0] * 73856093u ^ bits[1] * 19349663u ^ bits[2] * 83492791u;
    return hash ^ hash >> 15;
}

// Where two parts touch : if one of them moved there, the gap would show.
static uint8_t* find_borders(const MeshVertex* vertices, int vertex_count, const uint32_t* indices, const DetailSource* parts, int part_count)
{
    uint8_t* is_border = SDL_calloc((size_t)SDL_max(1, vertex_count), 1);
    size_t size = 64;

    while (size < (size_t)vertex_count * 2)
    {
        size *= 2;
    }

    int* table = SDL_malloc(sizeof(int) * size);   // a vertex at each place
    int* owners = SDL_malloc(sizeof(int) * size);  // the first part there ; -1 : several
    int is_ready = is_border && table && owners;

    if (is_ready)
    {
        SDL_memset(table, 0xFF, sizeof(int) * size);
    }

    for (int pass = 0; is_ready && pass < 2; pass++)
    {
        for (int p = 0; p < part_count; p++)
        {
            for (int i = parts[p].first_index; i < parts[p].first_index + parts[p].index_count; i++)
            {
                const MeshVertex* vertex = &vertices[indices[i]];
                size_t slot = hash_position(vertex) & (size - 1);

                while (table[slot] >= 0 && (vertices[table[slot]].x != vertex->x || vertices[table[slot]].y != vertex->y || vertices[table[slot]].z != vertex->z))
                {
                    slot = (slot + 1) & (size - 1);
                }

                if (pass == 1)
                {
                    is_border[indices[i]] = owners[slot] < 0;
                }
                else if (table[slot] < 0)
                {
                    table[slot] = (int)indices[i];
                    owners[slot] = p;
                }
                else if (owners[slot] != p)
                {
                    owners[slot] = -1;
                }
            }
        }
    }

    SDL_free(table);
    SDL_free(owners);

    if (!is_ready)
    {
        SDL_free(is_border);
        is_border = NULL;
    }

    return is_border;
}

// --- The pieces -----------------------------------------------------------------------------------------------

typedef struct
{
    const Part* parts;
    int axis;
} CenterOrder;

static int SDLCALL compare_parts(void* context, const void* a, const void* b)
{
    const CenterOrder* order = context;
    float x = order->parts[*(const int*)a].center[order->axis];
    float y = order->parts[*(const int*)b].center[order->axis];
    return x < y ? -1 : x > y ? 1 : *(const int*)a - *(const int*)b;
}

// Halves them where there are too many for one : `pieces` gets each part's. Returns the next piece.
static int split_pieces(const Part* parts, int* order, int count, int next, int* pieces)
{
    float low[3] = { 1e30f, 1e30f, 1e30f };
    float high[3] = { -1e30f, -1e30f, -1e30f };
    size_t size = 0;

    for (int i = 0; i < count; i++)
    {
        size += parts[order[i]].size;

        for (int axis = 0; axis < 3; axis++)
        {
            low[axis] = SDL_min(low[axis], parts[order[i]].center[axis]);
            high[axis] = SDL_max(high[axis], parts[order[i]].center[axis]);
        }
    }

    if (count <= 1 || size <= PIECE_SIZE)
    {
        for (int i = 0; i < count; i++)
        {
            pieces[order[i]] = next;
        }

        return next + 1;
    }

    CenterOrder context = { parts, 0 };

    for (int axis = 1; axis < 3; axis++)
    {
        context.axis = high[axis] - low[axis] > high[context.axis] - low[context.axis] ? axis : context.axis;
    }

    SDL_qsort_r(order, (size_t)count, sizeof(int), compare_parts, &context);

    // Where half of the bytes are.
    size_t half = 0;
    int middle = 0;

    while (middle < count - 1 && (half < size / 2 || middle == 0))
    {
        half += parts[order[middle++]].size;
    }

    next = split_pieces(parts, order, middle, next, pieces);
    return split_pieces(parts, order + middle, count - middle, next, pieces);
}

static size_t layout_size(const DetailLayout* layout, int level)
{
    return sizeof(MeshVertex) * (size_t)layout->vertex_counts[level] + sizeof(uint32_t) * (size_t)layout->index_counts[level];
}

// Puts a piece's vertices and indices in their places, from the coarsest level to the finest.
static void lay_out_piece(MeshDetailBuild* build, const Part* parts, int index, int* numbers)
{
    DetailPiece* piece = &build->detail.pieces[index];
    DetailLayout* layout = &build->layouts[index];
    DetailPart* out_parts = (DetailPart*)build->detail.parts;
    piece->first_vertex = build->vertex_count;
    piece->level_count = 1;
    piece->asset = -1;
    layout->first_index = build->index_count;

    for (int p = 0; p < build->detail.part_count; p++)
    {
        if (out_parts[p].piece == index)
        {
            piece->level_count = SDL_max(piece->level_count, parts[p].level_count);
        }
    }

    for (int level = piece->level_count - 1; level >= 0; level--)
    {
        for (int p = 0; p < build->detail.part_count; p++)
        {
            DetailLevel* out = &out_parts[p].levels[level];

            if (out_parts[p].piece != index)
            {
                continue;
            }

            // It has no such level : its coarsest stands for it, as it did for the coarser ones.
            int own = SDL_min(level, parts[p].level_count - 1);

            if (own == parts[p].level_count - 1 && level < piece->level_count - 1)
            {
                *out = out_parts[p].levels[level + 1];
                continue;
            }

            const SimplifiedLevel* source = &parts[p].levels[own];
            out->first_index = build->index_count - layout->first_index;
            out->index_count = source->index_count;
            out->error = source->error;

            for (int i = 0; i < source->index_count; i++)
            {
                int vertex = (int)source->indices[i];

                if (numbers[vertex] < piece->first_vertex)
                {
                    build->sources[build->vertex_count] = vertex;
                    numbers[vertex] = build->vertex_count++;
                }

                build->indices[build->index_count++] = (uint32_t)(numbers[vertex] - piece->first_vertex);
            }
        }

        layout->vertex_counts[level] = build->vertex_count - piece->first_vertex;
        layout->index_counts[level] = build->index_count - layout->first_index;
    }

    piece->vertex_count = layout->vertex_counts[0];
    layout->index_count = layout->index_counts[0];
}

// Which of its levels are always there.
static void find_base(DetailLayout* layout, int level_count)
{
    layout->base = 0;

    if (layout_size(layout, 0) <= WHOLE_SIZE)
    {
        return;
    }

    layout->base = level_count - 1;

    while (layout->base > 0 && layout_size(layout, layout->base - 1) <= BASE_SIZE)
    {
        layout->base--;
    }
}

static int lay_out(MeshDetailBuild* build, const Part* parts, int vertex_count, unsigned flags)
{
    int part_count = build->detail.part_count;
    DetailPart* out_parts = (DetailPart*)build->detail.parts;
    int* order = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, part_count));
    int* pieces = SDL_calloc((size_t)SDL_max(1, part_count), sizeof(int));
    int* numbers = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, vertex_count)); // per original vertex : its last new one
    size_t index_count = 1;
    int is_ready = order && pieces && numbers;
    int piece_count = 1;

    for (int p = 0; is_ready && p < part_count; p++)
    {
        order[p] = p;

        for (int l = 0; l < parts[p].level_count; l++)
        {
            index_count += (size_t)parts[p].levels[l].index_count;
        }
    }

    if (is_ready && (flags & MESH_DETAIL_PIECES) && part_count > 0)
    {
        piece_count = split_pieces(parts, order, part_count, 0, pieces);
    }

    for (int p = 0; is_ready && p < part_count; p++)
    {
        out_parts[p].piece = pieces[p];
    }

    for (int v = 0; is_ready && v < vertex_count; v++)
    {
        numbers[v] = -1;
    }

    // A vertex is in as many pieces as the parts that use it, at most : rarely more than one.
    build->detail.piece_count = piece_count;
    build->detail.pieces = SDL_calloc((size_t)piece_count, sizeof(DetailPiece));
    build->layouts = SDL_calloc((size_t)piece_count, sizeof(DetailLayout));
    build->indices = SDL_malloc(sizeof(uint32_t) * index_count);
    build->sources = SDL_malloc(sizeof(int) * index_count);
    is_ready = is_ready && build->detail.pieces && build->layouts && build->indices && build->sources;

    for (int i = 0; is_ready && i < piece_count; i++)
    {
        lay_out_piece(build, parts, i, numbers);

        if (flags & MESH_DETAIL_PIECES)
        {
            find_base(&build->layouts[i], build->detail.pieces[i].level_count);
        }
    }

    SDL_free(order);
    SDL_free(pieces);
    SDL_free(numbers);
    return is_ready;
}

// Everything in one piece, as it is.
static int keep_as_is(MeshDetailBuild* build, const DetailSource* sources, int vertex_count)
{
    DetailPart* parts = (DetailPart*)build->detail.parts;
    build->detail.piece_count = 1;
    build->detail.pieces = SDL_calloc(1, sizeof(DetailPiece));
    build->vertex_count = vertex_count;

    if (!build->detail.pieces)
    {
        return 0;
    }

    build->detail.pieces[0].vertex_count = vertex_count;
    build->detail.pieces[0].level_count = 1;
    build->detail.pieces[0].asset = -1;

    for (int p = 0; p < build->detail.part_count; p++)
    {
        parts[p].levels[0].first_index = sources[p].first_index;
        parts[p].levels[0].index_count = sources[p].index_count;
    }

    return 1;
}

// The same triangles, each on the first of the vertices that are the same. SDL_free() them ; NULL : no memory.
static uint32_t* merge_vertices(const MeshVertex* vertices, int vertex_count, const uint32_t* indices, const DetailSource* parts, int part_count)
{
    size_t index_count = 0;
    size_t size = 64;

    for (int p = 0; p < part_count; p++)
    {
        index_count = SDL_max(index_count, (size_t)(parts[p].first_index + parts[p].index_count));
    }

    while (size < (size_t)vertex_count * 2)
    {
        size *= 2;
    }

    uint32_t* merged = SDL_malloc(sizeof(uint32_t) * SDL_max(1, index_count));
    int* table = SDL_malloc(sizeof(int) * size);
    int* firsts = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, vertex_count));

    if (merged && table && firsts)
    {
        SDL_memset(table, 0xFF, sizeof(int) * size);

        for (int v = 0; v < vertex_count; v++)
        {
            size_t slot = hash_position(&vertices[v]) * 31u + (size_t)SDL_murmur3_32(&vertices[v].nx, sizeof(MeshVertex) - sizeof(float) * 3, 0);

            for (slot &= size - 1; table[slot] >= 0 && SDL_memcmp(&vertices[table[slot]], &vertices[v], sizeof(MeshVertex)) != 0;)
            {
                slot = (slot + 1) & (size - 1);
            }

            table[slot] = table[slot] >= 0 ? table[slot] : v;
            firsts[v] = table[slot];
        }

        for (size_t i = 0; i < index_count; i++)
        {
            merged[i] = (uint32_t)firsts[indices[i]];
        }
    }
    else
    {
        SDL_free(merged);
        merged = NULL;
    }

    SDL_free(table);
    SDL_free(firsts);
    return merged;
}

int mesh_detail_build(const MeshVertex* vertices, int vertex_count, const uint32_t* indices, const int* charts, const DetailSource* sources,
    int part_count, unsigned flags, MeshDetailBuild* out_build)
{
    SDL_zerop(out_build);
    uint32_t* merged = flags && !charts ? merge_vertices(vertices, vertex_count, indices, sources, part_count) : NULL;
    indices = merged ? merged : indices;
    Part* parts = SDL_calloc((size_t)SDL_max(1, part_count), sizeof(Part));
    DetailPart* out_parts = SDL_calloc((size_t)SDL_max(1, part_count), sizeof(DetailPart));
    uint8_t* is_border = flags ? find_borders(vertices, vertex_count, indices, sources, part_count) : NULL;
    out_build->detail.parts = out_parts;
    out_build->detail.part_count = part_count;
    int is_ready = parts && out_parts && (is_border || !flags);

    if (is_ready)
    {
        PartJob job = { vertices, indices, sources, is_border, charts, parts, !flags ? 0 : (flags & MESH_DETAIL_LEVELS) ? MESH_DETAIL_MAX_LEVELS : 1 };
        jobs_parallel_for(part_count, 1, build_parts, &job);
        int cluster_count = 0;

        for (int p = 0; p < part_count; p++)
        {
            out_parts[p].first_cluster = cluster_count;
            out_parts[p].cluster_count = parts[p].clusters.count;
            cluster_count += parts[p].clusters.count;
            is_ready &= parts[p].level_count > 0 || !flags;
        }

        DetailCluster* clusters = SDL_malloc(sizeof(DetailCluster) * (size_t)SDL_max(1, cluster_count));
        out_build->detail.clusters = clusters;
        out_build->detail.cluster_count = cluster_count;

        for (int p = 0; clusters && p < part_count; p++)
        {
            if (parts[p].clusters.count > 0)
            {
                SDL_memcpy(&clusters[out_parts[p].first_cluster], parts[p].clusters.clusters, sizeof(DetailCluster) * (size_t)parts[p].clusters.count);
            }
        }

        is_ready = is_ready && clusters && (flags ? lay_out(out_build, parts, vertex_count, flags) : keep_as_is(out_build, sources, vertex_count));
    }

    for (int p = 0; parts && p < part_count; p++)
    {
        for (int l = 0; l < parts[p].level_count; l++)
        {
            SDL_free(parts[p].levels[l].indices);
        }

        SDL_free(parts[p].clusters.clusters);
    }

    SDL_free(parts);
    SDL_free(is_border);
    SDL_free(merged);

    if (!is_ready)
    {
        mesh_detail_free(out_build);
    }

    return is_ready;
}

void mesh_detail_free(MeshDetailBuild* build)
{
    SDL_free((void*)build->detail.parts);
    SDL_free((void*)build->detail.clusters);
    SDL_free(build->detail.pieces);
    SDL_free(build->layouts);
    SDL_free(build->sources);
    SDL_free(build->indices);
    SDL_zerop(build);
}
