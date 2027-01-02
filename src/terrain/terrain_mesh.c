#include "terrain/terrain_mesh.h"

#include <SDL3/SDL.h>

#define CELLS TERRAIN_CHUNK_CELLS
#define UNIT 1024        // vertices are placed on a grid : this many steps per voxel. Integers, so that every machine agrees
#define CHART_COS 0.8    // how far a chart's triangles may turn from its first one : 37 degrees, as for models (model.c)
#define BUCKET (4 * UNIT)
#define BUCKETS 11       // along an axis, around a chunk and its borders

// A level of detail while it's being made : each vertex once, whatever its charts.
typedef struct
{
    int (*places)[3];        // from the chunk's corner, in 1 / UNIT voxels
    MeshVertex* vertices;
    int vertex_count;
    uint32_t* triangles;     // 3 vertices each
    int triangle_count;
    uint8_t* borders;        // per vertex : which of the terrain's own sides it's on, a bit each

    int* first_triangles;    // the triangles around each vertex : from first_triangles[v] to first_triangles[v + 1]
    int* around;

    double (*normals)[3];    // per triangle, normalized ; all zeros : it has no area
    int* triangle_charts;
    int chart_count;

    uint32_t* corners;       // the triangles, once their vertices are split between charts
    int* vertex_charts;      // per split vertex
    int* vertex_sources;     // the vertex each one is a copy of
    int split_count;
} Level;

// The first level's triangles, found by where they are.
typedef struct
{
    int first[BUCKETS * BUCKETS * BUCKETS + 1];
    int* triangles;
    float (*spheres)[4];     // around each triangle : its middle, and its radius
    int* chart_first;        // and by their chart : chart_triangles, from chart_first[c] to chart_first[c + 1]
    int* chart_triangles;
} Buckets;

static void free_level(Level* level)
{
    SDL_free(level->places);
    SDL_free(level->vertices);
    SDL_free(level->triangles);
    SDL_free(level->borders);
    SDL_free(level->first_triangles);
    SDL_free(level->around);
    SDL_free(level->normals);
    SDL_free(level->triangle_charts);
    SDL_free(level->corners);
    SDL_free(level->vertex_charts);
    SDL_free(level->vertex_sources);
    SDL_zerop(level);
}

// --- Extracting the surface -----------------------------------------------------------------------------

static const int edge_corners[12][2] = {
    { 0, 1 }, { 2, 3 }, { 4, 5 }, { 6, 7 }, // along X
    { 0, 2 }, { 1, 3 }, { 4, 6 }, { 5, 7 }, // Y
    { 0, 4 }, { 1, 5 }, { 2, 6 }, { 3, 7 }  // Z
};

// The samples a level reads : two more than its cells on each side.
typedef struct
{
    int16_t* values;
    int size;                // along each axis
    int step;                // voxels
    int cells;               // the chunk's own, along an axis
} Samples;

static int sample_index(const Samples* s, int x, int y, int z) // from the chunk's corner, in steps
{
    return ((z + 2) * s->size + y + 2) * s->size + x + 2;
}

static int read_samples(const Terrain* terrain, const int position[3], int lod, Samples* out)
{
    out->step = 1 << lod;
    out->cells = CELLS >> lod;
    out->size = out->cells + 5;

    size_t total = (size_t)(out->size * out->size * out->size);
    const int first[3] = { position[0] * CELLS - 2 * out->step, position[1] * CELLS - 2 * out->step, position[2] * CELLS - 2 * out->step };
    const int count[3] = { out->size, out->size, out->size };
    out->values = SDL_malloc(sizeof(int16_t) * total);

    if (!out->values)
    {
        return 0;
    }

    terrain_read(terrain, first, count, out->step, out->values);

    // All air, or all ground ?
    int first_sign = out->values[0] < 0;

    for (size_t i = 1; i < total; i++)
    {
        if ((out->values[i] < 0) != first_sign)
        {
            return 1;
        }
    }

    SDL_free(out->values);
    out->values = NULL;
    return 0;
}

// The vertex of a cell the surface goes through : the middle of where it crosses the cell's edges. 0 : it doesn't.
static int place_vertex(const Samples* s, const int cell[3], int out_place[3], Vec3* out_gradient)
{
    int base = sample_index(s, cell[0], cell[1], cell[2]);
    const int strides[3] = { 1, s->size, s->size * s->size };
    int corners[8];
    int inside = 0;

    for (int c = 0; c < 8; c++)
    {
        corners[c] = s->values[base + (c & 1) * strides[0] + ((c >> 1) & 1) * strides[1] + (c >> 2) * strides[2]];
        inside |= (corners[c] < 0) << c;
    }

    if (inside == 0 || inside == 255)
    {
        return 0;
    }

    int sum[3] = { 0, 0, 0 };
    int crossings = 0;

    for (int e = 0; e < 12; e++)
    {
        int a = edge_corners[e][0];
        int b = edge_corners[e][1];

        if (((inside >> a) & 1) == ((inside >> b) & 1))
        {
            continue;
        }

        int along = e / 4;

        for (int axis = 0; axis < 3; axis++)
        {
            sum[axis] += axis == along ? corners[a] * UNIT / (corners[a] - corners[b]) : ((a >> axis) & 1) * UNIT;
        }

        crossings++;
    }

    float f[3];

    for (int axis = 0; axis < 3; axis++)
    {
        int in_cell = sum[axis] / crossings;
        out_place[axis] = (cell[axis] * UNIT + in_cell) * s->step;
        f[axis] = (float)in_cell / (float)UNIT;
    }

    // The distances' slope there : between the corners', each from the samples on both its sides.
    float g[3] = { 0.0f, 0.0f, 0.0f };

    for (int c = 0; c < 8; c++)
    {
        int index = base + (c & 1) * strides[0] + ((c >> 1) & 1) * strides[1] + (c >> 2) * strides[2];
        float weight = ((c & 1) ? f[0] : 1.0f - f[0]) * ((c & 2) ? f[1] : 1.0f - f[1]) * ((c & 4) ? f[2] : 1.0f - f[2]);

        for (int axis = 0; axis < 3; axis++)
        {
            g[axis] += weight * (float)(s->values[index + strides[axis]] - s->values[index - strides[axis]]);
        }
    }

    *out_gradient = vec3(g[0], g[1], g[2]);
    return 1;
}

static long long squared_distance(const int a[3], const int b[3])
{
    long long x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return x * x + y * y + z * z;
}

static void normal_of(const int a[3], const int b[3], const int c[3], double out[3])
{
    long long u[3], v[3];

    for (int axis = 0; axis < 3; axis++)
    {
        u[axis] = b[axis] - a[axis];
        v[axis] = c[axis] - a[axis];
    }

    double n[3] = { (double)(u[1] * v[2] - u[2] * v[1]), (double)(u[2] * v[0] - u[0] * v[2]), (double)(u[0] * v[1] - u[1] * v[0]) };
    double length = SDL_sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);

    for (int axis = 0; axis < 3; axis++)
    {
        out[axis] = length > 0.0 ? n[axis] / length : 0.0;
    }
}

static int add_triangle(Level* level, uint32_t a, uint32_t b, uint32_t c)
{
    uint32_t* corners = &level->triangles[level->triangle_count * 3];
    double normal[3];
    normal_of(level->places[a], level->places[b], level->places[c], normal);

    // Flattened against one of the terrain's sides.
    if (normal[0] == 0.0 && normal[1] == 0.0 && normal[2] == 0.0)
    {
        return 0;
    }

    corners[0] = a;
    corners[1] = b;
    corners[2] = c;
    SDL_memcpy(level->normals[level->triangle_count], normal, sizeof(normal));
    level->triangle_count++;
    return 1;
}

// Surface nets : a vertex in each cell the surface goes through, and a quad across each edge it crosses, between the four
// cells around. The cells before the chunk's first ones are there too, for the quads on its border : their vertices are
// the same as the neighbor's, made of the same samples. The chunk after has those of the other border.
static int extract(const Terrain* terrain, const int position[3], int lod, int with_shading, Level* out)
{
    Samples s;

    if (!read_samples(terrain, position, lod, &s))
    {
        return 0;
    }

    // The last chunks along each axis also have the cells past the terrain's side, where it's cut.
    int last[3];

    for (int axis = 0; axis < 3; axis++)
    {
        last[axis] = position[axis] == terrain->chunks[axis] - 1 ? s.cells : s.cells - 1;
    }

    int across = s.cells + 2;
    int* ids = SDL_malloc(sizeof(int) * (size_t)(across * across * across));
    int capacity = 0;

    if (!ids)
    {
        SDL_free(s.values);
        return 0;
    }

    int ok = 1;

    for (int z = -1; ok && z <= last[2]; z++)
    {
        for (int y = -1; ok && y <= last[1]; y++)
        {
            for (int x = -1; x <= last[0]; x++)
            {
                const int cell[3] = { x, y, z };
                int place[3];
                Vec3 slope;
                int* id = &ids[((z + 1) * across + y + 1) * across + x + 1];
                *id = -1;

                if (!place_vertex(&s, cell, place, &slope))
                {
                    continue;
                }

                if (out->vertex_count == capacity)
                {
                    capacity = SDL_max(512, capacity * 2);
                    void* places = SDL_realloc(out->places, sizeof(*out->places) * (size_t)capacity);
                    out->places = places ? places : out->places;
                    void* vertices = SDL_realloc(out->vertices, sizeof(MeshVertex) * (size_t)capacity);
                    out->vertices = vertices ? vertices : out->vertices;
                    void* borders = SDL_realloc(out->borders, (size_t)capacity);
                    out->borders = borders ? borders : out->borders;

                    if (!places || !vertices || !borders)
                    {
                        ok = 0;
                        break;
                    }
                }

                // Where the terrain is cut, the cut is straight.
                Vec3 voxels = vec3(0.0f, 0.0f, 0.0f);
                uint8_t borders = 0;

                for (int axis = 0; axis < 3; axis++)
                {
                    if (cell[axis] == -1 && position[axis] == 0)
                    {
                        place[axis] = 0;
                        borders |= (uint8_t)(1 << axis);
                    }
                    else if (cell[axis] == s.cells)
                    {
                        place[axis] = CELLS * UNIT;
                        borders |= (uint8_t)(8 << axis);
                    }

                    (&voxels.x)[axis] = (float)(position[axis] * CELLS * UNIT + place[axis]) / (float)UNIT;
                }

                *id = out->vertex_count++;
                SDL_memcpy(out->places[*id], place, sizeof(place));
                out->borders[*id] = borders;

                MeshVertex* vertex = &out->vertices[*id];
                Vec3 local = terrain_to_local(terrain, voxels);
                SDL_zerop(vertex);
                vertex->x = local.x;
                vertex->y = local.y;
                vertex->z = local.z;

                if (with_shading)
                {
                    Vec3 normal = vec3_dot(slope, slope) > 1e-6f ? vec3_normalize(slope) : terrain_up(terrain, local);
                    float weights[TERRAIN_LAYERS];
                    terrain_surface_weights(terrain, voxels, normal, weights);
                    vertex->nx = normal.x;
                    vertex->ny = normal.y;
                    vertex->nz = normal.z;
                    vertex->r = weights[0];
                    vertex->g = weights[1];
                    vertex->b = weights[2];
                    vertex->a = weights[3];
                    vertex->tx = 1.0f;
                    vertex->tw = 1.0f;
                }
            }
        }
    }

    // No more than three quads per vertex : each has the vertex of the cell after it, along all axes, for its own.
    out->triangles = ok ? SDL_malloc(sizeof(uint32_t) * 18 * (size_t)SDL_max(1, out->vertex_count)) : NULL;
    out->normals = ok ? SDL_malloc(sizeof(*out->normals) * 6 * (size_t)SDL_max(1, out->vertex_count)) : NULL;
    ok = ok && out->triangles && out->normals;

    for (int axis = 0; ok && axis < 3; axis++)
    {
        int b = (axis + 1) % 3;
        int c = (axis + 2) % 3;
        int p[3];

        for (p[2] = 0; p[2] <= (axis == 2 ? s.cells - 1 : last[2]); p[2]++)
        {
            for (p[1] = 0; p[1] <= (axis == 1 ? s.cells - 1 : last[1]); p[1]++)
            {
                for (p[0] = 0; p[0] <= (axis == 0 ? s.cells - 1 : last[0]); p[0]++)
                {
                    int q[3] = { p[0], p[1], p[2] };
                    q[axis]++;
                    int from = s.values[sample_index(&s, p[0], p[1], p[2])] < 0;
                    int to = s.values[sample_index(&s, q[0], q[1], q[2])] < 0;

                    if (from == to)
                    {
                        continue;
                    }

                    // The cells around the edge, counterclockwise seen from its end.
                    static const int turns[4][2] = { { -1, -1 }, { 0, -1 }, { 0, 0 }, { -1, 0 } };
                    uint32_t quad[4];

                    for (int i = 0; i < 4; i++)
                    {
                        int cell[3] = { p[0], p[1], p[2] };
                        cell[b] += turns[i][0];
                        cell[c] += turns[i][1];
                        quad[from ? i : 3 - i] = (uint32_t)ids[((cell[2] + 1) * across + cell[1] + 1) * across + cell[0] + 1];
                    }

                    // Cut along its shorter diagonal.
                    if (squared_distance(out->places[quad[0]], out->places[quad[2]]) <= squared_distance(out->places[quad[1]], out->places[quad[3]]))
                    {
                        add_triangle(out, quad[0], quad[1], quad[2]);
                        add_triangle(out, quad[0], quad[2], quad[3]);
                    }
                    else
                    {
                        add_triangle(out, quad[1], quad[2], quad[3]);
                        add_triangle(out, quad[1], quad[3], quad[0]);
                    }
                }
            }
        }
    }

    SDL_free(ids);
    SDL_free(s.values);
    return ok && out->triangle_count > 0;
}

static int find_triangles_around(Level* level)
{
    level->first_triangles = SDL_calloc((size_t)level->vertex_count + 2, sizeof(int));
    level->around = SDL_malloc(sizeof(int) * 3 * (size_t)level->triangle_count);

    if (!level->first_triangles || !level->around)
    {
        return 0;
    }

    int* first = level->first_triangles;

    for (int i = 0; i < level->triangle_count * 3; i++)
    {
        first[level->triangles[i] + 2]++;
    }

    for (int v = 0; v < level->vertex_count; v++)
    {
        first[v + 2] += first[v + 1];
    }

    for (int i = 0; i < level->triangle_count * 3; i++)
    {
        level->around[first[level->triangles[i] + 1]++] = i / 3;
    }

    return 1;
}

// --- Charts -------------------------------------------------------------------------------------------

static double dot3(const double a[3], const double b[3])
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

// The first level's : grown over the triangles sharing corners, while they face nearly the same way as the first one.
static int grow_charts(Level* level)
{
    level->triangle_charts = SDL_malloc(sizeof(int) * (size_t)level->triangle_count);
    int* queue = SDL_malloc(sizeof(int) * (size_t)level->triangle_count);

    if (!level->triangle_charts || !queue)
    {
        SDL_free(queue);
        return 0;
    }

    for (int t = 0; t < level->triangle_count; t++)
    {
        level->triangle_charts[t] = -1;
    }

    for (int seed = 0; seed < level->triangle_count; seed++)
    {
        if (level->triangle_charts[seed] >= 0)
        {
            continue;
        }

        int head = 0;
        int tail = 0;
        queue[tail++] = seed;
        level->triangle_charts[seed] = level->chart_count;

        while (head < tail)
        {
            const uint32_t* corners = &level->triangles[queue[head++] * 3];

            for (int c = 0; c < 3; c++)
            {
                for (int i = level->first_triangles[corners[c]]; i < level->first_triangles[corners[c] + 1]; i++)
                {
                    int other = level->around[i];

                    if (level->triangle_charts[other] < 0 && dot3(level->normals[other], level->normals[seed]) >= CHART_COS)
                    {
                        level->triangle_charts[other] = level->chart_count;
                        queue[tail++] = other;
                    }
                }
            }
        }

        level->chart_count++;
    }

    SDL_free(queue);
    return 1;
}

// Gives each chart vertices of its own : the first one to use a vertex keeps it, the others get copies, after all the rest.
static int split_vertices(Level* level)
{
    int most = level->vertex_count + level->triangle_count * 3;
    level->corners = SDL_malloc(sizeof(uint32_t) * 3 * (size_t)level->triangle_count);
    level->vertex_charts = SDL_malloc(sizeof(int) * (size_t)most);
    level->vertex_sources = SDL_malloc(sizeof(int) * (size_t)most);
    int* next = SDL_malloc(sizeof(int) * (size_t)most);

    if (!level->corners || !level->vertex_charts || !level->vertex_sources || !next)
    {
        SDL_free(next);
        return 0;
    }

    level->split_count = level->vertex_count;

    for (int v = 0; v < level->vertex_count; v++)
    {
        level->vertex_charts[v] = -1;
        level->vertex_sources[v] = v;
        next[v] = -1;
    }

    for (int i = 0; i < level->triangle_count * 3; i++)
    {
        int chart = level->triangle_charts ? level->triangle_charts[i / 3] : 0;
        int v = (int)level->triangles[i];

        if (level->vertex_charts[v] < 0)
        {
            level->vertex_charts[v] = chart;
        }

        while (level->vertex_charts[v] != chart && next[v] >= 0)
        {
            v = next[v];
        }

        if (level->vertex_charts[v] != chart)
        {
            int copy = level->split_count++;
            level->vertex_charts[copy] = chart;
            level->vertex_sources[copy] = level->vertex_sources[v];
            next[copy] = -1;
            next[v] = copy;
            v = copy;
        }

        level->corners[i] = (uint32_t)v;
    }

    // Left alone by triangles that had no area.
    for (int v = 0; v < level->vertex_count; v++)
    {
        level->vertex_charts[v] = SDL_max(level->vertex_charts[v], 0);
    }

    SDL_free(next);
    return 1;
}

// --- The lightmap of the levels that aren't baked -------------------------------------------------------

static int bucket_of(float place)
{
    return SDL_clamp((int)SDL_floorf(place / (float)BUCKET) + 1, 0, BUCKETS - 1);
}

static Vec3 place_vec3(const int place[3])
{
    return vec3((float)place[0], (float)place[1], (float)place[2]);
}

// The items of each key, one key after the other : from out_first[key] to out_first[key + 1]. `out_first` : zeros.
static void sort_by(const int* keys, int count, int key_count, int* out_first, int* out_items)
{
    for (int i = 0; i < count; i++)
    {
        out_first[keys[i] + 1]++;
    }

    for (int k = 0; k < key_count; k++)
    {
        out_first[k + 1] += out_first[k];
    }

    for (int i = 0; i < count; i++)
    {
        out_items[out_first[keys[i]]++] = i;
    }

    // Filling it moved each start to the next one's.
    for (int k = key_count; k > 0; k--)
    {
        out_first[k] = out_first[k - 1];
    }

    out_first[0] = 0;
}

static int fill_buckets(const Level* level, Buckets* out)
{
    size_t count = (size_t)SDL_max(1, level->triangle_count);
    SDL_zerop(out);
    out->triangles = SDL_malloc(sizeof(int) * count);
    out->spheres = SDL_malloc(sizeof(*out->spheres) * count);
    out->chart_first = SDL_calloc((size_t)level->chart_count + 1, sizeof(int));
    out->chart_triangles = SDL_malloc(sizeof(int) * count);
    int* buckets = SDL_malloc(sizeof(int) * count);

    if (!out->triangles || !out->spheres || !out->chart_first || !out->chart_triangles || !buckets)
    {
        SDL_free(buckets);
        return 0;
    }

    for (int t = 0; t < level->triangle_count; t++)
    {
        Vec3 corners[3];
        float* sphere = out->spheres[t];

        for (int c = 0; c < 3; c++)
        {
            corners[c] = place_vec3(level->places[level->triangles[t * 3 + c]]);
        }

        Vec3 middle = vec3_scale(vec3_add(vec3_add(corners[0], corners[1]), corners[2]), 1.0f / 3.0f);
        sphere[0] = middle.x;
        sphere[1] = middle.y;
        sphere[2] = middle.z;
        sphere[3] = 0.0f;

        for (int c = 0; c < 3; c++)
        {
            sphere[3] = SDL_max(sphere[3], vec3_length(vec3_sub(corners[c], middle)));
        }

        buckets[t] = (bucket_of(middle.z) * BUCKETS + bucket_of(middle.y)) * BUCKETS + bucket_of(middle.x);
    }

    sort_by(buckets, level->triangle_count, BUCKETS * BUCKETS * BUCKETS, out->first, out->triangles);
    sort_by(level->triangle_charts, level->triangle_count, level->chart_count, out->chart_first, out->chart_triangles);
    SDL_free(buckets);
    return 1;
}

static void free_buckets(Buckets* buckets)
{
    if (buckets)
    {
        SDL_free(buckets->triangles);
        SDL_free(buckets->spheres);
        SDL_free(buckets->chart_first);
        SDL_free(buckets->chart_triangles);
        SDL_free(buckets);
    }
}

// The closest point of a triangle (Ericson, "Real-Time Collision Detection"). Returns its squared distance.
static float closest_in_triangle(Vec3 p, Vec3 a, Vec3 b, Vec3 c, float out_weights[3])
{
    Vec3 ab = vec3_sub(b, a), ac = vec3_sub(c, a), ap = vec3_sub(p, a);
    Vec3 bp = vec3_sub(p, b), cp = vec3_sub(p, c);
    float d1 = vec3_dot(ab, ap), d2 = vec3_dot(ac, ap);
    float d3 = vec3_dot(ab, bp), d4 = vec3_dot(ac, bp);
    float d5 = vec3_dot(ab, cp), d6 = vec3_dot(ac, cp);
    float va = d3 * d6 - d5 * d4, vb = d5 * d2 - d1 * d6, vc = d1 * d4 - d3 * d2;
    float v = 0.0f;
    float w = 0.0f;

    if (d1 <= 0.0f && d2 <= 0.0f)
    {
        // a
    }
    else if (d3 >= 0.0f && d4 <= d3)
    {
        v = 1.0f;
    }
    else if (d6 >= 0.0f && d5 <= d6)
    {
        w = 1.0f;
    }
    else if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f)
    {
        v = d1 / (d1 - d3);
    }
    else if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f)
    {
        w = d2 / (d2 - d6);
    }
    else if (va <= 0.0f && d4 - d3 >= 0.0f && d5 - d6 >= 0.0f)
    {
        w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        v = 1.0f - w;
    }
    else
    {
        float sum = va + vb + vc;
        v = sum != 0.0f ? vb / sum : 0.0f;
        w = sum != 0.0f ? vc / sum : 0.0f;
    }

    out_weights[0] = 1.0f - v - w;
    out_weights[1] = v;
    out_weights[2] = w;

    Vec3 offset = vec3_sub(ap, vec3_add(vec3_scale(ab, v), vec3_scale(ac, w)));
    return vec3_dot(offset, offset);
}

// Keeps a triangle if it's closer than the best one so far. Most are ruled out by the sphere around them.
static void try_triangle(const Level* level, const Buckets* buckets, int t, Vec3 p, int* best, float* best_distance, float out_weights[3])
{
    const float* sphere = buckets->spheres[t];
    Vec3 offset = vec3_sub(p, vec3(sphere[0], sphere[1], sphere[2]));
    float reach = SDL_sqrtf(*best_distance) + sphere[3];

    if (*best >= 0 && vec3_dot(offset, offset) > reach * reach)
    {
        return;
    }

    const uint32_t* corners = &level->triangles[t * 3];
    float weights[3];
    float distance = closest_in_triangle(p, place_vec3(level->places[corners[0]]), place_vec3(level->places[corners[1]]),
        place_vec3(level->places[corners[2]]), weights);

    if (distance < *best_distance)
    {
        *best_distance = distance;
        *best = t;
        SDL_memcpy(out_weights, weights, sizeof(weights));
    }
}

// The triangle of a chart of the first level closest to a point.
static int closest_in_chart(const Level* level, const Buckets* buckets, Vec3 p, int chart, float out_weights[3])
{
    float best_distance = 1e30f;
    int best = -1;

    for (int i = buckets->chart_first[chart]; i < buckets->chart_first[chart + 1]; i++)
    {
        try_triangle(level, buckets, buckets->chart_triangles[i], p, &best, &best_distance, out_weights);
    }

    return best;
}

// The first level's triangle closest to a point, among those facing the same way as `normal` ; NULL : among all.
static int closest_triangle(const Level* level, const Buckets* buckets, Vec3 p, const double* normal, float out_weights[3])
{
    const int center[3] = { bucket_of(p.x), bucket_of(p.y), bucket_of(p.z) };
    float best_distance = 1e30f;
    int best = -1;

    for (int ring = 0; ring < BUCKETS; ring++)
    {
        // Triangles are in the bucket of their middle : they come up to two voxels closer.
        float nearest = (float)((ring - 1) * BUCKET - 2 * UNIT);

        if (best >= 0 && nearest > 0.0f && nearest * nearest > best_distance)
        {
            break;
        }

        for (int z = SDL_max(0, center[2] - ring); z <= SDL_min(BUCKETS - 1, center[2] + ring); z++)
        {
            for (int y = SDL_max(0, center[1] - ring); y <= SDL_min(BUCKETS - 1, center[1] + ring); y++)
            {
                int whole_row = SDL_abs(z - center[2]) == ring || SDL_abs(y - center[1]) == ring;

                for (int x = center[0] - ring; x <= center[0] + ring; x += whole_row || ring == 0 ? 1 : 2 * ring)
                {
                    if (x < 0 || x >= BUCKETS)
                    {
                        continue;
                    }

                    int bucket = (z * BUCKETS + y) * BUCKETS + x;

                    for (int i = buckets->first[bucket]; i < buckets->first[bucket + 1]; i++)
                    {
                        int t = buckets->triangles[i];

                        if (!normal || dot3(level->normals[t], normal) > 0.0)
                        {
                            try_triangle(level, buckets, t, p, &best, &best_distance, out_weights);
                        }
                    }
                }
            }
        }
    }

    return best;
}

// Each triangle of a coarser level goes to the chart that's the closest to it.
static int borrow_charts(Level* level, const Level* baked, const Buckets* buckets)
{
    level->triangle_charts = SDL_malloc(sizeof(int) * (size_t)level->triangle_count);

    if (!level->triangle_charts)
    {
        return 0;
    }

    for (int t = 0; t < level->triangle_count; t++)
    {
        const uint32_t* corners = &level->triangles[t * 3];
        Vec3 middle = vec3_scale(vec3_add(vec3_add(place_vec3(level->places[corners[0]]), place_vec3(level->places[corners[1]])),
            place_vec3(level->places[corners[2]])), 1.0f / 3.0f);
        float weights[3];
        int closest = closest_triangle(baked, buckets, middle, level->normals[t], weights);
        closest = closest >= 0 ? closest : closest_triangle(baked, buckets, middle, NULL, weights);
        level->triangle_charts[t] = closest >= 0 ? baked->triangle_charts[closest] : 0;
    }

    return 1;
}

// --- Putting it together --------------------------------------------------------------------------------

static int reserve(TerrainMesh* mesh, int* vertex_capacity, int* index_capacity, int vertices, int indices)
{
    if (mesh->vertex_count + vertices > *vertex_capacity)
    {
        int capacity = SDL_max(*vertex_capacity * 2, mesh->vertex_count + vertices);
        void* grown = SDL_realloc(mesh->vertices, sizeof(MeshVertex) * (size_t)capacity);

        if (!grown)
        {
            return 0;
        }

        mesh->vertices = grown;
        grown = SDL_realloc(mesh->lightmap_sources, sizeof(TerrainLightmapSource) * (size_t)capacity);

        if (!grown)
        {
            return 0;
        }

        mesh->lightmap_sources = grown;
        *vertex_capacity = capacity;
    }

    if (mesh->index_count + indices > *index_capacity)
    {
        int capacity = SDL_max(*index_capacity * 2, mesh->index_count + indices);
        void* grown = SDL_realloc(mesh->indices, sizeof(uint32_t) * (size_t)capacity);

        if (!grown)
        {
            return 0;
        }

        mesh->indices = grown;
        *index_capacity = capacity;
    }

    return 1;
}

// Whether a triangle's edge, from a to b, is the last one before the chunk's border : no other triangle has it.
static int is_open_edge(const Level* level, uint32_t a, uint32_t b)
{
    for (int i = level->first_triangles[a]; i < level->first_triangles[a + 1]; i++)
    {
        const uint32_t* corners = &level->triangles[level->around[i] * 3];

        for (int c = 0; c < 3; c++)
        {
            if (corners[c] == b && corners[(c + 1) % 3] == a)
            {
                return 0;
            }
        }
    }

    return 1;
}

// Along its open edges, strips going down into the ground : where the neighbor is at another level of detail, the two
// borders don't match, and one sees them through the cracks rather than what's behind.
static int add_skirts(const Terrain* terrain, const Level* level, int lod, TerrainMesh* mesh, int* vertex_capacity, int* index_capacity)
{
    TerrainLod* out = &mesh->lods[lod];
    float depth = ((float)(1 << lod) * 1.5f + 0.5f) * terrain->voxel_size;
    int* lowered = SDL_malloc(sizeof(int) * (size_t)level->split_count);

    if (!lowered)
    {
        return 0;
    }

    for (int v = 0; v < level->split_count; v++)
    {
        lowered[v] = -1;
    }

    int ok = 1;

    for (int i = 0; ok && i < level->triangle_count * 3; i++)
    {
        int next = i % 3 == 2 ? i - 2 : i + 1;
        uint32_t a = level->triangles[i];
        uint32_t b = level->triangles[next];

        // Where the terrain itself ends, there's no neighbor.
        if ((level->borders[a] & level->borders[b]) || !is_open_edge(level, a, b))
        {
            continue;
        }

        const int ends[2] = { (int)level->corners[i], (int)level->corners[next] };
        uint32_t strip[2];
        ok = reserve(mesh, vertex_capacity, index_capacity, 2, 6);

        for (int e = 0; ok && e < 2; e++)
        {
            if (lowered[ends[e]] < 0)
            {
                int from = out->first_vertex + ends[e];
                int to = mesh->vertex_count++;
                MeshVertex vertex = mesh->vertices[from];
                vertex.x -= vertex.nx * depth;
                vertex.y -= vertex.ny * depth;
                vertex.z -= vertex.nz * depth;
                vertex.u = depth; // it's lit as what it goes down from
                mesh->vertices[to] = vertex;
                lowered[ends[e]] = to;

                TerrainLightmapSource own = { { (uint32_t)from, (uint32_t)from, (uint32_t)from }, { 1.0f, 0.0f, 0.0f } };
                mesh->lightmap_sources[to] = lod == 0 ? own : mesh->lightmap_sources[from];
            }

            strip[e] = (uint32_t)lowered[ends[e]];
        }

        if (ok)
        {
            uint32_t top_a = (uint32_t)(out->first_vertex + ends[0]);
            uint32_t top_b = (uint32_t)(out->first_vertex + ends[1]);
            const uint32_t quad[6] = { top_b, top_a, strip[0], top_b, strip[0], strip[1] };
            SDL_memcpy(&mesh->indices[mesh->index_count], quad, sizeof(quad));
            mesh->index_count += 6;
            out->skirt_index_count += 6;
        }
    }

    SDL_free(lowered);
    return ok;
}

static uint32_t hash_bytes(uint32_t hash, const void* data, size_t size)
{
    const uint8_t* bytes = data;

    for (size_t i = 0; i < size; i++)
    {
        hash = (hash ^ bytes[i]) * 16777619u;
    }

    return hash;
}

static int add_level(const Terrain* terrain, const Level* level, const Level* baked, const Buckets* buckets, int lod, TerrainMesh* mesh,
    int* vertex_capacity, int* index_capacity)
{
    TerrainLod* out = &mesh->lods[lod];

    if (!reserve(mesh, vertex_capacity, index_capacity, level->split_count, level->triangle_count * 3))
    {
        return 0;
    }

    out->first_vertex = mesh->vertex_count;
    out->vertex_count = level->split_count;
    out->first_index = mesh->index_count;
    out->index_count = level->triangle_count * 3;
    mesh->vertex_count += level->split_count;
    mesh->index_count += level->triangle_count * 3;

    for (int v = 0; v < level->split_count; v++)
    {
        TerrainLightmapSource* source = &mesh->lightmap_sources[out->first_vertex + v];
        int from = level->vertex_sources[v];
        mesh->vertices[out->first_vertex + v] = level->vertices[from];
        SDL_zerop(source);

        if (lod > 0 && buckets && baked->triangle_count > 0)
        {
            int t = closest_in_chart(baked, buckets, place_vec3(level->places[from]), level->vertex_charts[v], source->weights);

            for (int c = 0; t >= 0 && c < 3; c++)
            {
                source->vertices[c] = baked->corners[t * 3 + c];
            }
        }
    }

    for (int i = 0; i < level->triangle_count * 3; i++)
    {
        mesh->indices[out->first_index + i] = (uint32_t)out->first_vertex + level->corners[i];
    }

    return add_skirts(terrain, level, lod, mesh, vertex_capacity, index_capacity);
}

static void find_bounds(TerrainMesh* mesh)
{
    for (int axis = 0; axis < 3; axis++)
    {
        mesh->bounds[axis] = 1e30f;
        mesh->bounds[axis + 3] = -1e30f;
    }

    for (int v = 0; v < mesh->vertex_count; v++)
    {
        const float p[3] = { mesh->vertices[v].x, mesh->vertices[v].y, mesh->vertices[v].z };

        for (int axis = 0; axis < 3; axis++)
        {
            mesh->bounds[axis] = SDL_min(mesh->bounds[axis], p[axis]);
            mesh->bounds[axis + 3] = SDL_max(mesh->bounds[axis + 3], p[axis]);
        }
    }
}

// The first level alone, as it is or with its charts.
static int take_first_level(Level* level, TerrainMeshUse use, TerrainMesh* mesh)
{
    int with_charts = use == TERRAIN_MESH_BAKE;
    mesh->vertex_count = with_charts ? level->split_count : level->vertex_count;
    mesh->index_count = level->triangle_count * 3;
    mesh->lods[0].vertex_count = mesh->vertex_count;
    mesh->lods[0].index_count = mesh->index_count;

    if (with_charts)
    {
        mesh->vertices = SDL_malloc(sizeof(MeshVertex) * (size_t)mesh->vertex_count);

        for (int v = 0; mesh->vertices && v < mesh->vertex_count; v++)
        {
            mesh->vertices[v] = level->vertices[level->vertex_sources[v]];
        }

        mesh->indices = level->corners;
        level->corners = NULL;
    }
    else
    {
        mesh->vertices = level->vertices;
        mesh->indices = level->triangles;
        level->vertices = NULL;
        level->triangles = NULL;
    }

    return mesh->vertices != NULL;
}

int terrain_mesh_build(const Terrain* terrain, int chunk, TerrainMeshUse use, TerrainMesh* out)
{
    SDL_zerop(out);

    if (chunk < 0 || chunk >= terrain_chunk_count(terrain))
    {
        return 0;
    }

    int position[3];
    terrain_chunk_position(terrain, chunk, position);

    Level levels[TERRAIN_LODS];
    Buckets* buckets = NULL;
    int with_levels = use == TERRAIN_MESH_DRAW || use == TERRAIN_MESH_LIGHTMAPPED;
    int with_charts = use == TERRAIN_MESH_LIGHTMAPPED || use == TERRAIN_MESH_BAKE;
    int level_count = with_levels ? TERRAIN_LODS : 1;
    int vertex_capacity = 0;
    int index_capacity = 0;
    int ok = 1;
    int found = 0;
    SDL_zeroa(levels);

    if (use == TERRAIN_MESH_COLLISION)
    {
        ok = extract(terrain, position, 0, 0, &levels[0]) && take_first_level(&levels[0], use, out);
        found = ok;
    }
    else
    {
        for (int lod = 0; ok && lod < level_count; lod++)
        {
            Level* level = &levels[lod];

            if (!extract(terrain, position, lod, 1, level))
            {
                level->triangle_count = 0; // nothing at this level
                continue;
            }

            found = 1;
            ok = find_triangles_around(level);

            if (ok && lod == 0)
            {
                ok = !with_charts || grow_charts(level);
                out->hash = hash_bytes(hash_bytes(2166136261u, level->places, sizeof(*level->places) * (size_t)level->vertex_count),
                    level->triangles, sizeof(uint32_t) * 3 * (size_t)level->triangle_count);
                int has_lightmap = with_charts && with_levels;
                buckets = ok && has_lightmap ? SDL_malloc(sizeof(Buckets)) : NULL;
                ok = ok && (!has_lightmap || (buckets && fill_buckets(level, buckets)));
            }
            else if (ok && buckets)
            {
                ok = borrow_charts(level, &levels[0], buckets);
            }

            ok = ok && split_vertices(level);

            if (ok)
            {
                ok = with_levels ? add_level(terrain, level, &levels[0], buckets, lod, out, &vertex_capacity, &index_capacity) :
                    take_first_level(level, use, out);
            }
        }

        if (!with_charts)
        {
            SDL_free(out->lightmap_sources);
            out->lightmap_sources = NULL;
        }
        else if (ok && found)
        {
            out->vertex_charts = levels[0].vertex_charts;
            out->chart_count = levels[0].chart_count;
            levels[0].vertex_charts = NULL;
        }
    }

    for (int lod = 0; lod < TERRAIN_LODS; lod++)
    {
        free_level(&levels[lod]);
    }

    free_buckets(buckets);

    if (!ok || !found)
    {
        terrain_mesh_free(out);
        return 0;
    }

    find_bounds(out);
    return 1;
}

void terrain_mesh_free(TerrainMesh* mesh)
{
    SDL_free(mesh->vertices);
    SDL_free(mesh->indices);
    SDL_free(mesh->vertex_charts);
    SDL_free(mesh->lightmap_sources);
    SDL_zerop(mesh);
}

int terrain_chunk_has_surface(const Terrain* terrain, int chunk)
{
    int position[3];
    terrain_chunk_position(terrain, chunk, position);

    int sign = -1;

    for (int z = position[2] - 1; z <= position[2] + 1; z++)
    {
        for (int y = position[1] - 1; y <= position[1] + 1; y++)
        {
            for (int x = position[0] - 1; x <= position[0] + 1; x++)
            {
                int neighbor = terrain_chunk_index(terrain, x, y, z);

                if (neighbor < 0)
                {
                    continue;
                }

                const TerrainChunk* data = &terrain->data[neighbor];

                if (data->distances || (sign >= 0 && sign != (data->distance < 0)))
                {
                    return 1;
                }

                sign = data->distance < 0;
            }
        }
    }

    return 0;
}

uint32_t terrain_chunk_key(const char* object_name, int chunk)
{
    uint32_t hash = hash_bytes(2166136261u, object_name, SDL_strlen(object_name));
    const uint8_t bytes[6] = { '#', 't', (uint8_t)chunk, (uint8_t)(chunk >> 8), (uint8_t)(chunk >> 16), (uint8_t)(chunk >> 24) };
    return hash_bytes(hash, bytes, sizeof(bytes));
}

uint32_t terrain_chunk_bake_key(const char* object_name, int chunk, uint32_t mesh_hash)
{
    const uint8_t bytes[4] = { (uint8_t)mesh_hash, (uint8_t)(mesh_hash >> 8), (uint8_t)(mesh_hash >> 16), (uint8_t)(mesh_hash >> 24) };
    return hash_bytes(terrain_chunk_key(object_name, chunk), bytes, sizeof(bytes));
}

void terrain_vertex_albedo(const Terrain* terrain, const MeshVertex* vertex, const float (*layer_colors)[3], float out[3])
{
    const float weights[TERRAIN_LAYERS] = { vertex->r, vertex->g, vertex->b, vertex->a };
    out[0] = out[1] = out[2] = 0.0f;

    for (int l = 0; l < TERRAIN_LAYERS; l++)
    {
        const float* color = layer_colors ? layer_colors[l] : terrain->layers[l].color;

        for (int c = 0; c < 3; c++)
        {
            out[c] += weights[l] * color[c];
        }
    }
}
