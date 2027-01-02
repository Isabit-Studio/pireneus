#include "proxy/proxy_unwrap.h"

#include <SDL3/SDL.h>

// How far a chart's triangles may turn from its first one (cosine) : 50 degrees. More would stretch the texels of those
// seen sideways too much, less makes more charts, and each costs texels around it.
#define CHART_MIN_COS 0.64f
#define ROTATION_STEPS 24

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

static void plane_axes(const float normal[3], float out_u[3], float out_v[3])
{
    float helper[3] = { 0.0f, 1.0f, 0.0f };

    if (SDL_fabsf(normal[1]) > 0.9f)
    {
        helper[0] = 1.0f;
        helper[1] = 0.0f;
    }

    cross(helper, normal, out_u);
    normalize(out_u);
    cross(normal, out_u, out_v);
}

typedef struct
{
    const ProxyGeometry* geometry;
    int triangle_count;
    float (*normals)[3];     // per triangle
    float* areas;
    int* next_around;        // per corner : the next one whose edge (to the following corner) has the same ends, in a loop
    int* triangle_charts;
    int* chart_triangles;    // those of the chart being made

    // To find overlaps : what the chart covers so far.
    unsigned char* covered;
    size_t covered_capacity;
} Unwrapper;

// Links the corners whose edges are the same.
static int* link_edges(const ProxyGeometry* geometry)
{
    int count = geometry->index_count;
    int table_size = 16;

    while (table_size < count * 2)
    {
        table_size *= 2;
    }

    int* table = SDL_malloc(sizeof(int) * (size_t)table_size);
    int* next = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, count));
    SDL_memset(table, 0xFF, sizeof(int) * (size_t)table_size);

    for (int c = 0; c < count; c++)
    {
        uint32_t a = geometry->indices[c];
        uint32_t b = geometry->indices[c - c % 3 + (c + 1) % 3];
        uint32_t low = SDL_min(a, b);
        uint32_t high = SDL_max(a, b);
        uint32_t hash = low * 73856093u ^ high * 19349663u;
        hash ^= hash >> 15;
        uint32_t slot = hash & (uint32_t)(table_size - 1);
        next[c] = c;

        while (table[slot] >= 0)
        {
            int other = table[slot];
            uint32_t oa = geometry->indices[other];
            uint32_t ob = geometry->indices[other - other % 3 + (other + 1) % 3];

            if (SDL_min(oa, ob) == low && SDL_max(oa, ob) == high)
            {
                next[c] = next[other];
                next[other] = c;
                break;
            }

            slot = (slot + 1) & (uint32_t)(table_size - 1);
        }

        if (table[slot] < 0)
        {
            table[slot] = c;
        }
    }

    SDL_free(table);
    return next;
}

// The triangles connected to `seed` that face about the same way, into chart_triangles. Returns how many.
static int grow_chart(Unwrapper* u, int seed, int chart)
{
    const float* axis = u->normals[seed];
    int head = 0;
    int tail = 0;
    u->chart_triangles[tail++] = seed;
    u->triangle_charts[seed] = chart;

    while (head < tail)
    {
        int t = u->chart_triangles[head++];

        for (int k = 0; k < 3; k++)
        {
            int corner = t * 3 + k;

            for (int c = u->next_around[corner]; c != corner; c = u->next_around[c])
            {
                int other = c / 3;

                if (u->triangle_charts[other] < 0 && (dot(u->normals[other], axis) >= CHART_MIN_COS || u->areas[other] == 0.0f))
                {
                    u->triangle_charts[other] = chart;
                    u->chart_triangles[tail++] = other;
                }
            }
        }
    }

    return tail;
}

// The plane a chart is best seen from : what its triangles face on average, unless one of them turns too far from it.
static void chart_plane(const Unwrapper* u, int count, ProxyChart* chart)
{
    float average[3] = { 0.0f, 0.0f, 0.0f };

    for (int i = 0; i < count; i++)
    {
        int t = u->chart_triangles[i];

        for (int axis = 0; axis < 3; axis++)
        {
            average[axis] += u->normals[t][axis] * u->areas[t];
        }
    }

    int usable = normalize(average) > 0.0f;

    for (int i = 0; usable && i < count; i++)
    {
        int t = u->chart_triangles[i];
        usable = u->areas[t] == 0.0f || dot(u->normals[t], average) > 0.35f;
    }

    SDL_memcpy(chart->normal, usable ? average : u->normals[u->chart_triangles[0]], sizeof(chart->normal));

    if (dot(chart->normal, chart->normal) < 0.5f)
    {
        chart->normal[0] = chart->normal[2] = 0.0f;
        chart->normal[1] = 1.0f;
    }

    plane_axes(chart->normal, chart->axis_u, chart->axis_v);
}

// Turns a chart in its plane so that its rectangle is the smallest.
static void chart_rectangle(const Unwrapper* u, int count, ProxyChart* chart)
{
    float u0[3], v0[3];
    float best = -1.0f;
    SDL_memcpy(u0, chart->axis_u, sizeof(u0));
    SDL_memcpy(v0, chart->axis_v, sizeof(v0));

    // Many vertices : some are enough to choose the angle.
    int step = SDL_max(1, count / 2000);

    for (int r = 0; r < ROTATION_STEPS; r++)
    {
        float angle = (float)r / ROTATION_STEPS * SDL_PI_F * 0.5f;
        float c = SDL_cosf(angle);
        float s = SDL_sinf(angle);
        float axes[2][3];
        float low[2] = { 1e30f, 1e30f };
        float high[2] = { -1e30f, -1e30f };

        for (int axis = 0; axis < 3; axis++)
        {
            axes[0][axis] = u0[axis] * c + v0[axis] * s;
            axes[1][axis] = v0[axis] * c - u0[axis] * s;
        }

        for (int i = 0; i < count; i += step)
        {
            for (int k = 0; k < 3; k++)
            {
                const float* p = &u->geometry->positions[(size_t)u->geometry->indices[u->chart_triangles[i] * 3 + k] * 3];

                for (int axis = 0; axis < 2; axis++)
                {
                    float d = dot(p, axes[axis]);
                    low[axis] = SDL_min(low[axis], d);
                    high[axis] = SDL_max(high[axis], d);
                }
            }
        }

        float area = (high[0] - low[0]) * (high[1] - low[1]) + (high[0] - low[0] + high[1] - low[1]) * 1e-3f;

        if (best < 0.0f || area < best * 0.999f)
        {
            best = area;
            SDL_memcpy(chart->axis_u, axes[0], sizeof(axes[0]));
            SDL_memcpy(chart->axis_v, axes[1], sizeof(axes[1]));
        }
    }

    float low[2] = { 1e30f, 1e30f };
    float high[2] = { -1e30f, -1e30f };

    for (int i = 0; i < count; i++)
    {
        for (int k = 0; k < 3; k++)
        {
            const float* p = &u->geometry->positions[(size_t)u->geometry->indices[u->chart_triangles[i] * 3 + k] * 3];
            float d[2] = { dot(p, chart->axis_u), dot(p, chart->axis_v) };

            for (int axis = 0; axis < 2; axis++)
            {
                low[axis] = SDL_min(low[axis], d[axis]);
                high[axis] = SDL_max(high[axis], d[axis]);
            }
        }
    }

    for (int axis = 0; axis < 2; axis++)
    {
        chart->min[axis] = low[axis];
        chart->size[axis] = high[axis] - low[axis];
    }
}

// Takes the triangles that cover others of their chart out of it (a surface that turns around and comes back over itself) :
// they'll make charts of their own. Returns how many are left.
static int split_overlaps(Unwrapper* u, int count, const ProxyChart* chart, float texel_size)
{
    if (count < 3)
    {
        return count;
    }

    // Coarser for large charts : an overlap worth a chart isn't a few texels wide.
    float scale = 1.0f / texel_size;
    float largest = SDL_max(chart->size[0], chart->size[1]) * scale;
    scale *= largest > 1024.0f ? 1024.0f / largest : 1.0f;

    int width = (int)(chart->size[0] * scale) + 1;
    int height = (int)(chart->size[1] * scale) + 1;
    size_t size = (size_t)width * (size_t)height;

    if (size > u->covered_capacity)
    {
        SDL_free(u->covered);
        u->covered = SDL_malloc(size);
        u->covered_capacity = size;
    }

    SDL_memset(u->covered, 0, size);
    int kept = 0;

    for (int i = 0; i < count; i++)
    {
        int t = u->chart_triangles[i];
        float p[3][2];

        for (int k = 0; k < 3; k++)
        {
            const float* position = &u->geometry->positions[(size_t)u->geometry->indices[t * 3 + k] * 3];
            p[k][0] = (dot(position, chart->axis_u) - chart->min[0]) * scale;
            p[k][1] = (dot(position, chart->axis_v) - chart->min[1]) * scale;
        }

        int x0 = SDL_max(0, (int)SDL_min(SDL_min(p[0][0], p[1][0]), p[2][0]));
        int x1 = SDL_min(width - 1, (int)SDL_max(SDL_max(p[0][0], p[1][0]), p[2][0]));
        int y0 = SDL_max(0, (int)SDL_min(SDL_min(p[0][1], p[1][1]), p[2][1]));
        int y1 = SDL_min(height - 1, (int)SDL_max(SDL_max(p[0][1], p[1][1]), p[2][1]));
        int hidden = 0;
        int own = 0;

        for (int pass = 0; pass < 2; pass++)
        {
            for (int y = y0; y <= y1; y++)
            {
                for (int x = x0; x <= x1; x++)
                {
                    // Not quite the texel's center : edges that go exactly through many of them are common.
                    float cx = (float)x + 0.5037f;
                    float cy = (float)y + 0.4959f;
                    float e0 = (p[1][0] - p[0][0]) * (cy - p[0][1]) - (p[1][1] - p[0][1]) * (cx - p[0][0]);
                    float e1 = (p[2][0] - p[1][0]) * (cy - p[1][1]) - (p[2][1] - p[1][1]) * (cx - p[1][0]);
                    float e2 = (p[0][0] - p[2][0]) * (cy - p[2][1]) - (p[0][1] - p[2][1]) * (cx - p[2][0]);

                    if ((e0 > 0.0f && e1 > 0.0f && e2 > 0.0f) || (e0 < 0.0f && e1 < 0.0f && e2 < 0.0f))
                    {
                        unsigned char* texel = &u->covered[(size_t)y * (size_t)width + (size_t)x];
                        own += pass == 0;
                        hidden += pass == 0 && *texel;
                        *texel = pass == 1 ? 1 : *texel;
                    }
                }
            }

            if (pass == 0 && hidden > 1 && hidden * 8 > own)
            {
                break;
            }
        }

        if (hidden > 1 && hidden * 8 > own)
        {
            u->triangle_charts[t] = -1;
        }
        else
        {
            u->chart_triangles[kept++] = t;
        }
    }

    return kept;
}

typedef struct
{
    float area;
    int triangle;
} Seed;

static int SDLCALL compare_seeds(const void* a, const void* b)
{
    float x = ((const Seed*)a)->area;
    float y = ((const Seed*)b)->area;
    return x < y ? 1 : x > y ? -1 : ((const Seed*)a)->triangle - ((const Seed*)b)->triangle;
}

void proxy_charts_create(const ProxyGeometry* geometry, float texel_size, ProxyCharts* out)
{
    Unwrapper u;
    SDL_zero(u);
    SDL_zerop(out);
    u.geometry = geometry;
    u.triangle_count = geometry->index_count / 3;

    size_t triangles = (size_t)SDL_max(1, u.triangle_count);
    u.normals = SDL_malloc(sizeof(float) * 3 * triangles);
    u.areas = SDL_malloc(sizeof(float) * triangles);
    u.triangle_charts = SDL_malloc(sizeof(int) * triangles);
    u.chart_triangles = SDL_malloc(sizeof(int) * triangles);
    u.next_around = link_edges(geometry);
    Seed* seeds = SDL_malloc(sizeof(Seed) * triangles);
    int capacity = 0;

    for (int t = 0; t < u.triangle_count; t++)
    {
        const float* a = &geometry->positions[(size_t)geometry->indices[t * 3] * 3];
        const float* b = &geometry->positions[(size_t)geometry->indices[t * 3 + 1] * 3];
        const float* c = &geometry->positions[(size_t)geometry->indices[t * 3 + 2] * 3];
        float e1[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
        float e2[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
        cross(e1, e2, u.normals[t]);
        u.areas[t] = normalize(u.normals[t]) * 0.5f;
        u.triangle_charts[t] = -1;
        seeds[t].area = u.areas[t];
        seeds[t].triangle = t;
    }

    // From the largest triangles : what's flat makes large charts first, its details join them.
    SDL_qsort(seeds, (size_t)u.triangle_count, sizeof(Seed), compare_seeds);

    for (int left = u.triangle_count; left > 0;)
    {
        for (int i = 0; i < u.triangle_count; i++)
        {
            if (u.triangle_charts[seeds[i].triangle] >= 0)
            {
                continue;
            }

            if (out->chart_count == capacity)
            {
                capacity = SDL_max(256, capacity * 2);
                out->charts = SDL_realloc(out->charts, sizeof(ProxyChart) * (size_t)capacity);
            }

            ProxyChart* chart = &out->charts[out->chart_count];
            int count = grow_chart(&u, seeds[i].triangle, out->chart_count);
            chart_plane(&u, count, chart);
            chart_rectangle(&u, count, chart);
            int kept = split_overlaps(&u, count, chart, texel_size);

            if (kept < count)
            {
                chart_rectangle(&u, kept, chart);
            }

            left -= kept;
            out->chart_count++;
        }
    }

    out->triangle_charts = u.triangle_charts;
    SDL_free(u.normals);
    SDL_free(u.areas);
    SDL_free(u.chart_triangles);
    SDL_free(u.next_around);
    SDL_free(u.covered);
    SDL_free(seeds);
}

void proxy_charts_free(ProxyCharts* charts)
{
    SDL_free(charts->charts);
    SDL_free(charts->triangle_charts);
    SDL_zerop(charts);
}

// --- Packing ----------------------------------------------------------------------------------------------------

typedef struct
{
    int x, y, width;
} Skyline;

static int SDLCALL compare_rects(const void* a, const void* b)
{
    const ProxyRect* x = *(const ProxyRect* const*)a;
    const ProxyRect* y = *(const ProxyRect* const*)b;
    return x->height != y->height ? y->height - x->height : x->width != y->width ? y->width - x->width : (x < y ? -1 : x > y);
}

// The highest point under a rectangle whose left side is at a segment's. -1 : it goes past the border.
static int skyline_height(const Skyline* line, int count, int index, int rect_width, int width)
{
    int x = line[index].x;
    int y = 0;

    if (x + rect_width > width)
    {
        return -1;
    }

    for (int left = rect_width; left > 0 && index < count; index++)
    {
        y = SDL_max(y, line[index].y);
        left -= line[index].width;
    }

    return y;
}

// The tallest first, each as low as it goes on the skyline of the ones before.
int proxy_pack(ProxyRect* rects, int count, int width, int height)
{
    const ProxyRect** sorted = SDL_malloc(sizeof(ProxyRect*) * (size_t)SDL_max(1, count));
    Skyline* line = SDL_malloc(sizeof(Skyline) * (size_t)(SDL_min(width, count * 2) + 4));
    int line_count = 1;
    int fits = 1;
    line[0].x = line[0].y = 0;
    line[0].width = width;

    for (int i = 0; i < count; i++)
    {
        sorted[i] = &rects[i];
    }

    SDL_qsort(sorted, (size_t)count, sizeof(ProxyRect*), compare_rects);

    for (int i = 0; fits && i < count; i++)
    {
        ProxyRect* rect = (ProxyRect*)sorted[i];
        int best = -1;
        int best_y = height;

        for (int s = 0; s < line_count; s++)
        {
            int y = skyline_height(line, line_count, s, rect->width, width);

            if (y >= 0 && y + rect->height <= height && y < best_y)
            {
                best = s;
                best_y = y;
            }
        }

        if (best < 0)
        {
            fits = 0;
            break;
        }

        rect->x = line[best].x;
        rect->y = best_y;

        // Its top is the new skyline there.
        int end = rect->x + rect->width;
        int last = best;

        while (last < line_count && line[last].x + line[last].width <= end)
        {
            last++;
        }

        int removed = last - best;

        if (last < line_count)
        {
            line[last].width -= SDL_max(0, end - line[last].x);
            line[last].x = SDL_max(line[last].x, end);
        }

        SDL_memmove(&line[best + 1], &line[best + removed], sizeof(Skyline) * (size_t)(line_count - best - removed));
        line_count += 1 - removed;
        line[best].x = rect->x;
        line[best].y = best_y + rect->height;
        line[best].width = rect->width;

        // Level with a neighbor : one segment.
        for (int s = SDL_max(0, best - 1); s + 1 < line_count && s <= best;)
        {
            if (line[s].y == line[s + 1].y)
            {
                line[s].width += line[s + 1].width;
                SDL_memmove(&line[s + 1], &line[s + 2], sizeof(Skyline) * (size_t)(line_count - s - 2));
                line_count--;
            }
            else
            {
                s++;
            }
        }
    }

    SDL_free(sorted);
    SDL_free(line);
    return fits;
}
