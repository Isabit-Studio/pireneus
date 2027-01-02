// The lightmaps of what's there thousands of times (BakeCrowd) : vegetation.
//
// A crowd's mesh is unwrapped once, and its charts packed into a rectangle. Each of its places then has one of those, in
// pages that only hold them, after the meshes'. Their texels are gathered and finished as any other (bake.c), a page after
// the other : a forest has far too many to hold them all at once. All that changes from a place to the next is where its
// charts are in the world.

#include "bake/bake_internal.h"

#include <stdio.h>
#include <stdlib.h>

#include "renderer/render3d/half_float.h"

#define COARSER 0.85f         // how much less dense they get at each try, until they fit
#define MIN_DENSITY 0.05f     // texels per meter : not worth it
#define WIDTHS 8              // tried for a rectangle

typedef struct
{
    int has_lightmaps;
    Chart* charts;            // in CrowdLayouts::charts
    int chart_count;
    float scale;              // its places', on average
    int width, height;        // of its rectangles, in texels
    int first_texel;          // in CrowdLayouts::job
    int texel_count;
    int first_surface;        // the same for its SurfaceCharts
    int surface_count;
} Layout;

typedef struct
{
    int crowd;
    int place;
    int first_texel;          // in its page
} Tile;

typedef struct CrowdLayouts
{
    BakeJob job;              // only for add_texels() : the crowds' meshes, each in its own space
    BakeMesh* meshes;
    Chart* charts;
    int chart_count;
    Layout* layouts;          // per crowd
    Tile* tiles;              // page after page
    int tile_count;
    int* page_tiles;          // per page, its first tile ; one more, the end
    int first_page;
    int page_count;
    float* openness;          // per texel of `job` : how much of it can be seen from around its plant
    const Tile* lit;          // those of the page that's being filled
    int lit_count;
} CrowdLayouts;

// --- Their rectangles -------------------------------------------------------------------------------------

// The narrowest shelves that take the least room, of a few widths. 0 if it doesn't fit in a page.
static int pack_rectangle(Layout* layout, Chart** order, float density, int page)
{
    int widest = 1;
    double area = 0.0;
    int best_width = 0;
    int best_height = 0;

    for (int c = 0; c < layout->chart_count; c++)
    {
        chart_size(&layout->charts[c], density * layout->scale, page);
        order[c] = &layout->charts[c];
        widest = SDL_max(widest, order[c]->width);
        area += (double)order[c]->width * order[c]->height;
    }

    qsort(order, (size_t)layout->chart_count, sizeof(Chart*), compare_charts);

    for (int i = 0; i <= WIDTHS; i++)
    {
        // The last time, as it was best.
        int width = i < WIDTHS ? SDL_clamp((int)(SDL_sqrt(area) * (0.8 + 0.15 * i)) + 1, widest, page) : best_width;
        Shelf shelf = { 0, 0, 0, 0 };

        if (width == 0 || !pack_charts(order, layout->chart_count, width, &shelf))
        {
            continue; // as high as wide, at most
        }

        int height = shelf.y + shelf.height;

        if (best_width == 0 || (long long)width * height < (long long)best_width * best_height)
        {
            best_width = width;
            best_height = height;
        }
    }

    layout->width = best_width;
    layout->height = best_height;
    return best_width > 0;
}

static float mean_scale(const BakeCrowd* crowd)
{
    double sum = 0.0;

    for (int i = 0; i < crowd->count; i++)
    {
        const float* m = crowd->places[i];
        sum += SDL_sqrt(((double)m[0] * m[0] + (double)m[1] * m[1] + (double)m[2] * m[2] + (double)m[4] * m[4] + (double)m[5] * m[5] + (double)m[6] * m[6] +
            (double)m[8] * m[8] + (double)m[9] * m[9] + (double)m[10] * m[10]) / 3.0);
    }

    return (float)(sum / SDL_max(1, crowd->count));
}

// All of them as dense as the settings say, or as what they may take lets them be. What takes the most is left to the
// probes, when that's not enough.
static void size_rectangles(BakeJob* job, CrowdLayouts* layouts)
{
    const BakeSettings* settings = &job->scene.settings;
    int page = job->result->page_size;
    double page_area = (double)page * (double)page;
    double room = SDL_min((double)settings->crowd_memory * 1048576.0 / 8.0, (double)(MAX_PAGES - job->result->page_count) * page_area * 0.9);
    float density = settings->texels_per_meter;
    Chart** order = SDL_malloc(sizeof(Chart*) * (size_t)SDL_max(1, layouts->chart_count));

    while (!SDL_GetAtomicInt(&job->cancel))
    {
        double total = 0.0;
        double most = 0.0;
        int largest = -1;
        int fit = 1;

        for (int c = 0; c < job->crowd_count; c++)
        {
            Layout* layout = &layouts->layouts[c];

            if (!layout->has_lightmaps)
            {
                continue;
            }

            int packed = pack_rectangle(layout, order, density, page);
            double taken = packed ? (double)layout->width * layout->height * job->crowds[c].count : page_area * job->crowds[c].count;
            fit &= packed;
            total += taken;

            if (largest < 0 || taken > most)
            {
                most = taken;
                largest = c;
            }
        }

        if (largest < 0 || (fit && total <= room))
        {
            break;
        }

        density *= COARSER;

        if (density < MIN_DENSITY)
        {
            printf("No room for the lightmaps of %d plants of the same type : the probes light them. Give vegetation more memory.\n",
                job->crowds[largest].count);
            layouts->layouts[largest].has_lightmaps = 0;
            density = settings->texels_per_meter;
        }
    }

    SDL_free(order);
}

static int SDLCALL compare_layouts(void* user_data, const void* a, const void* b)
{
    const Layout* layouts = user_data;
    const Layout* x = &layouts[*(const int*)a];
    const Layout* y = &layouts[*(const int*)b];
    return y->height != x->height ? y->height - x->height : *(const int*)a - *(const int*)b;
}

// Where each of them goes : on shelves, the tallest first.
static void place_rectangles(BakeJob* job, CrowdLayouts* layouts)
{
    BakeResult* result = job->result;
    int page_size = result->page_size;
    int* order = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, job->crowd_count));
    size_t total = 0;
    int count = 0;

    for (int c = 0; c < job->crowd_count; c++)
    {
        if (layouts->layouts[c].has_lightmaps)
        {
            order[count++] = c;
            total += (size_t)job->crowds[c].count;
        }
    }

    SDL_qsort_r(order, (size_t)count, sizeof(int), compare_layouts, layouts->layouts);
    layouts->tiles = SDL_malloc(sizeof(Tile) * SDL_max((size_t)1, total));
    layouts->page_tiles = SDL_calloc(MAX_PAGES + 1, sizeof(int));
    layouts->first_page = result->page_count;
    Shelf shelf = { result->page_count, 0, 0, 0 };

    for (int i = 0; i < count; i++)
    {
        int c = order[i];
        const Layout* layout = &layouts->layouts[c];
        BakeCrowdLight* lights = SDL_malloc(sizeof(BakeCrowdLight) * (size_t)SDL_max(1, job->crowds[c].count));
        SDL_memset(lights, 0, sizeof(BakeCrowdLight) * (size_t)job->crowds[c].count);
        result->crowds[c].lights = lights;

        for (int p = 0; p < job->crowds[c].count; p++)
        {
            if (shelf.x + layout->width > page_size)
            {
                shelf.x = 0;
                shelf.y += shelf.height;
                shelf.height = 0;
            }

            if (shelf.y + layout->height > page_size && shelf.page < MAX_PAGES)
            {
                shelf = (Shelf){ shelf.page + 1, 0, 0, 0 };
                layouts->page_tiles[shelf.page - layouts->first_page] = layouts->tile_count;
            }

            if (shelf.page >= MAX_PAGES)
            {
                lights[p].page = BAKE_NO_PAGE;
                continue;
            }

            lights[p].page = (uint16_t)shelf.page;
            lights[p].x = (uint16_t)shelf.x;
            lights[p].y = (uint16_t)shelf.y;
            shelf.x += layout->width;
            shelf.height = SDL_max(shelf.height, layout->height);
            layouts->tiles[layouts->tile_count++] = (Tile){ c, p, 0 };
        }
    }

    SDL_free(order);

    if (layouts->tile_count > 0)
    {
        layouts->page_count = SDL_min(shelf.page, MAX_PAGES - 1) - layouts->first_page + 1;
        layouts->page_tiles[layouts->page_count] = layouts->tile_count;
    }
}

// An UV per vertex, from a rectangle's corner.
static void write_vertices(BakeCrowdLightmaps* out, const BakeMesh* mesh, const Layout* layout)
{
    float* uvs = SDL_calloc((size_t)SDL_max(1, mesh->vertex_count) * 2, sizeof(float));
    uint16_t* rects = SDL_calloc((size_t)SDL_max(1, mesh->vertex_count) * 4, sizeof(uint16_t));

    for (int c = 0; c < layout->chart_count; c++)
    {
        const Chart* chart = &layout->charts[c];

        for (int t = 0; t < chart->triangle_count * 3; t++)
        {
            uint32_t vertex = mesh->indices[chart->triangles[t / 3] + t % 3];
            chart_vertex(chart, mesh, vertex, &uvs[vertex * 2], &rects[vertex * 4]);
        }
    }

    out->uvs = uvs;
    out->rects = rects;
}

static int SDLCALL compare_groups(const void* a, const void* b)
{
    uint32_t x = ((const BakeCrowdGroup*)a)->key;
    uint32_t y = ((const BakeCrowdGroup*)b)->key;
    return x < y ? -1 : x > y;
}

static void list_groups(BakeJob* job)
{
    BakeResult* result = job->result;
    int count = 0;

    for (int c = 0; c < job->crowd_count; c++)
    {
        count += job->crowds[c].group_count;
    }

    result->crowds = SDL_calloc((size_t)SDL_max(1, job->crowd_count), sizeof(BakeCrowdLightmaps));
    result->crowd_count = job->crowd_count;
    result->crowd_groups = SDL_malloc(sizeof(BakeCrowdGroup) * (size_t)SDL_max(1, count));

    for (int c = 0; c < job->crowd_count; c++)
    {
        result->crowds[c].key = job->crowds[c].mesh.key;
        result->crowds[c].vertex_count = job->crowds[c].mesh.vertex_count;
        result->crowds[c].count = job->crowds[c].count;

        for (int g = 0; g < job->crowds[c].group_count; g++)
        {
            BakeCrowdGroup* group = &result->crowd_groups[result->crowd_group_count++];
            *group = job->crowds[c].groups[g];
            group->crowd = c;
        }
    }

    SDL_qsort(result->crowd_groups, (size_t)count, sizeof(BakeCrowdGroup), compare_groups);
}

static void measure_openness(void* context, int index, Random* random)
{
    const BakeJob* job = context;
    CrowdLayouts* layouts = job->crowd_layouts;
    const Texel* texel = &layouts->job.texels[index];
    int crowd = layouts->charts[0].mesh;

    for (int c = 0; c < job->crowd_count; c++)
    {
        const Layout* layout = &layouts->layouts[c];

        if (layout->has_lightmaps && index >= layout->first_texel && index < layout->first_texel + layout->texel_count)
        {
            crowd = c;
        }
    }

    V3 position = v3(texel->position[0], texel->position[1], texel->position[2]);
    layouts->openness[index] = crowd_openness(job, crowd, position, normalize(v3(texel->normal[0], texel->normal[1], texel->normal[2])), random);
}

int place_crowds(BakeJob* job)
{
    BakeResult* result = job->result;
    const BakeSettings* settings = &job->scene.settings;
    list_groups(job);

    if (job->crowd_count == 0 || !settings->lightmaps || settings->crowd_memory <= 0)
    {
        return !SDL_GetAtomicInt(&job->cancel);
    }

    CrowdLayouts* layouts = SDL_calloc(1, sizeof(CrowdLayouts));
    job->crowd_layouts = layouts;
    layouts->layouts = SDL_calloc((size_t)job->crowd_count, sizeof(Layout));
    layouts->meshes = SDL_calloc((size_t)job->crowd_count, sizeof(BakeMesh));

    for (int c = 0; c < job->crowd_count; c++)
    {
        layouts->meshes[c] = job->crowds[c].mesh;
    }

    layouts->charts = gather_charts(layouts->meshes, job->crowd_count, &layouts->chart_count);

    for (int i = 0; i < layouts->chart_count; i++)
    {
        Layout* layout = &layouts->layouts[layouts->charts[i].mesh];
        layout->charts = layout->chart_count++ == 0 ? &layouts->charts[i] : layout->charts;
    }

    for (int c = 0; c < job->crowd_count; c++)
    {
        layouts->layouts[c].has_lightmaps = job->crowds[c].lightmapped && job->crowds[c].count > 0 && layouts->layouts[c].chart_count > 0;
        layouts->layouts[c].scale = mean_scale(&job->crowds[c]);
    }

    size_rectangles(job, layouts);

    if (SDL_GetAtomicInt(&job->cancel))
    {
        return 0;
    }

    place_rectangles(job, layouts);

    size_t page_bytes = (size_t)result->page_size * (size_t)result->page_size * 4 * sizeof(uint16_t);
    void* pages = SDL_realloc(result->pages, page_bytes * (size_t)SDL_max(1, layouts->first_page + layouts->page_count));

    if (!pages)
    {
        printf("Could not bake the lightmaps of the vegetation: out of memory\n");
        SDL_SetAtomicInt(&job->cancel, 1);
        return 0;
    }

    result->pages = pages;
    result->page_count = layouts->first_page + layouts->page_count;
    SDL_memset((uint8_t*)pages + page_bytes * (size_t)layouts->first_page, 0, page_bytes * (size_t)layouts->page_count);

    // The texels of a single one, that all of them have.
    layouts->job.meshes = layouts->meshes;
    layouts->job.mesh_count = job->crowd_count;

    for (int i = 0; i < layouts->chart_count; i++)
    {
        layouts->charts[i].page = layouts->layouts[layouts->charts[i].mesh].has_lightmaps ? 0 : -1;
    }

    add_texels(&layouts->job, layouts->charts, layouts->chart_count);

    for (int c = 0, surface = 0, texel = 0; c < job->crowd_count; c++)
    {
        Layout* layout = &layouts->layouts[c];

        if (!layout->has_lightmaps)
        {
            continue;
        }

        write_vertices(&result->crowds[c], &layouts->meshes[c], layout);
        layout->first_surface = surface;
        layout->surface_count = layout->chart_count;
        surface += layout->chart_count;
        layout->first_texel = texel;

        while (texel < layouts->job.texel_count && layouts->job.texels[texel].chart < surface)
        {
            texel++;
        }

        layout->texel_count = texel - layout->first_texel;
    }

    layouts->openness = SDL_malloc(sizeof(float) * (size_t)SDL_max(1, layouts->job.texel_count));
    run_parallel(job, measure_openness, job, layouts->job.texel_count, "Preparing the vegetation", 0.0f, 0.0f);

    return !SDL_GetAtomicInt(&job->cancel);
}

long long crowd_texel_count(const BakeJob* job)
{
    long long count = 0;

    for (int c = 0; job->crowd_layouts && c < job->crowd_count; c++)
    {
        const Layout* layout = &job->crowd_layouts->layouts[c];
        count += layout->has_lightmaps ? (long long)layout->texel_count * job->crowds[c].count : 0;
    }

    return count;
}

// --- Their light ------------------------------------------------------------------------------------------

// Adds a place's texels, and its charts where it has them in the world. What's in a chart's plane stays in its crowd's
// space : only the axes of that plane are as large as the place is.
static void add_tile(BakeJob* job, const CrowdLayouts* layouts, Tile* tile)
{
    const Layout* layout = &layouts->layouts[tile->crowd];
    const BakeCrowdLight* light = &job->result->crowds[tile->crowd].lights[tile->place];
    const float* m = job->crowds[tile->crowd].places[tile->place];
    int first_chart = job->surface_chart_count;
    tile->first_texel = job->texel_count;

    for (int c = 0; c < layout->surface_count; c++)
    {
        SurfaceChart* chart = &job->surface_charts[job->surface_chart_count++];
        *chart = layouts->job.surface_charts[layout->first_surface + c];
        const float origin[3] = { chart->origin.x, chart->origin.y, chart->origin.z };
        chart->origin = transform_point(m, origin);
        chart->x += light->x;
        chart->y += light->y;

        for (int a = 0; a < 3; a++)
        {
            V3 d = chart->axes[a];
            chart->axes[a] = v3(m[0] * d.x + m[1] * d.y + m[2] * d.z, m[4] * d.x + m[5] * d.y + m[6] * d.z, m[8] * d.x + m[9] * d.y + m[10] * d.z);
        }
    }

    for (int t = 0; t < layout->texel_count; t++)
    {
        Texel* texel = &job->texels[job->texel_count++];
        *texel = layouts->job.texels[layout->first_texel + t];
        texel->page = light->page;
        texel->x += light->x;
        texel->y += light->y;
        texel->chart += first_chart - layout->first_surface;
    }
}

void light_crowds(BakeJob* job)
{
    CrowdLayouts* layouts = job->crowd_layouts;

    if (!layouts || layouts->page_count == 0)
    {
        return;
    }

    SDL_free(job->texels);
    SDL_free(job->surface_charts);
    SDL_free(job->surface_triangles);
    SDL_free(job->surface_entries);
    job->texels = NULL;
    job->surface_charts = NULL;
    job->surface_triangles = layouts->job.surface_triangles;
    job->surface_triangle_count = layouts->job.surface_triangle_count;
    job->surface_entries = layouts->job.surface_entries;
    job->surface_entry_count = layouts->job.surface_entry_count;

    long long total = SDL_max(1, crowd_texel_count(job));
    long long done = 0;
    float base = job->light_base;
    float span = job->light_span;

    for (int p = 0; p < layouts->page_count && !SDL_GetAtomicInt(&job->cancel); p++)
    {
        Tile* tiles = &layouts->tiles[layouts->page_tiles[p]];
        int tile_count = layouts->page_tiles[p + 1] - layouts->page_tiles[p];
        size_t texel_count = 0;
        size_t chart_count = 0;

        for (int i = 0; i < tile_count; i++)
        {
            texel_count += (size_t)layouts->layouts[tiles[i].crowd].texel_count;
            chart_count += (size_t)layouts->layouts[tiles[i].crowd].surface_count;
        }

        job->texels = SDL_malloc(sizeof(Texel) * SDL_max((size_t)1, texel_count));
        job->surface_charts = SDL_malloc(sizeof(SurfaceChart) * SDL_max((size_t)1, chart_count));
        job->texel_count = 0;
        job->surface_chart_count = 0;

        if (!job->texels || !job->surface_charts)
        {
            printf("Could not bake the lightmaps of the vegetation: out of memory\n");
            SDL_SetAtomicInt(&job->cancel, 1);
        }

        for (int i = 0; i < tile_count && !SDL_GetAtomicInt(&job->cancel); i++)
        {
            add_tile(job, layouts, &tiles[i]);
        }

        job->map_first_page = layouts->first_page + p;
        job->map_page_count = 1;
        job->light_base = base + span * (float)((double)done / (double)total);
        job->light_span = span * (float)((double)texel_count / (double)total);
        done += (long long)texel_count;
        layouts->lit = tiles;
        layouts->lit_count = tile_count;

        if (!SDL_GetAtomicInt(&job->cancel))
        {
            bake_lightmaps(job);
        }

        layouts->lit = NULL;
        SDL_free(job->texels);
        SDL_free(job->surface_charts);
        job->texels = NULL;
        job->surface_charts = NULL;
    }

    // The layouts' own.
    job->surface_triangles = NULL;
    job->surface_entries = NULL;
    job->texel_count = job->surface_chart_count = job->surface_triangle_count = job->surface_entry_count = 0;
}

// What a place has on average, as what faces up and what faces down do : light = a + b * (the normal's Y), fitted. What's
// seen of it counts : from afar, nothing shows of a branch in its leaves. Its texels that are all inside other geometry, and had no neighbor to take their light from, have that.
static void average_tile(BakeJob* job, const Tile* tile)
{
    const Layout* layout = &job->crowd_layouts->layouts[tile->crowd];
    const float* m = job->crowds[tile->crowd].places[tile->place];
    BakeCrowdLight* light = (BakeCrowdLight*)&job->result->crowds[tile->crowd].lights[tile->place];
    V3 to_sun = v3(0.0f, 1.0f, 0.0f);
    double sums[3] = { 0.0, 0.0, 0.0 };    // of the normals' Y, of its square, and of the weights
    double lights[3] = { 0.0, 0.0, 0.0 };
    double slopes[3] = { 0.0, 0.0, 0.0 };
    double sun = 0.0;
    double facing = 0.0;
    float up[4], down[4];

    if (job->scene.sun)
    {
        const float* d = job->scene.sun->direction;
        to_sun = normalize(v3(-(m[0] * d[0] + m[4] * d[1] + m[8] * d[2]), -(m[1] * d[0] + m[5] * d[1] + m[9] * d[2]), -(m[2] * d[0] + m[6] * d[1] + m[10] * d[2])));
    }

    for (int i = tile->first_texel; i < tile->first_texel + layout->texel_count; i++)
    {
        const float* n = job->texels[i].normal;

        if (!job->valid[i])
        {
            continue;
        }

        double weight = job->crowd_layouts->openness[layout->first_texel + i - tile->first_texel] + 1e-3;

        for (int c = 0; c < 3; c++)
        {
            double value = weight * (job->direct[(size_t)i * 4 + c] + job->indirect[(size_t)i * 4 + c]);
            lights[c] += value;
            slopes[c] += value * n[1];
        }

        double lit = weight * SDL_max(0.0f, n[0] * to_sun.x + n[1] * to_sun.y + n[2] * to_sun.z);
        sun += lit * job->direct[(size_t)i * 4 + 3];
        facing += lit;
        sums[0] += weight * n[1];
        sums[1] += weight * n[1] * n[1];
        sums[2] += weight;
    }

    if (sums[2] <= 0.0)
    {
        light->page = BAKE_NO_PAGE;
        return;
    }

    double spread = sums[1] * sums[2] - sums[0] * sums[0];

    for (int c = 0; c < 3; c++)
    {
        double slope = spread > 1e-3 * sums[2] * sums[2] ? (slopes[c] * sums[2] - lights[c] * sums[0]) / spread : 0.0;
        double level = (lights[c] - slope * sums[0]) / sums[2];
        up[c] = (float)SDL_clamp(level + slope, 0.0, 60000.0);
        down[c] = (float)SDL_clamp(level - slope, 0.0, 60000.0);
    }

    up[3] = facing > 0.0 ? (float)(sun / facing) : 1.0f;
    down[3] = 1.0f;

    for (int c = 0; c < 4; c++)
    {
        light->up[c] = float_to_half(up[c]);
        light->down[c] = float_to_half(down[c]);
    }

    for (int i = tile->first_texel; i < tile->first_texel + layout->texel_count; i++)
    {
        if (job->valid[i])
        {
            continue;
        }

        float above = job->texels[i].normal[1] * 0.5f + 0.5f;

        for (int c = 0; c < 3; c++)
        {
            job->direct[(size_t)i * 4 + c] = 0.0f;
            job->indirect[(size_t)i * 4 + c] = down[c] + (up[c] - down[c]) * above;
        }

        job->direct[(size_t)i * 4 + 3] = up[3];
        job->indirect[(size_t)i * 4 + 3] = 0.0f;
        job->valid[i] = 1;
    }
}

static void average_tiles(void* context, int index, Random* random)
{
    (void)random;
    BakeJob* job = context;
    average_tile(job, &job->crowd_layouts->lit[index]);
}

void finish_crowd_texels(BakeJob* job)
{
    if (job->crowd_layouts && job->crowd_layouts->lit)
    {
        run_parallel(job, average_tiles, job, job->crowd_layouts->lit_count, "Denoising", job->light_base + job->light_span * 0.92f, 0.0f);
    }
}

void free_crowds(BakeJob* job)
{
    CrowdLayouts* layouts = job->crowd_layouts;

    if (!layouts)
    {
        return;
    }

    free_charts(layouts->charts, layouts->chart_count);
    SDL_free(layouts->meshes);
    SDL_free(layouts->layouts);
    SDL_free(layouts->tiles);
    SDL_free(layouts->page_tiles);
    SDL_free(layouts->openness);
    SDL_free(layouts->job.texels);
    SDL_free(layouts->job.surface_charts);
    SDL_free(layouts->job.surface_triangles);
    SDL_free(layouts->job.surface_entries);
    SDL_free(layouts);
    job->crowd_layouts = NULL;
}
