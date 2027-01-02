#include "detail/mesh_simplify.h"

#include <SDL3/SDL.h>

#define MIN_TRIANGLES 24       // fewer aren't worth a level
#define MIN_GAIN 0.75f         // a level has at most this share of the triangles of the one before
#define MAX_ERROR 0.1f         // of the surface's size : it no longer looks like it
#define MAX_PASSES 24          // per level
#define BORDER_WEIGHT 8.0f     // the plane that holds an open edge in place, next to a triangle's
#define SEAM_WEIGHT 1.0f
#define SHADING_WEIGHT 0.2f    // a normal turned by about 60 degrees over an edge, in lengths of that edge
#define MAX_RING 64            // triangles around a vertex ; where there are more, it stays

typedef struct
{
    float a00, a01, a02, a11, a12, a22;
    float b0, b1, b2;
    float c;
    float weight;
} Quadric;

typedef struct
{
    const MeshVertex* vertices;  // all of them
    const int* charts;
    int* wedges;                 // the surface's own vertices : theirs, of `vertices`
    int wedge_count;
    int* places;                 // per wedge : its place ; those at the same one share it
    int place_count;
    float* positions;            // per place
    Quadric* quadrics;
    uint8_t* is_fixed;
    float density;               // texture coordinates per meter ; 0 : none

    uint32_t* triangles;         // wedges
    int triangle_count;
    int* first_around;           // per place : into `around`
    int* around;                 // triangles

    int* best;                   // per place : the one it could go to ; -1 : none
    float* costs;
    float* added;                // what it adds to the quadric, besides the place it goes to
    int* order;
    uint8_t* is_touched;
    int* moved;                  // per wedge, by this pass
    int* merged;                 // per wedge, since the start : the one it's now
} Surface;

typedef struct
{
    uint32_t from[8];
    uint32_t to[8];
    uint8_t is_tied[8];          // by a triangle : the surface goes on from one to the other
    int count;                   // 0 : it can't be done
} WedgeMap;

// --- Quadrics -----------------------------------------------------------------------------------------

static void quadric_add(Quadric* q, const Quadric* other)
{
    float* to = &q->a00;
    const float* from = &other->a00;

    for (size_t i = 0; i < sizeof(Quadric) / sizeof(float); i++)
    {
        to[i] += from[i];
    }
}

static void quadric_add_plane(Quadric* q, const float n[3], float d, float weight, float counted)
{
    const Quadric plane = {
        n[0] * n[0] * weight, n[0] * n[1] * weight, n[0] * n[2] * weight, n[1] * n[1] * weight, n[1] * n[2] * weight, n[2] * n[2] * weight,
        n[0] * d * weight, n[1] * d * weight, n[2] * d * weight, d * d * weight, counted
    };

    quadric_add(q, &plane);
}

// The mean of the squared distances.
static float quadric_error(const Quadric* q, const float p[3])
{
    float x = q->a00 * p[0] + 2.0f * (q->a01 * p[1] + q->a02 * p[2] + q->b0);
    float y = q->a11 * p[1] + 2.0f * (q->a12 * p[2] + q->b1);
    float z = q->a22 * p[2] + 2.0f * q->b2;
    float error = x * p[0] + y * p[1] + z * p[2] + q->c;
    return q->weight > 0.0f ? SDL_fabsf(error) / q->weight : 0.0f;
}

static void subtract(const float a[3], const float b[3], float out[3])
{
    out[0] = a[0] - b[0];
    out[1] = a[1] - b[1];
    out[2] = a[2] - b[2];
}

static void cross(const float a[3], const float b[3], float out[3])
{
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

static float dot(const float a[3], const float b[3])
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static float length(const float a[3])
{
    return SDL_sqrtf(dot(a, a));
}

// Twice its area, along its normal.
static void triangle_normal(const float a[3], const float b[3], const float c[3], float out[3])
{
    float ab[3], ac[3];
    subtract(b, a, ab);
    subtract(c, a, ac);
    cross(ab, ac, out);
}

// --- The surface ----------------------------------------------------------------------------------------

static int place_of(const Surface* s, int triangle, int corner)
{
    return s->places[s->triangles[triangle * 3 + corner]];
}

static const float* position_of(const Surface* s, int place)
{
    return &s->positions[place * 3];
}

static uint32_t hash_position(const float* p)
{
    uint32_t bits[3];
    const float key[3] = { p[0] + 0.0f, p[1] + 0.0f, p[2] + 0.0f }; // -0 is 0
    SDL_memcpy(bits, key, sizeof(bits));
    uint32_t hash = bits[0] * 73856093u ^ bits[1] * 19349663u ^ bits[2] * 83492791u;
    return hash ^ hash >> 15;
}

// The surface's own vertices and places, from indices into all of them.
static int gather(Surface* s, const uint32_t* indices, int index_count)
{
    // A part of a large model only uses some of its vertices.
    uint32_t lowest = UINT32_MAX;
    uint32_t highest = 0;

    for (int i = 0; i < index_count; i++)
    {
        lowest = SDL_min(lowest, indices[i]);
        highest = SDL_max(highest, indices[i]);
    }

    size_t vertex_count = (size_t)(highest - lowest) + 1;
    int* local = SDL_malloc(sizeof(int) * vertex_count);
    int table_size = 64;

    while (table_size < index_count * 2)
    {
        table_size *= 2;
    }

    int* table = SDL_malloc(sizeof(int) * (size_t)table_size);

    if (!local || !table)
    {
        SDL_free(local);
        SDL_free(table);
        return 0;
    }

    SDL_memset(local, 0xFF, sizeof(int) * vertex_count);
    SDL_memset(table, 0xFF, sizeof(int) * (size_t)table_size);

    for (int i = 0; i < index_count; i++)
    {
        int vertex = (int)indices[i];
        int* wedge = &local[indices[i] - lowest];

        if (*wedge < 0)
        {
            const float* position = &s->vertices[vertex].x;
            uint32_t slot = hash_position(position) & (uint32_t)(table_size - 1);

            while (table[slot] >= 0 && (s->positions[table[slot] * 3] != position[0] || s->positions[table[slot] * 3 + 1] != position[1] ||
                s->positions[table[slot] * 3 + 2] != position[2]))
            {
                slot = (slot + 1) & (uint32_t)(table_size - 1);
            }

            if (table[slot] < 0)
            {
                table[slot] = s->place_count;
                SDL_memcpy(&s->positions[s->place_count++ * 3], position, sizeof(float) * 3);
            }

            s->places[s->wedge_count] = table[slot];
            s->wedges[s->wedge_count] = vertex;
            *wedge = s->wedge_count++;
        }

        s->triangles[i] = (uint32_t)*wedge;
    }

    s->triangle_count = index_count / 3;
    SDL_free(local);
    SDL_free(table);
    return 1;
}

static void drop_degenerate(Surface* s)
{
    int kept = 0;

    for (int t = 0; t < s->triangle_count; t++)
    {
        int a = place_of(s, t, 0);
        int b = place_of(s, t, 1);
        int c = place_of(s, t, 2);

        if (a != b && b != c && c != a)
        {
            SDL_memmove(&s->triangles[kept++ * 3], &s->triangles[t * 3], sizeof(uint32_t) * 3);
        }
    }

    s->triangle_count = kept;
}

static void find_around(Surface* s)
{
    SDL_memset(s->first_around, 0, sizeof(int) * (size_t)(s->place_count + 1));

    for (int i = 0; i < s->triangle_count * 3; i++)
    {
        s->first_around[s->places[s->triangles[i]] + 1]++;
    }

    for (int p = 0; p < s->place_count; p++)
    {
        s->first_around[p + 1] += s->first_around[p];
    }

    for (int t = 0; t < s->triangle_count; t++)
    {
        for (int c = 0; c < 3; c++)
        {
            s->around[s->first_around[place_of(s, t, c)]++] = t;
        }
    }

    for (int p = s->place_count; p > 0; p--)
    {
        s->first_around[p] = s->first_around[p - 1];
    }

    s->first_around[0] = 0;
}

static int has_place(const Surface* s, int triangle, int place)
{
    return place_of(s, triangle, 0) == place || place_of(s, triangle, 1) == place || place_of(s, triangle, 2) == place;
}

// Triangles on both sides of an edge ; `out_wedges` : those of the first's ends, then of the second's.
static int edge_triangles(const Surface* s, int a, int b, uint32_t out_wedges[4])
{
    int count = 0;

    for (int i = s->first_around[a]; i < s->first_around[a + 1]; i++)
    {
        int t = s->around[i];

        if (!has_place(s, t, b))
        {
            continue;
        }

        for (int c = 0; c < 3 && count < 2; c++)
        {
            int place = place_of(s, t, c);

            if (place == a || place == b)
            {
                out_wedges[count * 2 + (place == b)] = s->triangles[t * 3 + c];
            }
        }

        count++;
    }

    return count;
}

static void find_density(Surface* s)
{
    double area = 0.0;
    double covered = 0.0;

    for (int t = 0; t < s->triangle_count; t++)
    {
        const MeshVertex* v[3];
        float normal[3];

        for (int c = 0; c < 3; c++)
        {
            v[c] = &s->vertices[s->wedges[s->triangles[t * 3 + c]]];
        }

        triangle_normal(&v[0]->x, &v[1]->x, &v[2]->x, normal);
        area += length(normal);
        covered += SDL_fabsf((v[1]->u - v[0]->u) * (v[2]->v - v[0]->v) - (v[2]->u - v[0]->u) * (v[1]->v - v[0]->v));
    }

    s->density = area > 0.0 ? (float)SDL_sqrt(covered / area) : 0.0f;
}

static void measure(Surface* s, const uint8_t* is_locked)
{
    for (int t = 0; t < s->triangle_count; t++)
    {
        const float* p[3];
        float normal[3];

        for (int c = 0; c < 3; c++)
        {
            p[c] = position_of(s, place_of(s, t, c));
        }

        triangle_normal(p[0], p[1], p[2], normal);
        float area = length(normal);

        if (area <= 0.0f)
        {
            continue;
        }

        for (int c = 0; c < 3; c++)
        {
            normal[c] /= area;
        }

        for (int c = 0; c < 3; c++)
        {
            int a = place_of(s, t, c);
            int b = place_of(s, t, (c + 1) % 3);
            uint32_t wedges[4];
            int count = edge_triangles(s, a, b, wedges);
            int is_seam = count == 2 && (wedges[0] != wedges[2] || wedges[1] != wedges[3]);
            quadric_add_plane(&s->quadrics[a], normal, -dot(normal, p[0]), area, area);

            // More than two : whatever it is, it isn't a surface.
            if (count > 2)
            {
                s->is_fixed[a] = s->is_fixed[b] = 1;
            }

            if (count == 1 || is_seam)
            {
                float along[3], side[3];
                subtract(p[(c + 1) % 3], p[c], along);
                float edge = length(along);
                cross(along, normal, side);

                for (int axis = 0; axis < 3; axis++)
                {
                    side[axis] /= SDL_max(edge, 1e-20f);
                }

                float weight = edge * edge * (is_seam ? SEAM_WEIGHT : BORDER_WEIGHT);
                quadric_add_plane(&s->quadrics[a], side, -dot(side, p[c]), weight, 0.0f);
                quadric_add_plane(&s->quadrics[b], side, -dot(side, p[c]), weight, 0.0f);
            }
        }
    }

    for (int w = 0; is_locked && w < s->wedge_count; w++)
    {
        s->is_fixed[s->places[w]] |= is_locked[s->wedges[w]];
    }
}

// --- Collapses ------------------------------------------------------------------------------------------

// How far off a vertex's normal, color and texture coordinates are from what they should be, in meters. `edge` : how far
// it went.
static float difference(const Surface* s, const float* values, const float* expected, float edge)
{
    float shading = 0.0f;
    float slide = 0.0f;

    for (int k = 3; k < 12; k++) // normal, color, alpha, texture coordinates
    {
        float difference = values[k] - expected[k];

        if (k < 10)
        {
            shading += difference * difference;
        }
        else
        {
            slide += difference * difference;
        }
    }

    slide = s->density > 0.0f ? slide / (s->density * s->density) : 0.0f;
    return shading * SHADING_WEIGHT * SHADING_WEIGHT * edge * edge + slide * 0.25f;
}

// What the surface around a wedge would be like further on, if it went on as it is.
static MeshVertex extend(const Surface* s, uint32_t wedge, const float target[3])
{
    const MeshVertex* vertex = &s->vertices[s->wedges[wedge]];
    MeshVertex extended = *vertex;
    float largest = 0.0f;

    for (int i = s->first_around[s->places[wedge]]; i < s->first_around[s->places[wedge] + 1]; i++)
    {
        const uint32_t* triangle = &s->triangles[s->around[i] * 3];
        int corner = triangle[0] == wedge ? 0 : triangle[1] == wedge ? 1 : triangle[2] == wedge ? 2 : -1;

        if (corner < 0)
        {
            continue;
        }

        const MeshVertex* b = &s->vertices[s->wedges[triangle[(corner + 1) % 3]]];
        const MeshVertex* c = &s->vertices[s->wedges[triangle[(corner + 2) % 3]]];
        float ab[3], ac[3], at[3], normal[3], across[3];
        subtract(&b->x, &vertex->x, ab);
        subtract(&c->x, &vertex->x, ac);
        subtract(target, &vertex->x, at);
        cross(ab, ac, normal);
        float area = dot(normal, normal);

        if (area > largest)
        {
            // The target in the triangle's plane, along its two edges.
            largest = area;
            cross(at, ac, across);
            float along_b = dot(across, normal) / area;
            cross(ab, at, across);
            float along_c = dot(across, normal) / area;
            extended.u = vertex->u + (b->u - vertex->u) * along_b + (c->u - vertex->u) * along_c;
            extended.v = vertex->v + (b->v - vertex->v) * along_b + (c->v - vertex->v) * along_c;
        }
    }

    return extended;
}

// The wedge of a place that's the most like what another's would become there. UINT32_MAX : none is allowed.
static uint32_t find_alike(const Surface* s, uint32_t wedge, int to, float* out_error)
{
    const float* target = position_of(s, to);
    MeshVertex expected = extend(s, wedge, target);
    const MeshVertex* gone = &s->vertices[s->wedges[wedge]];
    uint32_t best = UINT32_MAX;
    float edge[3];
    subtract(target, &gone->x, edge);
    *out_error = 1e30f;

    for (int i = s->first_around[to]; i < s->first_around[to + 1]; i++)
    {
        for (int c = 0; c < 3; c++)
        {
            uint32_t other = s->triangles[s->around[i] * 3 + c];
            const MeshVertex* vertex = &s->vertices[s->wedges[other]];

            if (s->places[other] != to || other == best || (s->charts && s->charts[s->wedges[other]] != s->charts[s->wedges[wedge]]) ||
                (vertex->tw < 0.0f) != (gone->tw < 0.0f))
            {
                continue;
            }

            float error = difference(s, &vertex->x, &expected.x, length(edge));

            if (error < *out_error)
            {
                *out_error = error;
                best = other;
            }
        }
    }

    return best;
}

// Where each of a place's wedges would go, if it moved to another : the one that a triangle already ties it to, or else
// the one that's the most like it. Tied to two : a seam goes another way.
static WedgeMap map_wedges(const Surface* s, int from, int to)
{
    static const WedgeMap none;
    WedgeMap map;
    map.count = 0;

    for (int i = s->first_around[from]; i < s->first_around[from + 1]; i++)
    {
        const uint32_t* triangle = &s->triangles[s->around[i] * 3];
        uint32_t wedge = 0;
        uint32_t other = UINT32_MAX;

        for (int c = 0; c < 3; c++)
        {
            wedge = s->places[triangle[c]] == from ? triangle[c] : wedge;
            other = s->places[triangle[c]] == to ? triangle[c] : other;
        }

        int k = 0;

        while (k < map.count && map.from[k] != wedge)
        {
            k++;
        }

        if (k == map.count)
        {
            if (map.count == 8)
            {
                return none;
            }

            map.from[map.count] = wedge;
            map.to[map.count++] = other;
        }
        else if (map.to[k] == UINT32_MAX)
        {
            map.to[k] = other;
        }
        else if (other != UINT32_MAX && other != map.to[k])
        {
            return none;
        }
    }

    for (int k = 0; k < map.count; k++)
    {
        float error;
        map.is_tied[k] = map.to[k] != UINT32_MAX;
        map.to[k] = map.is_tied[k] ? map.to[k] : find_alike(s, map.from[k], to, &error);

        if (map.to[k] == UINT32_MAX)
        {
            return none;
        }
    }

    return map;
}

// Nothing turns over, and the surface remains one : the only places next to both ends are those of the triangles that go.
static int is_sound(const Surface* s, int from, int to)
{
    const float* target = position_of(s, to);
    int neighbors[MAX_RING * 2];
    int neighbor_count = 0;
    int going = 0;

    for (int i = s->first_around[from]; i < s->first_around[from + 1]; i++)
    {
        int t = s->around[i];
        const float* p[3];
        int is_going = has_place(s, t, to);
        going += is_going;

        for (int c = 0; c < 3; c++)
        {
            int place = place_of(s, t, c);
            int k = 0;
            p[c] = position_of(s, place);

            while (k < neighbor_count && neighbors[k] != place)
            {
                k++;
            }

            if (place != from && place != to && k == neighbor_count)
            {
                neighbors[neighbor_count++] = place;
            }
        }

        if (!is_going)
        {
            float before[3], after[3];
            triangle_normal(p[0], p[1], p[2], before);
            triangle_normal(place_of(s, t, 0) == from ? target : p[0], place_of(s, t, 1) == from ? target : p[1],
                place_of(s, t, 2) == from ? target : p[2], after);

            if (dot(before, after) <= 0.25f * length(before) * length(after))
            {
                return 0;
            }
        }
    }

    int shared = 0;

    for (int k = 0; k < neighbor_count; k++)
    {
        for (int i = s->first_around[to]; i < s->first_around[to + 1]; i++)
        {
            if (has_place(s, s->around[i], neighbors[k]))
            {
                shared++;
                break;
            }
        }
    }

    return shared == going;
}

// How far off the rest of a vertex is once it's gone, in meters : from what the edges around it make of its place. It's
// between its neighbors : along the edge it goes by, and the one that's the most opposite.
static float attribute_error(const Surface* s, uint32_t wedge, uint32_t to)
{
    const float* place = position_of(s, s->places[wedge]);
    const MeshVertex* gone = &s->vertices[s->wedges[wedge]];
    const MeshVertex* target = &s->vertices[s->wedges[to]];
    const MeshVertex* opposite = NULL;
    float toward[3];
    float most = 0.0f;
    subtract(&target->x, place, toward);
    float edge = length(toward);

    for (int i = s->first_around[s->places[wedge]]; i < s->first_around[s->places[wedge] + 1]; i++)
    {
        const uint32_t* triangle = &s->triangles[s->around[i] * 3];

        if (triangle[0] != wedge && triangle[1] != wedge && triangle[2] != wedge)
        {
            continue;
        }

        for (int c = 0; c < 3; c++)
        {
            const MeshVertex* other = &s->vertices[s->wedges[triangle[c]]];
            float away[3];
            subtract(&other->x, place, away);
            float distance = length(away);
            float cosine = distance > 0.0f ? -dot(away, toward) / (distance * SDL_max(edge, 1e-20f)) : 0.0f;

            if (triangle[c] != wedge && cosine > most)
            {
                most = cosine;
                opposite = other;
            }
        }
    }

    // On the line between the two ; with none opposite, the target's own.
    float from_target = 0.0f;

    if (opposite)
    {
        float away[3];
        subtract(&opposite->x, place, away);
        from_target = edge / SDL_max(edge + length(away), 1e-20f);
    }

    const float* first = &target->x;
    const float* second = opposite ? &opposite->x : first;
    float expected[12];

    for (int k = 3; k < 12; k++)
    {
        expected[k] = first[k] + (second[k] - first[k]) * from_target;
    }

    return difference(s, &gone->x, expected, edge);
}

static void find_best(Surface* s, int place)
{
    int first = s->first_around[place];
    int end = s->first_around[place + 1];
    s->best[place] = -1;
    s->costs[place] = 1e30f;

    if (s->is_fixed[place] || first == end || end - first > MAX_RING)
    {
        return;
    }

    // An open edge's ends only go along it.
    int is_border = 0;

    for (int i = first; i < end && !is_border; i++)
    {
        for (int c = 0; c < 3; c++)
        {
            uint32_t wedges[4];
            int other = place_of(s, s->around[i], c);
            is_border |= other != place && edge_triangles(s, place, other, wedges) == 1;
        }
    }

    for (int i = first; i < end; i++)
    {
        for (int c = 0; c < 3; c++)
        {
            int other = place_of(s, s->around[i], c);
            uint32_t wedges[4];

            if (other == place)
            {
                continue;
            }

            float cost = quadric_error(&s->quadrics[place], position_of(s, other));

            if (cost >= s->costs[place] || (is_border && edge_triangles(s, place, other, wedges) != 1))
            {
                continue;
            }

            WedgeMap map = map_wedges(s, place, other);
            float attributes = 0.0f;

            for (int k = 0; k < map.count; k++)
            {
                float error;

                if (map.is_tied[k])
                {
                    error = attribute_error(s, map.from[k], map.to[k]);
                }
                else
                {
                    find_alike(s, map.from[k], other, &error);
                }

                attributes = SDL_max(attributes, error);
            }

            if (map.count > 0 && cost + attributes < s->costs[place] && is_sound(s, place, other))
            {
                s->best[place] = other;
                s->costs[place] = cost + attributes;
                s->added[place] = attributes;
            }
        }
    }
}

static int SDLCALL compare_costs(void* context, const void* a, const void* b)
{
    const float* costs = context;
    float x = costs[*(const int*)a];
    float y = costs[*(const int*)b];
    return x < y ? -1 : x > y ? 1 : *(const int*)a - *(const int*)b;
}

// Collapses what costs the least, each away from the others, down to about `target` triangles. Returns how many it did.
static int collapse(Surface* s, int target, float max_cost)
{
    int count = 0;
    int done = 0;
    int excess = s->triangle_count - target;
    find_around(s);

    for (int p = 0; p < s->place_count; p++)
    {
        find_best(s, p);

        if (s->best[p] >= 0 && s->costs[p] <= max_cost)
        {
            s->order[count++] = p;
        }
    }

    if (count == 0)
    {
        return 0;
    }

    SDL_qsort_r(s->order, (size_t)count, sizeof(int), compare_costs, s->costs);
    SDL_memset(s->is_touched, 0, (size_t)s->place_count);

    for (int w = 0; w < s->wedge_count; w++)
    {
        s->moved[w] = w;
    }

    // What costs much more than what will do is left for the next pass, which may find better.
    float limit = s->costs[s->order[SDL_min(count - 1, excess / 2)]] * 1.5f;

    for (int i = 0; i < count && excess > 0 && (s->costs[s->order[i]] <= limit || done == 0); i++)
    {
        int place = s->order[i];
        int to = s->best[place];
        int is_free = !s->is_touched[place] && !s->is_touched[to];

        for (int k = s->first_around[place]; is_free && k < s->first_around[place + 1]; k++)
        {
            for (int c = 0; c < 3; c++)
            {
                is_free &= !s->is_touched[place_of(s, s->around[k], c)];
            }
        }

        if (!is_free)
        {
            continue;
        }

        WedgeMap map = map_wedges(s, place, to);

        for (int k = 0; k < map.count; k++)
        {
            s->moved[map.from[k]] = (int)map.to[k];
        }

        for (int k = s->first_around[place]; k < s->first_around[place + 1]; k++)
        {
            excess -= has_place(s, s->around[k], to);

            for (int c = 0; c < 3; c++)
            {
                s->is_touched[place_of(s, s->around[k], c)] = 1;
            }
        }

        s->quadrics[place].c += s->added[place] * s->quadrics[place].weight;
        quadric_add(&s->quadrics[to], &s->quadrics[place]);
        done++;
    }

    for (int i = 0; i < s->triangle_count * 3; i++)
    {
        s->triangles[i] = (uint32_t)s->moved[s->triangles[i]];
    }

    for (int w = 0; w < s->wedge_count; w++)
    {
        s->merged[w] = s->moved[s->merged[w]];
    }

    drop_degenerate(s);
    return done;
}

// --- How good it is -------------------------------------------------------------------------------------

static int SDLCALL compare_floats(const void* a, const void* b)
{
    float x = *(const float*)a;
    float y = *(const float*)b;
    return x < y ? -1 : x > y;
}

// The closest point of a triangle : how much of each corner it is.
static float closest_point(const float p[3], const float a[3], const float b[3], const float c[3], float out_weights[3])
{
    float ab[3], ac[3], ap[3], bp[3], cp[3], from[3];
    subtract(b, a, ab);
    subtract(c, a, ac);
    subtract(p, a, ap);
    subtract(p, b, bp);
    subtract(p, c, cp);
    float d1 = dot(ab, ap), d2 = dot(ac, ap), d3 = dot(ab, bp), d4 = dot(ac, bp), d5 = dot(ab, cp), d6 = dot(ac, cp);
    float va = d3 * d6 - d5 * d4, vb = d5 * d2 - d1 * d6, vc = d1 * d4 - d3 * d2;
    float y = 0.0f;
    float z = 0.0f;

    if (d1 <= 0.0f && d2 <= 0.0f)
    {
    }
    else if (d3 >= 0.0f && d4 <= d3)
    {
        y = 1.0f;
    }
    else if (d6 >= 0.0f && d5 <= d6)
    {
        z = 1.0f;
    }
    else if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f)
    {
        y = d1 / SDL_max(d1 - d3, 1e-30f);
    }
    else if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f)
    {
        z = d2 / SDL_max(d2 - d6, 1e-30f);
    }
    else if (va <= 0.0f && d4 - d3 >= 0.0f && d5 - d6 >= 0.0f)
    {
        z = (d4 - d3) / SDL_max((d4 - d3) + (d5 - d6), 1e-30f);
        y = 1.0f - z;
    }
    else
    {
        float sum = SDL_max(va + vb + vc, 1e-30f);
        y = vb / sum;
        z = vc / sum;
    }

    out_weights[0] = 1.0f - y - z;
    out_weights[1] = y;
    out_weights[2] = z;

    for (int axis = 0; axis < 3; axis++)
    {
        from[axis] = p[axis] - (a[axis] + ab[axis] * y + ac[axis] * z);
    }

    return length(from);
}

// From each vertex that's gone to the surface now : to what's around the one it was merged into, on its side of the seams.
static float measure_error(Surface* s, float size)
{
    float* errors = SDL_malloc(sizeof(float) * (size_t)SDL_max(1, s->wedge_count));
    float furthest = 0.0f;
    int count = 0;
    find_around(s);

    for (int w = 0; errors && w < s->wedge_count; w++)
    {
        const MeshVertex* vertex = &s->vertices[s->wedges[w]];
        uint32_t merged = (uint32_t)s->merged[w];
        int place = s->places[merged];
        float closest = 1e30f;
        float error = 0.0f;

        if (merged == (uint32_t)w)
        {
            continue;
        }

        for (int i = s->first_around[place]; i < s->first_around[place + 1]; i++)
        {
            const uint32_t* triangle = &s->triangles[s->around[i] * 3];
            const MeshVertex* corners[3];
            float weights[3], expected[12];

            if (triangle[0] != merged && triangle[1] != merged && triangle[2] != merged)
            {
                continue;
            }

            for (int c = 0; c < 3; c++)
            {
                corners[c] = &s->vertices[s->wedges[triangle[c]]];
            }

            float distance = closest_point(&vertex->x, &corners[0]->x, &corners[1]->x, &corners[2]->x, weights);

            if (distance < closest)
            {
                float normal[3];
                triangle_normal(&corners[0]->x, &corners[1]->x, &corners[2]->x, normal);

                for (int k = 3; k < 12; k++)
                {
                    expected[k] = (&corners[0]->x)[k] * weights[0] + (&corners[1]->x)[k] * weights[1] + (&corners[2]->x)[k] * weights[2];
                }

                closest = distance;
                error = SDL_sqrtf(difference(s, &vertex->x, expected, SDL_sqrtf(length(normal) * 0.5f)));
            }
        }

        // Nothing is left of that side.
        if (closest >= 1e30f)
        {
            float away[3];
            subtract(&vertex->x, position_of(s, place), away);
            closest = length(away);
        }

        furthest = SDL_max(furthest, closest);
        errors[count++] = error;
    }

    // A few may be wrong in their color : it isn't the shape.
    if (count > 0)
    {
        SDL_qsort(errors, (size_t)count, sizeof(float), compare_floats);
        furthest = SDL_max(furthest, errors[(int)((float)(count - 1) * 0.95f)]);
    }

    furthest = errors ? furthest : size;
    SDL_free(errors);
    return furthest;
}

// --------------------------------------------------------------------------------------------------------

static int keep_level(const Surface* s, float error, SimplifiedLevel* out_level)
{
    out_level->index_count = s->triangle_count * 3;
    out_level->error = error;
    out_level->indices = SDL_malloc(sizeof(uint32_t) * (size_t)SDL_max(1, out_level->index_count));

    for (int i = 0; out_level->indices && i < out_level->index_count; i++)
    {
        out_level->indices[i] = (uint32_t)s->wedges[s->triangles[i]];
    }

    return out_level->indices != NULL;
}

static float surface_size(const Surface* s)
{
    float low[3] = { 1e30f, 1e30f, 1e30f };
    float high[3] = { -1e30f, -1e30f, -1e30f };

    for (int p = 0; p < s->place_count; p++)
    {
        for (int axis = 0; axis < 3; axis++)
        {
            low[axis] = SDL_min(low[axis], s->positions[p * 3 + axis]);
            high[axis] = SDL_max(high[axis], s->positions[p * 3 + axis]);
        }
    }

    float size[3];
    subtract(high, low, size);
    return s->place_count > 0 ? length(size) : 0.0f;
}

int mesh_simplify(const MeshVertex* vertices, const uint32_t* indices, int index_count, const uint8_t* is_locked, const int* charts,
    SimplifiedLevel* out_levels, int max_levels)
{
    Surface s;
    int level_count = 1;
    size_t corners = (size_t)SDL_max(3, index_count);

    out_levels[0].indices = SDL_malloc(sizeof(uint32_t) * corners);
    out_levels[0].index_count = out_levels[0].indices ? index_count : 0;
    out_levels[0].error = 0.0f;

    if (!out_levels[0].indices)
    {
        return 0;
    }

    SDL_memcpy(out_levels[0].indices, indices, sizeof(uint32_t) * (size_t)index_count);

    if (index_count / 3 < MIN_TRIANGLES * 2)
    {
        return 1;
    }

    SDL_zero(s);
    s.vertices = vertices;
    s.charts = charts;
    s.wedges = SDL_malloc(sizeof(int) * corners);
    s.places = SDL_malloc(sizeof(int) * corners);
    s.positions = SDL_malloc(sizeof(float) * 3 * corners);
    s.triangles = SDL_malloc(sizeof(uint32_t) * corners);
    s.around = SDL_malloc(sizeof(int) * corners);
    int is_ready = s.wedges && s.places && s.positions && s.triangles && s.around && gather(&s, indices, index_count);

    if (is_ready)
    {
        size_t places = (size_t)SDL_max(1, s.place_count);
        s.quadrics = SDL_calloc(places, sizeof(Quadric));
        s.is_fixed = SDL_calloc(places, 1);
        s.is_touched = SDL_calloc(places, 1);
        s.first_around = SDL_malloc(sizeof(int) * (places + 1));
        s.best = SDL_malloc(sizeof(int) * places);
        s.costs = SDL_malloc(sizeof(float) * places);
        s.added = SDL_malloc(sizeof(float) * places);
        s.order = SDL_malloc(sizeof(int) * places);
        s.moved = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, s.wedge_count));
        s.merged = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, s.wedge_count));
        is_ready = s.quadrics && s.is_fixed && s.is_touched && s.first_around && s.best && s.costs && s.added && s.order && s.moved && s.merged;

        for (int w = 0; is_ready && w < s.wedge_count; w++)
        {
            s.merged[w] = w;
        }
    }

    if (is_ready)
    {
        drop_degenerate(&s);
        find_density(&s);
        find_around(&s);
        measure(&s, is_locked);

        float size = surface_size(&s);
        float max_cost = size * MAX_ERROR * size * MAX_ERROR;

        while (level_count < max_levels)
        {
            int before = out_levels[level_count - 1].index_count / 3;
            int target = before / 2;

            for (int pass = 0; pass < MAX_PASSES && s.triangle_count > target; pass++)
            {
                if (!collapse(&s, target, max_cost))
                {
                    break;
                }
            }

            if (target < MIN_TRIANGLES || (float)s.triangle_count > (float)before * MIN_GAIN || s.triangle_count == 0)
            {
                break;
            }

            // Each at least as far as the one before : levels are chosen by that.
            float error = SDL_max(measure_error(&s, size), out_levels[level_count - 1].error);

            if (error > size * MAX_ERROR || !keep_level(&s, error, &out_levels[level_count]))
            {
                break;
            }

            level_count++;
        }
    }

    SDL_free(s.wedges);
    SDL_free(s.places);
    SDL_free(s.positions);
    SDL_free(s.triangles);
    SDL_free(s.around);
    SDL_free(s.quadrics);
    SDL_free(s.is_fixed);
    SDL_free(s.is_touched);
    SDL_free(s.first_around);
    SDL_free(s.best);
    SDL_free(s.costs);
    SDL_free(s.added);
    SDL_free(s.order);
    SDL_free(s.moved);
    SDL_free(s.merged);
    return level_count;
}
