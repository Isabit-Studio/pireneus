#include "proxy/proxy_simplify.h"

#include <SDL3/SDL.h>

// The sum of squared distances to planes, each weighted by the area it stands for.
typedef struct
{
    double xx, xy, xz, xw;
    double yy, yz, yw;
    double zz, zw;
    double ww;
    double weight;
} Quadric;

typedef struct
{
    float cost;
    int a, b;
    uint32_t stamp;          // of both vertices, when it was computed : it's outdated once either has changed
} Collapse;

typedef struct
{
    float (*positions)[3];
    Quadric* quadrics;
    float* errors;           // how far what each vertex stands for may be from it
    uint32_t* stamps;
    int* first_corner;       // per vertex : a list of its triangles' corners, through next_corner
    int* last_corner;
    int vertex_count;

    uint32_t* indices;       // per corner
    int* next_corner;
    unsigned char* removed;  // per triangle
    int triangle_count;

    Collapse* heap;
    int heap_count;
    int heap_capacity;
    int* marks;              // per vertex : the last search that saw it
    int mark;
    const ProxyBvh* source;
} Simplifier;

// A border moves about as easily as a surface this many times wider than its edges' length.
#define BORDER_WEIGHT 4.0
// The mean distance to a vertex's planes says little of those that are few, the sides of a thin bar next to its faces :
// the farthest may be about this many times farther.
#define MEAN_TO_MAX 2.0
// A triangle may turn by this much in a collapse (cosine), no more : past it, the surface folds.
#define MIN_TURN_COS 0.25f
// Collapses whose error is under this share of the limit leave the surface where it was.
#define SAFE_ERROR 0.1

// --- Cleaning ---------------------------------------------------------------------------------------------------

static uint32_t hash_bits(uint32_t a, uint32_t b, uint32_t c)
{
    uint32_t hash = a * 73856093u ^ b * 19349663u ^ c * 83492791u;
    hash ^= hash >> 15;
    hash *= 2246822519u;
    return hash ^ (hash >> 13);
}

static int table_size_for(int count)
{
    int size = 16;

    while (size < count * 2)
    {
        size *= 2;
    }

    return size;
}

int* proxy_weld(const float* positions, int stride, int vertex_count)
{
    int table_size = table_size_for(vertex_count);
    int* table = SDL_malloc(sizeof(int) * (size_t)table_size);
    int* welded = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, vertex_count));
    SDL_memset(table, 0xFF, sizeof(int) * (size_t)table_size);

    for (int v = 0; v < vertex_count; v++)
    {
        const float* p = &positions[(size_t)v * (size_t)stride];
        uint32_t bits[3];

        for (int axis = 0; axis < 3; axis++)
        {
            float value = p[axis] + 0.0f; // -0 is 0
            SDL_memcpy(&bits[axis], &value, sizeof(value));
        }

        uint32_t slot = hash_bits(bits[0], bits[1], bits[2]) & (uint32_t)(table_size - 1);

        while (table[slot] >= 0)
        {
            const float* other = &positions[(size_t)table[slot] * (size_t)stride];

            if (other[0] == p[0] && other[1] == p[1] && other[2] == p[2])
            {
                break;
            }

            slot = (slot + 1) & (uint32_t)(table_size - 1);
        }

        if (table[slot] < 0)
        {
            table[slot] = v;
        }

        welded[v] = table[slot];
    }

    SDL_free(table);
    return welded;
}

// The vertices of each cell of a grid become one, where they are on average.
static int* weld_cells(const ProxyGeometry* geometry, float cell)
{
    int vertex_count = geometry->vertex_count;
    int table_size = table_size_for(vertex_count);
    int* table = SDL_malloc(sizeof(int) * (size_t)table_size);
    int* welded = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, vertex_count));
    int (*cells)[3] = SDL_malloc(sizeof(int) * 3 * (size_t)SDL_max(1, vertex_count));
    double (*sums)[4] = SDL_calloc((size_t)SDL_max(1, vertex_count), sizeof(double) * 4);
    SDL_memset(table, 0xFF, sizeof(int) * (size_t)table_size);

    for (int v = 0; v < vertex_count; v++)
    {
        const float* p = &geometry->positions[v * 3];

        for (int axis = 0; axis < 3; axis++)
        {
            cells[v][axis] = (int)SDL_floorf(p[axis] / cell);
        }

        uint32_t slot = hash_bits((uint32_t)cells[v][0], (uint32_t)cells[v][1], (uint32_t)cells[v][2]) & (uint32_t)(table_size - 1);

        while (table[slot] >= 0 && SDL_memcmp(cells[table[slot]], cells[v], sizeof(cells[v])) != 0)
        {
            slot = (slot + 1) & (uint32_t)(table_size - 1);
        }

        if (table[slot] < 0)
        {
            table[slot] = v;
        }

        int first = table[slot];
        welded[v] = first;
        sums[first][0] += p[0];
        sums[first][1] += p[1];
        sums[first][2] += p[2];
        sums[first][3] += 1.0;
    }

    for (int v = 0; v < vertex_count; v++)
    {
        for (int axis = 0; welded[v] == v && axis < 3; axis++)
        {
            geometry->positions[v * 3 + axis] = (float)(sums[v][axis] / sums[v][3]);
        }
    }

    SDL_free(table);
    SDL_free(cells);
    SDL_free(sums);
    return welded;
}

// Without the triangles that became flat, those there several times (the two sides of a thin sheet, once welded), and
// the vertices nothing uses.
static void compact(ProxyGeometry* geometry, const int* welded)
{
    int triangle_count = geometry->index_count / 3;
    int table_size = table_size_for(triangle_count);
    int* table = SDL_malloc(sizeof(int) * (size_t)table_size);
    uint32_t (*keys)[3] = SDL_malloc(sizeof(uint32_t) * 3 * (size_t)SDL_max(1, triangle_count));
    int* renumbered = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, geometry->vertex_count));
    SDL_memset(table, 0xFF, sizeof(int) * (size_t)table_size);
    int kept = 0;

    for (int t = 0; t < triangle_count; t++)
    {
        uint32_t corners[3];

        for (int k = 0; k < 3; k++)
        {
            corners[k] = geometry->indices[t * 3 + k];
            corners[k] = welded ? (uint32_t)welded[corners[k]] : corners[k];
        }

        if (corners[0] == corners[1] || corners[1] == corners[2] || corners[2] == corners[0])
        {
            continue;
        }

        uint32_t key[3] = { corners[0], corners[1], corners[2] };

        if (key[0] > key[1]) { uint32_t swap = key[0]; key[0] = key[1]; key[1] = swap; }
        if (key[1] > key[2]) { uint32_t swap = key[1]; key[1] = key[2]; key[2] = swap; }
        if (key[0] > key[1]) { uint32_t swap = key[0]; key[0] = key[1]; key[1] = swap; }

        uint32_t slot = hash_bits(key[0], key[1], key[2]) & (uint32_t)(table_size - 1);

        while (table[slot] >= 0 && SDL_memcmp(keys[table[slot]], key, sizeof(key)) != 0)
        {
            slot = (slot + 1) & (uint32_t)(table_size - 1);
        }

        if (table[slot] >= 0)
        {
            continue;
        }

        table[slot] = kept;
        SDL_memcpy(keys[kept], key, sizeof(key));
        SDL_memcpy(&geometry->indices[kept * 3], corners, sizeof(corners));
        kept++;
    }

    geometry->index_count = kept * 3;
    SDL_memset(renumbered, 0xFF, sizeof(int) * (size_t)SDL_max(1, geometry->vertex_count));

    for (int i = 0; i < geometry->index_count; i++)
    {
        renumbered[geometry->indices[i]] = 0;
    }

    int vertex_count = 0;

    for (int v = 0; v < geometry->vertex_count; v++)
    {
        if (renumbered[v] == 0)
        {
            SDL_memmove(&geometry->positions[vertex_count * 3], &geometry->positions[v * 3], sizeof(float) * 3);
            renumbered[v] = vertex_count++;
        }
    }

    for (int i = 0; i < geometry->index_count; i++)
    {
        geometry->indices[i] = (uint32_t)renumbered[geometry->indices[i]];
    }

    geometry->vertex_count = vertex_count;
    SDL_free(table);
    SDL_free(keys);
    SDL_free(renumbered);
}

static float triangle_area(const float* a, const float* b, const float* c, float out_normal[3])
{
    float e1[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
    float e2[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
    float n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
    float length = SDL_sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    float scale = length > 0.0f ? 1.0f / length : 0.0f;

    out_normal[0] = n[0] * scale;
    out_normal[1] = n[1] * scale;
    out_normal[2] = n[2] * scale;
    return length * 0.5f;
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

// Connected pieces too small to be seen go away... but not a wall's bricks or a roof's tiles : where small pieces make
// up a surface together, measured cell by cell, they stay.
static void drop_small_pieces(ProxyGeometry* geometry, float size)
{
    int vertex_count = geometry->vertex_count;
    int triangle_count = geometry->index_count / 3;
    int* parents = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, vertex_count));
    float (*bounds)[6] = SDL_malloc(sizeof(float) * 6 * (size_t)SDL_max(1, vertex_count));

    for (int v = 0; v < vertex_count; v++)
    {
        parents[v] = v;

        for (int axis = 0; axis < 3; axis++)
        {
            bounds[v][axis] = bounds[v][axis + 3] = geometry->positions[v * 3 + axis];
        }
    }

    for (int i = 0; i < geometry->index_count; i++)
    {
        int a = find_root(parents, (int)geometry->indices[i]);
        int b = find_root(parents, (int)geometry->indices[i - i % 3]);

        if (a != b)
        {
            parents[a] = b;

            for (int axis = 0; axis < 3; axis++)
            {
                bounds[b][axis] = SDL_min(bounds[b][axis], bounds[a][axis]);
                bounds[b][axis + 3] = SDL_max(bounds[b][axis + 3], bounds[a][axis + 3]);
            }
        }
    }

    // What the small pieces cover, in cells a few pieces wide.
    float cell = size * 4.0f;
    int table_size = table_size_for(triangle_count);
    int* table = SDL_malloc(sizeof(int) * (size_t)table_size);
    int (*cells)[3] = SDL_malloc(sizeof(int) * 3 * (size_t)SDL_max(1, triangle_count));
    float* areas = SDL_calloc((size_t)SDL_max(1, triangle_count), sizeof(float));
    int* triangle_cell = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, triangle_count));
    SDL_memset(table, 0xFF, sizeof(int) * (size_t)table_size);

    for (int t = 0; t < triangle_count; t++)
    {
        const uint32_t* ix = &geometry->indices[t * 3];
        const float* box = bounds[find_root(parents, (int)ix[0])];
        float dx = box[3] - box[0], dy = box[4] - box[1], dz = box[5] - box[2];
        triangle_cell[t] = -1;

        if (dx * dx + dy * dy + dz * dz >= size * size)
        {
            continue;
        }

        for (int axis = 0; axis < 3; axis++)
        {
            cells[t][axis] = (int)SDL_floorf((box[axis] + box[axis + 3]) * 0.5f / cell);
        }

        uint32_t slot = hash_bits((uint32_t)cells[t][0], (uint32_t)cells[t][1], (uint32_t)cells[t][2]) & (uint32_t)(table_size - 1);

        while (table[slot] >= 0 && SDL_memcmp(cells[table[slot]], cells[t], sizeof(cells[t])) != 0)
        {
            slot = (slot + 1) & (uint32_t)(table_size - 1);
        }

        if (table[slot] < 0)
        {
            table[slot] = t;
        }

        float normal[3];
        triangle_cell[t] = table[slot];
        areas[table[slot]] += triangle_area(&geometry->positions[ix[0] * 3], &geometry->positions[ix[1] * 3], &geometry->positions[ix[2] * 3], normal);
    }

    int kept = 0;

    for (int t = 0; t < triangle_count; t++)
    {
        // Closed pieces show about a sixth of their area to any side : a full layer of them has six cells' worth.
        if (triangle_cell[t] < 0 || areas[triangle_cell[t]] > cell * cell * 1.5f)
        {
            SDL_memmove(&geometry->indices[kept * 3], &geometry->indices[t * 3], sizeof(uint32_t) * 3);
            kept++;
        }
    }

    geometry->index_count = kept * 3;
    SDL_free(parents);
    SDL_free(bounds);
    SDL_free(table);
    SDL_free(cells);
    SDL_free(areas);
    SDL_free(triangle_cell);
    compact(geometry, NULL);
}

// --- Quadrics ---------------------------------------------------------------------------------------------------

static void quadric_add_plane(Quadric* q, const float normal[3], const float point[3], double weight)
{
    double x = normal[0], y = normal[1], z = normal[2];
    double w = -(x * point[0] + y * point[1] + z * point[2]);

    q->xx += weight * x * x;
    q->xy += weight * x * y;
    q->xz += weight * x * z;
    q->xw += weight * x * w;
    q->yy += weight * y * y;
    q->yz += weight * y * z;
    q->yw += weight * y * w;
    q->zz += weight * z * z;
    q->zw += weight * z * w;
    q->ww += weight * w * w;
    q->weight += weight;
}

static void quadric_add(Quadric* q, const Quadric* other)
{
    double* to = &q->xx;
    const double* from = &other->xx;

    for (int i = 0; i < (int)(sizeof(Quadric) / sizeof(double)); i++)
    {
        to[i] += from[i];
    }
}

// The mean squared distance to its planes.
static double quadric_error(const Quadric* q, const double p[3])
{
    double x = p[0], y = p[1], z = p[2];
    double sum = q->xx * x * x + q->yy * y * y + q->zz * z * z + 2.0 * (q->xy * x * y + q->xz * x * z + q->yz * y * z) +
        2.0 * (q->xw * x + q->yw * y + q->zw * z) + q->ww;

    return q->weight > 0.0 ? SDL_max(sum, 0.0) / q->weight : 0.0;
}

// What moving a vertex to `p` costs : from its planes, but never more than how far it goes.
static double move_error(const Simplifier* s, int vertex, const double p[3])
{
    const float* from = s->positions[vertex];
    double x = p[0] - from[0], y = p[1] - from[1], z = p[2] - from[2];
    double moved = s->errors[vertex] + SDL_sqrt(x * x + y * y + z * z);
    double error = quadric_error(&s->quadrics[vertex], p) * (MEAN_TO_MAX * MEAN_TO_MAX);
    return SDL_min(error, moved * moved);
}

// Each vertex's own error, rather than the error of their sum : a chimney's few planes wouldn't count for much next to
// those of the whole roof it's collapsed into.
static double collapse_error(const Simplifier* s, int a, int b, const double p[3])
{
    double error_a = move_error(s, a, p);
    double error_b = move_error(s, b, p);
    return SDL_max(error_a, error_b);
}

// Where the edge is best collapsed to, and what it costs.
static double best_position(const Simplifier* s, int a, int b, double out[3])
{
    const float* pa = s->positions[a];
    const float* pb = s->positions[b];
    double candidates[4][3];
    int count = 0;
    double length = 0.0;

    for (int axis = 0; axis < 3; axis++)
    {
        candidates[0][axis] = ((double)pa[axis] + pb[axis]) * 0.5;
        candidates[1][axis] = pa[axis];
        candidates[2][axis] = pb[axis];
        length += ((double)pb[axis] - pa[axis]) * ((double)pb[axis] - pa[axis]);
    }

    count = 3;

    // The point the planes agree on best, if there's one (not on a flat surface), and not far.
    Quadric q = s->quadrics[a];
    quadric_add(&q, &s->quadrics[b]);

    double c00 = q.yy * q.zz - q.yz * q.yz;
    double c01 = q.xz * q.yz - q.xy * q.zz;
    double c02 = q.xy * q.yz - q.xz * q.yy;
    double determinant = q.xx * c00 + q.xy * c01 + q.xz * c02;
    double scale = q.weight * q.weight * q.weight;

    if (SDL_fabs(determinant) > scale * 1e-4)
    {
        double c11 = q.xx * q.zz - q.xz * q.xz;
        double c12 = q.xy * q.xz - q.xx * q.yz;
        double c22 = q.xx * q.yy - q.xy * q.xy;
        double* p = candidates[3];
        p[0] = -(c00 * q.xw + c01 * q.yw + c02 * q.zw) / determinant;
        p[1] = -(c01 * q.xw + c11 * q.yw + c12 * q.zw) / determinant;
        p[2] = -(c02 * q.xw + c12 * q.yw + c22 * q.zw) / determinant;

        double distance = 0.0;

        for (int axis = 0; axis < 3; axis++)
        {
            distance += (p[axis] - candidates[0][axis]) * (p[axis] - candidates[0][axis]);
        }

        count = distance <= length * 4.0 ? 4 : 3;
    }

    double best = 0.0;
    int chosen = -1;

    for (int i = count - 1; i >= 0; i--)
    {
        double error = collapse_error(s, a, b, candidates[i]);

        if (chosen < 0 || error < best * 0.999 - 1e-18)
        {
            best = error;
            chosen = i;
        }
    }

    SDL_memcpy(out, candidates[chosen], sizeof(double) * 3);
    return best;
}

// --- Collapses, the cheapest first ------------------------------------------------------------------------------

static void heap_push(Simplifier* s, const Collapse* collapse)
{
    if (s->heap_count == s->heap_capacity)
    {
        s->heap_capacity = SDL_max(1024, s->heap_capacity * 2);
        s->heap = SDL_realloc(s->heap, sizeof(Collapse) * (size_t)s->heap_capacity);
    }

    int i = s->heap_count++;

    while (i > 0 && s->heap[(i - 1) / 2].cost > collapse->cost)
    {
        s->heap[i] = s->heap[(i - 1) / 2];
        i = (i - 1) / 2;
    }

    s->heap[i] = *collapse;
}

static Collapse heap_pop(Simplifier* s)
{
    Collapse top = s->heap[0];
    Collapse last = s->heap[--s->heap_count];
    int i = 0;

    for (;;)
    {
        int child = i * 2 + 1;

        if (child >= s->heap_count)
        {
            break;
        }

        if (child + 1 < s->heap_count && s->heap[child + 1].cost < s->heap[child].cost)
        {
            child++;
        }

        if (s->heap[child].cost >= last.cost)
        {
            break;
        }

        s->heap[i] = s->heap[child];
        i = child;
    }

    s->heap[i] = last;
    return top;
}

static void push_edge(Simplifier* s, int a, int b)
{
    double p[3];
    double length = 0.0;
    Collapse collapse;
    collapse.a = a;
    collapse.b = b;
    collapse.stamp = s->stamps[a] + s->stamps[b];

    for (int axis = 0; axis < 3; axis++)
    {
        double d = (double)s->positions[a][axis] - s->positions[b][axis];
        length += d * d;
    }

    // Short edges first where nothing else tells them apart (a flat surface), for triangles of even shapes.
    collapse.cost = (float)(best_position(s, a, b, p) + length * 1e-7);
    heap_push(s, &collapse);
}

// Whether a vertex's triangles keep facing the same way once it's moved ; those holding `other` go away.
static int keeps_facing(const Simplifier* s, int vertex, int other, const float p[3])
{
    for (int c = s->first_corner[vertex]; c >= 0; c = s->next_corner[c])
    {
        int t = c / 3;

        if (s->removed[t])
        {
            continue;
        }

        int b = (int)s->indices[t * 3 + (c + 1) % 3];
        int d = (int)s->indices[t * 3 + (c + 2) % 3];

        if (b == other || d == other)
        {
            continue;
        }

        float before[3], after[3];
        float area = triangle_area(s->positions[vertex], s->positions[b], s->positions[d], before);
        float new_area = triangle_area(p, s->positions[b], s->positions[d], after);

        if (area > 0.0f && (new_area <= area * 1e-5f || before[0] * after[0] + before[1] * after[1] + before[2] * after[2] < MIN_TURN_COS))
        {
            return 0;
        }
    }

    return 1;
}

// Whether a moved vertex's triangles are still near the original surface. Quadrics alone may say so of ones that aren't :
// the sides of a lattice's bars hardly count next to their faces, and it would end up as a few sheets over its holes.
static int stays_near(const Simplifier* s, int vertex, int other, const float p[3], float distance)
{
    for (int c = s->first_corner[vertex]; c >= 0; c = s->next_corner[c])
    {
        int t = c / 3;

        if (s->removed[t])
        {
            continue;
        }

        int b = (int)s->indices[t * 3 + (c + 1) % 3];
        int d = (int)s->indices[t * 3 + (c + 2) % 3];

        if (b == other || d == other)
        {
            continue;
        }

        // Its middle, and that of one of the edges that moved : its neighbor looks at the other.
        float middle[3], edge[3];

        for (int axis = 0; axis < 3; axis++)
        {
            edge[axis] = (p[axis] + s->positions[b][axis]) * 0.5f;
            middle[axis] = (p[axis] + s->positions[b][axis] + s->positions[d][axis]) / 3.0f;
        }

        if (!proxy_bvh_near(s->source, middle, distance) || !proxy_bvh_near(s->source, edge, distance))
        {
            return 0;
        }
    }

    return 1;
}

static float squared_distance(const float a[3], const float b[3])
{
    float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return x * x + y * y + z * z;
}

// `b` goes into `a`, moved to `p`. Returns how many triangles are gone.
static int collapse_edge(Simplifier* s, int a, int b, const float p[3], float error)
{
    int gone = 0;

    for (int c = s->first_corner[b]; c >= 0; c = s->next_corner[c])
    {
        int t = c / 3;

        if (s->removed[t])
        {
            continue;
        }

        s->indices[c] = (uint32_t)a;

        if (s->indices[t * 3] == s->indices[t * 3 + 1] || s->indices[t * 3 + 1] == s->indices[t * 3 + 2] || s->indices[t * 3 + 2] == s->indices[t * 3])
        {
            s->removed[t] = 1;
            gone++;
        }
    }

    if (s->last_corner[a] >= 0)
    {
        s->next_corner[s->last_corner[a]] = s->first_corner[b];
    }
    else
    {
        s->first_corner[a] = s->first_corner[b];
    }

    s->last_corner[a] = s->last_corner[b] >= 0 ? s->last_corner[b] : s->last_corner[a];
    s->first_corner[b] = s->last_corner[b] = -1;

    // Its list, without the removed triangles : it would only get longer.
    int previous = -1;

    for (int c = s->first_corner[a]; c >= 0; c = s->next_corner[c])
    {
        if (s->removed[c / 3])
        {
            continue;
        }

        if (previous < 0)
        {
            s->first_corner[a] = c;
        }
        else
        {
            s->next_corner[previous] = c;
        }

        previous = c;
    }

    if (previous < 0)
    {
        s->first_corner[a] = s->last_corner[a] = -1;
    }
    else
    {
        s->next_corner[previous] = -1;
        s->last_corner[a] = previous;
    }

    SDL_memcpy(s->positions[a], p, sizeof(float) * 3);
    s->errors[a] = error;
    quadric_add(&s->quadrics[a], &s->quadrics[b]);
    s->stamps[a]++;
    s->stamps[b]++;
    return gone;
}

static void push_edges_around(Simplifier* s, int vertex)
{
    s->mark++;

    for (int c = s->first_corner[vertex]; c >= 0; c = s->next_corner[c])
    {
        int t = c / 3;

        for (int k = 1; !s->removed[t] && k <= 2; k++)
        {
            int other = (int)s->indices[t * 3 + (c + k) % 3];

            if (s->marks[other] != s->mark)
            {
                s->marks[other] = s->mark;
                push_edge(s, vertex, other);
            }
        }
    }
}

// Edges with a triangle on one side only hold their place through planes of their own, upright on the surface.
static void add_border_quadrics(Simplifier* s)
{
    int corner_count = s->triangle_count * 3;
    int table_size = table_size_for(corner_count);
    int* table = SDL_malloc(sizeof(int) * (size_t)table_size);
    unsigned char* uses = SDL_calloc((size_t)SDL_max(1, corner_count), 1);
    SDL_memset(table, 0xFF, sizeof(int) * (size_t)table_size);

    for (int c = 0; c < corner_count; c++)
    {
        uint32_t a = s->indices[c];
        uint32_t b = s->indices[c - c % 3 + (c + 1) % 3];
        uint32_t low = SDL_min(a, b);
        uint32_t high = SDL_max(a, b);
        uint32_t slot = hash_bits(low, high, 0) & (uint32_t)(table_size - 1);

        while (table[slot] >= 0)
        {
            int other = table[slot];
            uint32_t oa = s->indices[other];
            uint32_t ob = s->indices[other - other % 3 + (other + 1) % 3];

            if (SDL_min(oa, ob) == low && SDL_max(oa, ob) == high)
            {
                break;
            }

            slot = (slot + 1) & (uint32_t)(table_size - 1);
        }

        if (table[slot] < 0)
        {
            table[slot] = c;
        }

        uses[table[slot]] = (unsigned char)SDL_min(uses[table[slot]] + 1, 2);
    }

    for (int c = 0; c < corner_count; c++)
    {
        if (uses[c] != 1)
        {
            continue;
        }

        int t = c / 3;
        int a = (int)s->indices[c];
        int b = (int)s->indices[t * 3 + (c + 1) % 3];
        float n[3];
        triangle_area(s->positions[s->indices[t * 3]], s->positions[s->indices[t * 3 + 1]], s->positions[s->indices[t * 3 + 2]], n);

        const float* pa = s->positions[a];
        const float* pb = s->positions[b];
        float e[3] = { pb[0] - pa[0], pb[1] - pa[1], pb[2] - pa[2] };
        float side[3] = { e[1] * n[2] - e[2] * n[1], e[2] * n[0] - e[0] * n[2], e[0] * n[1] - e[1] * n[0] };
        float length = SDL_sqrtf(side[0] * side[0] + side[1] * side[1] + side[2] * side[2]); // the edge's too : both are perpendicular

        if (length > 0.0f)
        {
            side[0] /= length;
            side[1] /= length;
            side[2] /= length;
            quadric_add_plane(&s->quadrics[a], side, pa, (double)length * length * BORDER_WEIGHT);
            quadric_add_plane(&s->quadrics[b], side, pa, (double)length * length * BORDER_WEIGHT);
        }
    }

    SDL_free(table);
    SDL_free(uses);
}

static float collapse_edges(ProxyGeometry* geometry, float max_error, int max_triangles, const ProxyBvh* source)
{
    Simplifier s;
    SDL_zero(s);
    s.vertex_count = geometry->vertex_count;
    s.triangle_count = geometry->index_count / 3;

    if (s.triangle_count == 0)
    {
        return 0.0f;
    }

    s.source = source;
    size_t vertices = (size_t)s.vertex_count;
    size_t corners = (size_t)geometry->index_count;
    s.positions = (float (*)[3])geometry->positions;
    s.indices = geometry->indices;
    s.quadrics = SDL_calloc(vertices, sizeof(Quadric));
    s.errors = SDL_calloc(vertices, sizeof(float));
    s.stamps = SDL_calloc(vertices, sizeof(uint32_t));
    s.first_corner = SDL_malloc(sizeof(int) * vertices);
    s.last_corner = SDL_malloc(sizeof(int) * vertices);
    s.next_corner = SDL_malloc(sizeof(int) * corners);
    s.removed = SDL_calloc((size_t)s.triangle_count, 1);
    s.marks = SDL_calloc(vertices, sizeof(int));
    SDL_memset(s.first_corner, 0xFF, sizeof(int) * vertices);
    SDL_memset(s.last_corner, 0xFF, sizeof(int) * vertices);

    for (int c = 0; c < geometry->index_count; c++)
    {
        int v = (int)s.indices[c];
        s.next_corner[c] = -1;

        if (s.last_corner[v] >= 0)
        {
            s.next_corner[s.last_corner[v]] = c;
        }
        else
        {
            s.first_corner[v] = c;
        }

        s.last_corner[v] = c;
    }

    for (int t = 0; t < s.triangle_count; t++)
    {
        const uint32_t* ix = &s.indices[t * 3];
        float normal[3];
        float area = triangle_area(s.positions[ix[0]], s.positions[ix[1]], s.positions[ix[2]], normal);

        for (int k = 0; k < 3; k++)
        {
            quadric_add_plane(&s.quadrics[ix[k]], normal, s.positions[ix[0]], (double)area);
        }
    }

    add_border_quadrics(&s);

    for (int v = 0; v < s.vertex_count; v++)
    {
        s.mark++;

        for (int c = s.first_corner[v]; c >= 0; c = s.next_corner[c])
        {
            for (int k = 1; k <= 2; k++)
            {
                int other = (int)s.indices[c - c % 3 + (c + k) % 3];

                if (other > v && s.marks[other] != s.mark)
                {
                    s.marks[other] = s.mark;
                    push_edge(&s, v, other);
                }
            }
        }
    }

    double limit = (double)max_error * max_error;
    double reached = 0.0;
    int left = s.triangle_count;

    while (s.heap_count > 0)
    {
        Collapse collapse = heap_pop(&s);

        if (collapse.stamp != s.stamps[collapse.a] + s.stamps[collapse.b] || s.first_corner[collapse.a] < 0 || s.first_corner[collapse.b] < 0)
        {
            continue;
        }

        double target[3];
        double error = best_position(&s, collapse.a, collapse.b, target);

        if (error > limit && (max_triangles <= 0 || left <= max_triangles))
        {
            // Those left cost as much, but for the share of their length in it.
            if (collapse.cost > limit * 1.1 + 1e-12)
            {
                break;
            }

            continue;
        }

        float p[3] = { (float)target[0], (float)target[1], (float)target[2] };

        if (!keeps_facing(&s, collapse.a, collapse.b, p) || !keeps_facing(&s, collapse.b, collapse.a, p))
        {
            continue;
        }

        float near = (float)SDL_sqrt(SDL_max(error, limit)) * 1.5f;

        if (source && error > limit * SAFE_ERROR * SAFE_ERROR &&
            SDL_max(squared_distance(p, s.positions[collapse.a]), squared_distance(p, s.positions[collapse.b])) > near * near &&
            (!stays_near(&s, collapse.a, collapse.b, p, near) || !stays_near(&s, collapse.b, collapse.a, p, near)))
        {
            continue;
        }

        left -= collapse_edge(&s, collapse.a, collapse.b, p, (float)SDL_sqrt(error));
        reached = SDL_max(reached, error);

        if (s.first_corner[collapse.a] >= 0)
        {
            push_edges_around(&s, collapse.a);
        }
    }

    int kept = 0;

    for (int t = 0; t < s.triangle_count; t++)
    {
        if (!s.removed[t])
        {
            SDL_memmove(&geometry->indices[kept * 3], &geometry->indices[t * 3], sizeof(uint32_t) * 3);
            kept++;
        }
    }

    geometry->index_count = kept * 3;
    SDL_free(s.quadrics);
    SDL_free(s.errors);
    SDL_free(s.stamps);
    SDL_free(s.first_corner);
    SDL_free(s.last_corner);
    SDL_free(s.next_corner);
    SDL_free(s.removed);
    SDL_free(s.marks);
    SDL_free(s.heap);
    compact(geometry, NULL);

    return (float)SDL_sqrt(reached);
}

float proxy_simplify(ProxyGeometry* geometry, const ProxySimplifySettings* settings)
{
    int* welded = settings->weld_distance > 0.0f ? weld_cells(geometry, settings->weld_distance) :
        proxy_weld(geometry->positions, 3, geometry->vertex_count);
    compact(geometry, welded);
    SDL_free(welded);

    if (settings->drop_size > 0.0f)
    {
        drop_small_pieces(geometry, settings->drop_size);
    }

    // A cell's vertices moved by half of it at most, on average much less.
    return collapse_edges(geometry, settings->max_error, settings->max_triangles, settings->source) + settings->weld_distance * 0.5f;
}

void proxy_geometry_free(ProxyGeometry* geometry)
{
    SDL_free(geometry->positions);
    SDL_free(geometry->indices);
    SDL_zerop(geometry);
}
