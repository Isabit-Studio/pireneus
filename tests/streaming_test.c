// Tests of the asset streaming : that plans fit their budget, that what's asked for gets there whole and nothing leaks,
// whatever comes, goes or fails meanwhile (streaming/asset_streaming.c, on a GPU that's pretended here), that textures are
// cut where they should, and that simplified meshes stay as close to the real ones as they say (editor/authoring/detail).
//
// What's wrong is printed, and the program returns 1.

#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>

#include "assets/pak.h"
#include "detail/mesh_detail_build.h"
#include "detail/mesh_simplify.h"
#include "jobs/jobs.h"
#include "proxy/proxy_bvh.h"
#include "render/texture_compiler.h"
#include "renderer/gpu.h"
#include "renderer/renderer.h"
#include "streaming/asset_streaming.h"
#include "streaming/stream_plan.h"

#define MAX_FAILURES 20     // printed

static int failures;
static int checks;
static Uint64 random_state = 11;

#define CHECK(condition, ...) \
    do \
    { \
        checks++; \
        if (!(condition) && ++failures <= MAX_FAILURES) \
        { \
            printf("FAILED, line %d : ", __LINE__); \
            printf(__VA_ARGS__); \
            printf("\n"); \
        } \
    } while (0)

// --- A GPU in memory ----------------------------------------------------------------------------------
//
// Under the names that the streaming calls. Each byte of a level says what it should be : what's shown and isn't is found.

typedef struct
{
    int id;                 // of the asset it's for
    int first_level;        // of the whole texture
    int level_count;
    uint8_t* levels[ASSET_STREAMING_MAX_LEVELS + 4];
} FakeTexture;

typedef struct
{
    int id;
    int vertex_count;
    int index_count;
    MeshVertex* vertices;
    uint32_t* indices;
} FakeMesh;

#define SIZE 1024           // of the textures, BC1
#define WHOLE_LEVELS 9      // 1024 to 4

static uint64_t fake_time = 1000;
static RendererStats fake_stats;
static int objects;         // alive
static int out_of_memory;   // how many creations fail from now on
static int write_errors;

static uint8_t texel(int id, int level, size_t offset)
{
    return (uint8_t)(id * 31 + level * 7 + (int)(offset >> 3) * 13 + 1);
}

static size_t level_size(int level)
{
    return gpu_format_level_size(GPU_FORMAT_BC1, SIZE >> level, SIZE >> level);
}

static FakeTexture* make_texture(int id, int first_level)
{
    FakeTexture* texture = SDL_calloc(1, sizeof(FakeTexture));
    texture->id = id;
    texture->first_level = first_level;
    texture->level_count = WHOLE_LEVELS - first_level;

    for (int l = 0; l < texture->level_count; l++)
    {
        texture->levels[l] = SDL_calloc(1, level_size(first_level + l));
    }

    objects++;
    return texture;
}

static int fake_level_count(const Texture* texture)
{
    return ((const FakeTexture*)texture)->level_count;
}

static void fake_destroy_texture(Texture* texture)
{
    FakeTexture* t = (FakeTexture*)texture;

    for (int l = 0; l < t->level_count; l++)
    {
        SDL_free(t->levels[l]);
    }

    SDL_free(t);
    objects--;
}

static Texture* fake_resize_texture(const Texture* texture, int added)
{
    const FakeTexture* from = (const FakeTexture*)texture;

    if (out_of_memory > 0)
    {
        out_of_memory--;
        return NULL;
    }

    FakeTexture* to = make_texture(from->id, from->first_level - added);

    for (int l = 0; l < to->level_count; l++)
    {
        if (l - added >= 0)
        {
            SDL_memcpy(to->levels[l], from->levels[l - added], level_size(to->first_level + l));
        }
    }

    return (Texture*)to;
}

static void fake_write_texture(Texture* texture, int level, int first_row, int row_count, const void* rows)
{
    FakeTexture* t = (FakeTexture*)texture;
    size_t row = gpu_format_level_size(GPU_FORMAT_BC1, SIZE >> (t->first_level + level), 4);
    write_errors += level >= t->level_count || row * (size_t)(first_row + row_count) > level_size(t->first_level + level);
    SDL_memcpy(t->levels[level] + row * (size_t)first_row, rows, row * (size_t)row_count);
}

static void fake_swap_textures(Texture* a, Texture* b)
{
    FakeTexture kept = *(FakeTexture*)a;
    *(FakeTexture*)a = *(FakeTexture*)b;
    *(FakeTexture*)b = kept;
}

static FakeMesh* make_mesh(int id, int vertex_count, int index_count)
{
    FakeMesh* mesh = SDL_calloc(1, sizeof(FakeMesh));
    mesh->id = id;
    mesh->vertex_count = vertex_count;
    mesh->index_count = index_count;
    mesh->vertices = SDL_calloc((size_t)vertex_count + 1, sizeof(MeshVertex));
    mesh->indices = SDL_calloc((size_t)index_count + 1, sizeof(uint32_t));
    objects++;
    return mesh;
}

static void fake_destroy_mesh(Mesh* mesh)
{
    if (mesh)
    {
        SDL_free(((FakeMesh*)mesh)->vertices);
        SDL_free(((FakeMesh*)mesh)->indices);
        SDL_free(mesh);
        objects--;
    }
}

static Mesh* fake_resize_mesh(const Mesh* mesh, int vertex_count, int index_count)
{
    const FakeMesh* from = (const FakeMesh*)mesh;

    if (out_of_memory > 0)
    {
        out_of_memory--;
        return NULL;
    }

    FakeMesh* to = make_mesh(from->id, vertex_count, index_count);
    SDL_memcpy(to->vertices, from->vertices, sizeof(MeshVertex) * (size_t)SDL_min(vertex_count, from->vertex_count));
    SDL_memcpy(to->indices, from->indices, sizeof(uint32_t) * (size_t)SDL_min(index_count, from->index_count));
    return (Mesh*)to;
}

static void fake_write_mesh(Mesh* mesh, int first_vertex, const MeshVertex* vertices, int vertex_count, int first_index, const uint32_t* indices,
    int index_count)
{
    FakeMesh* m = (FakeMesh*)mesh;
    write_errors += first_vertex + vertex_count > m->vertex_count || first_index + index_count > m->index_count;

    if (vertex_count > 0)
    {
        SDL_memcpy(m->vertices + first_vertex, vertices, sizeof(MeshVertex) * (size_t)vertex_count);
    }

    if (index_count > 0)
    {
        SDL_memcpy(m->indices + first_index, indices, sizeof(uint32_t) * (size_t)index_count);
    }
}

static void fake_swap_meshes(Mesh* a, Mesh* b)
{
    FakeMesh kept = *(FakeMesh*)a;
    *(FakeMesh*)a = *(FakeMesh*)b;
    *(FakeMesh*)b = kept;
}

static void fake_get_stats(RendererStats* out_stats)
{
    *out_stats = fake_stats;
}

static uint64_t fake_ticks(void)
{
    return fake_time;
}

#define gpu_resize_texture fake_resize_texture
#define gpu_write_texture fake_write_texture
#define gpu_texture_level_count fake_level_count
#define gpu_swap_textures fake_swap_textures
#define destroy_texture fake_destroy_texture
#define gpu_resize_mesh fake_resize_mesh
#define gpu_write_mesh fake_write_mesh
#define gpu_swap_meshes fake_swap_meshes
#define destroy_mesh fake_destroy_mesh
#define renderer_get_stats fake_get_stats
#define SDL_GetTicks fake_ticks
#include "streaming/asset_streaming.c"
#undef SDL_GetTicks

// --- The plan -----------------------------------------------------------------------------------------

static uint64_t plan_total(const StreamPlanItem* plan, int count, int resident)
{
    uint64_t total = 0;

    for (int i = 0; i < count; i++)
    {
        total += stream_plan_size(&plan[i], resident ? plan[i].resident : plan[i].target);
    }

    return total;
}

static void test_plan(void)
{
    static uint32_t sizes[64][ASSET_STREAMING_MAX_LEVELS];
    StreamPlanItem plan[64];
    int orders[64];

    for (int round = 0; round < 2000; round++)
    {
        int count = 1 + SDL_rand_r(&random_state, 64);
        uint64_t wanted = 0;
        uint64_t whole = 0;

        for (int i = 0; i < count; i++)
        {
            StreamPlanItem* item = &plan[i];
            item->base = 1 + SDL_rand_r(&random_state, 7);
            item->resident = SDL_rand_r(&random_state, item->base + 1);
            item->wanted = SDL_randf_r(&random_state) * (float)(item->base + 1);
            item->is_visible = SDL_rand_r(&random_state, 2);
            item->idle = (uint32_t)SDL_rand_r(&random_state, 10000);
            item->sizes = sizes[i];

            for (int l = 0; l < item->base; l++)
            {
                sizes[i][l] = (1u << (2 * (item->base - l))) * 1000u;
            }

            wanted += stream_plan_size(item, SDL_min((int)item->wanted, item->base));
            whole += stream_plan_size(item, 0);
        }

        uint64_t budget = (uint64_t)((double)whole * SDL_randf_r(&random_state));
        float bias = stream_plan(plan, count, budget, orders);
        uint64_t size = plan_total(plan, count, 0);
        CHECK(size <= budget, "a plan of %.0f kB for a budget of %.0f", (double)size / 1000.0, (double)budget / 1000.0);
        CHECK(bias == 0.0f || wanted > budget, "%.2f levels lost for nothing", bias);

        for (int i = 0; i < count; i++)
        {
            float lost = bias * (plan[i].is_visible ? 1.0f : 2.0f);
            CHECK(plan[i].target >= 0 && plan[i].target <= plan[i].base, "level %d out of %d", plan[i].target, plan[i].base);
            CHECK((float)plan[i].target <= SDL_min(plan[i].wanted + lost + 0.16f, (float)plan[i].base), "%d, when %.2f is wanted and %.2f lost",
                plan[i].target, plan[i].wanted, lost);
            plan[i].resident = plan[i].target;
        }

        // While nothing changes, it settles at once or nearly : what stays coarser by a hair leaves room for others. And
        // nothing that was just loaded goes.
        int plans = 0;
        int moved;
        int dropped = 0;

        do
        {
            moved = 0;
            stream_plan(plan, count, budget, orders);

            for (int i = 0; i < count; i++)
            {
                moved += plan[i].target != plan[i].resident;
                dropped += plan[i].target > plan[i].resident;
                plan[i].resident = plan[i].target;
            }
        }
        while (moved > 0 && ++plans < 20);

        CHECK(plans <= 4, "%d plans before it's still", plans);
        CHECK(dropped == 0, "%d levels loaded, then dropped", dropped);
    }
}

// --- The streaming ------------------------------------------------------------------------------------

#define ASSETS 48

typedef struct
{
    int asset;
    int id;
    int base;
    int is_mesh;
    int level_vertices[ASSET_STREAMING_MAX_LEVELS + 1];
    int level_indices[ASSET_STREAMING_MAX_LEVELS + 1];
    void* object;
    float wanted;           // the last want
    int is_visible;
} Streamed;

static Streamed streamed[ASSETS];
static int pending[ASSETS][ASSET_STREAMING_MAX_LEVELS]; // requested, and not taken : when it'll be there
static int fail_rate;       // a read out of that many fails ; 0 : none
static int source_errors;

static uint32_t streamed_size(const Streamed* s, int level)
{
    return s->is_mesh ? (uint32_t)(sizeof(MeshVertex) * (size_t)(s->level_vertices[level] - s->level_vertices[level + 1]) +
        sizeof(uint32_t) * (size_t)(s->level_indices[level] - s->level_indices[level + 1])) : (uint32_t)level_size(level);
}

static void source_request(void* context, int part)
{
    int* at = &pending[(Streamed*)context - streamed][part];
    source_errors += *at != 0;
    *at = (int)fake_time + 1 + SDL_rand_r(&random_state, 120);
}

static int source_take(void* context, int part, int wait, void** out_data)
{
    Streamed* s = context;
    int* at = &pending[s - streamed][part];
    source_errors += *at == 0;

    if (!wait && *at > (int)fake_time)
    {
        return 0;
    }

    *at = 0;

    if (fail_rate > 0 && SDL_rand_r(&random_state, fail_rate) == 0)
    {
        return -1;
    }

    uint32_t size = streamed_size(s, part);
    uint8_t* data = SDL_malloc(size);

    if (s->is_mesh)
    {
        MeshVertex* vertices = (MeshVertex*)data;
        int count = s->level_vertices[part] - s->level_vertices[part + 1];
        uint32_t* indices = (uint32_t*)(vertices + count);

        for (int v = 0; v < count; v++)
        {
            SDL_zero(vertices[v]);
            vertices[v].x = (float)(s->level_vertices[part + 1] + v + s->id);
        }

        for (int i = 0; i < s->level_indices[part] - s->level_indices[part + 1]; i++)
        {
            indices[i] = (uint32_t)(s->level_indices[part + 1] + i + s->id);
        }
    }
    else
    {
        for (uint32_t i = 0; i < size; i++)
        {
            data[i] = texel(s->id, part, i);
        }
    }

    *out_data = data;
    return 1;
}

static void source_cancel(void* context, int part)
{
    int* at = &pending[(Streamed*)context - streamed][part];
    source_errors += *at == 0;
    *at = 0;
}

static void add_streamed(int index)
{
    static int next_id = 1;
    Streamed* s = &streamed[index];
    AssetStreamingSource source = { s, source_request, source_take, source_cancel };
    AssetStreamingLevel added[ASSET_STREAMING_MAX_LEVELS] = { 0 };
    SDL_zerop(s);
    s->id = next_id++;
    s->is_mesh = index % 3 == 0;
    s->base = s->is_mesh ? 1 + SDL_rand_r(&random_state, 5) : 3 + SDL_rand_r(&random_state, 3);

    for (int l = s->base; l >= 0; l--)
    {
        s->level_vertices[l] = l == s->base ? 100 : s->level_vertices[l + 1] * 2 + SDL_rand_r(&random_state, 50);
        s->level_indices[l] = s->level_vertices[l] * 6;
    }

    for (int l = 0; l < s->base; l++)
    {
        added[l].part = l;
        added[l].size = streamed_size(s, l);
        added[l].vertex_count = s->level_vertices[l];
        added[l].index_count = s->level_indices[l];
    }

    if (s->is_mesh)
    {
        FakeMesh* mesh = make_mesh(s->id, 100, 600);

        for (int i = 0; i < 600; i++)
        {
            mesh->indices[i] = (uint32_t)(i + s->id);
            mesh->vertices[i % 100].x = (float)(i % 100 + s->id);
        }

        s->object = mesh;
        s->asset = asset_streaming_add_mesh((Mesh*)mesh, 100, 600, s->base, added, &source);
    }
    else
    {
        FakeTexture* texture = make_texture(s->id, s->base);

        for (int l = 0; l < texture->level_count; l++)
        {
            for (size_t i = 0; i < level_size(s->base + l); i++)
            {
                texture->levels[l][i] = texel(s->id, s->base + l, i);
            }
        }

        s->object = texture;
        s->asset = asset_streaming_add_texture((Texture*)texture, GPU_FORMAT_BC1, SIZE, SIZE, s->base, added, &source);
        CHECK(asset_streaming_find_texture((Texture*)texture) == s->asset, "a texture isn't found");
    }

    CHECK(s->asset >= 0, "an asset isn't added");
    s->wanted = (float)s->base;
}

static void remove_streamed(int index)
{
    Streamed* s = &streamed[index];
    asset_streaming_remove(s->asset);

    for (int l = 0; l < ASSET_STREAMING_MAX_LEVELS; l++)
    {
        CHECK(pending[index][l] == 0, "level %d of a removed asset is still being read", l);
    }

    if (s->is_mesh)
    {
        fake_destroy_mesh(s->object);
    }
    else
    {
        CHECK(asset_streaming_find_texture(s->object) == -1, "a removed texture is still there");
        fake_destroy_texture(s->object);
    }

    s->object = NULL;
}

// All that an asset shows is what was read for it.
static void check_contents(const Streamed* s)
{
    int resident = asset_streaming_level(s->asset);
    int wrong = 0;

    if (s->is_mesh)
    {
        const FakeMesh* mesh = s->object;
        CHECK(mesh->id == s->id && mesh->vertex_count == s->level_vertices[resident] && mesh->index_count == s->level_indices[resident],
            "a mesh of %d vertices, for level %d of %d", mesh->vertex_count, resident, s->base);

        for (int v = 0; v < mesh->vertex_count; v++)
        {
            wrong += mesh->vertices[v].x != (float)(v + s->id);
        }

        for (int i = 0; i < mesh->index_count; i++)
        {
            wrong += mesh->indices[i] != (uint32_t)(i + s->id);
        }
    }
    else
    {
        const FakeTexture* texture = s->object;
        CHECK(texture->id == s->id && texture->first_level == resident, "a texture from level %d, for level %d", texture->first_level, resident);

        for (int l = 0; l < texture->level_count; l++)
        {
            for (size_t i = 0; i < level_size(resident + l); i += 61)
            {
                wrong += texture->levels[l][i] != texel(s->id, resident + l, i);
            }
        }
    }

    CHECK(wrong == 0, "%d wrong values in a %s, from level %d", wrong, s->is_mesh ? "mesh" : "texture", resident);
}

static void frame(int wait)
{
    fake_time += 1 + (uint64_t)SDL_rand_r(&random_state, 30);

    if (asset_streaming_is_due() || wait)
    {
        for (int i = 0; i < ASSETS; i++)
        {
            Streamed* s = &streamed[i];

            if (s->object && s->is_mesh)
            {
                asset_streaming_want_level(s->asset, (int)s->wanted, s->is_visible);
            }
            else if (s->object)
            {
                asset_streaming_want_texture(s->asset, (float)SIZE / SDL_powf(2.0f, s->wanted), s->is_visible);
            }
        }
    }

    asset_streaming_update(wait);
    uint64_t on_their_way = 0;

    for (int i = 0; i < ASSETS; i++)
    {
        for (int l = 0; l < ASSET_STREAMING_MAX_LEVELS; l++)
        {
            on_their_way += pending[i][l] ? streamed_size(&streamed[i], l) : 0;
        }
    }

    CHECK(on_their_way == requested_size, "%.0f kB being read, %.0f counted", (double)on_their_way / 1000.0, (double)requested_size / 1000.0);
}

static void look_around(void)
{
    for (int i = 0; i < ASSETS; i++)
    {
        streamed[i].wanted = SDL_randf_r(&random_state) * (float)(streamed[i].base + 1);
        streamed[i].is_visible = SDL_rand_r(&random_state, 2);
    }
}

static void test_streaming(void)
{
    int allocations = SDL_GetNumAllocations();
    AssetStreamingSettings chosen;
    AssetStreamingStats now;
    asset_streaming_default_settings(&chosen);
    chosen.budget = 1000;
    asset_streaming_set(&chosen);

    for (int i = 0; i < ASSETS; i++)
    {
        add_streamed(i);
    }

    for (int round = 0; round < 60; round++)
    {
        // Budgets from plenty to hardly any, the last rounds on the GPU's.
        static const int budgets[] = { 1000, 12, 6, 3 };
        chosen.enabled = round % 10 != 9;
        chosen.budget = round < 48 ? budgets[round % 4] : 0;
        fake_stats.vram_budget = round % 2 ? (100ull << 20) : 0;
        fake_stats.vram_used = 90ull << 20;
        fail_rate = round >= 20 && round < 30 ? 40 : 0;
        asset_streaming_set(&chosen);
        look_around();

        // Busy : it changes its mind before it's done.
        for (int f = 0; f < 60; f++)
        {
            int index = SDL_rand_r(&random_state, ASSETS);

            if (SDL_rand_r(&random_state, 20) == 0)
            {
                look_around();
            }

            if (SDL_rand_r(&random_state, 10) == 0)
            {
                remove_streamed(index);
                add_streamed(index);
            }

            out_of_memory = SDL_rand_r(&random_state, 50) == 0;
            frame(0);
        }

        // Still : it all gets there.
        out_of_memory = 0;
        int frames = 0;

        do
        {
            frame(0);
            asset_streaming_get_stats(&now);
        }
        while (++frames < 200 || (now.loading > 0 && frames < 2000));

        CHECK(now.loading == 0, "round %d : %d assets still wait, %d frames later", round, now.loading, frames);
        uint64_t base_size = 0;
        uint64_t memory = 0;

        for (int i = 0; i < ASSETS; i++)
        {
            Streamed* s = &streamed[i];
            const Asset* asset = &assets[s->asset];
            int wanted = chosen.enabled ? SDL_min((int)(s->wanted + 0.16f), s->base) : 0; // finer by a hair : not worth it
            check_contents(s);
            base_size += asset->base_size;
            memory += asset_size(asset, asset->resident);
            CHECK(asset->has_failed || now.bias > 0.0f || asset->resident <= wanted, "round %d : level %d is there, %d is wanted", round,
                asset->resident, wanted);
        }

        CHECK(now.memory == memory, "round %d : %.0f kB, %.0f counted", round, (double)memory / 1000.0, (double)now.memory / 1000.0);
        CHECK(memory <= SDL_max(now.budget, base_size), "round %d : %.0f kB for a budget of %.0f", round, (double)memory / 1000.0,
            (double)now.budget / 1000.0);

        // A scene starts : what shows is there at once.
        if (round % 8 == 7)
        {
            look_around();
            frame(1);

            for (int i = 0; i < ASSETS; i++)
            {
                const Asset* asset = &assets[streamed[i].asset];
                CHECK(!asset->last_visible || asset->has_failed || asset->resident <= asset->target, "waited for, and not there");
                check_contents(&streamed[i]);
            }
        }

        // What couldn't be read never will be.
        for (int i = 0; i < ASSETS; i++)
        {
            if (assets[streamed[i].asset].has_failed)
            {
                remove_streamed(i);
                add_streamed(i);
            }
        }
    }

    for (int i = 0; i < ASSETS; i++)
    {
        remove_streamed(i);
    }

    asset_streaming_shutdown();
    CHECK(objects == 0, "%d textures and meshes are left", objects);
    CHECK(write_errors == 0, "%d writes out of bounds", write_errors);
    CHECK(source_errors == 0, "%d parts requested twice, or taken without having been", source_errors);
    CHECK(SDL_GetNumAllocations() == allocations || allocations < 0, "%d allocations are left", SDL_GetNumAllocations() - allocations);
}

// --- Textures -----------------------------------------------------------------------------------------

static void test_texture(int width, int height, int compress)
{
    PbrImage image;
    uint8_t* pixels = SDL_malloc((size_t)width * (size_t)height * 4);

    for (int i = 0; i < width * height * 4; i++)
    {
        pixels[i] = i % 4 == 3 ? 255 : (uint8_t)SDL_rand_bits_r(&random_state);
    }

    pbr_image_from_pixels(pixels, width, height, 1, &image);
    size_t whole_size;
    size_t size;
    PakTexture* whole = texture_compile(&image, 0, compress, &whole_size);
    PakTexture* texture = texture_compile(&image, 0, compress, &size);
    void* split_levels[GPU_MAX_MIPS];
    size_t sizes[GPU_MAX_MIPS];
    int count = texture_split(texture, &size, split_levels, sizes);
    const uint8_t* at = (const uint8_t*)(whole + 1);
    size_t rest = size - sizeof(PakTexture);

    for (int l = 0; l < count; l++)
    {
        CHECK(sizes[l] == gpu_format_level_size((GpuFormat)whole->format, width >> l, height >> l), "%d x %d : level %d takes %d bytes", width, height,
            l, (int)sizes[l]);
        CHECK(SDL_memcmp(at, split_levels[l], sizes[l]) == 0, "%d x %d : level %d isn't what it was", width, height, l);
        at += sizes[l];
        SDL_free(split_levels[l]);
    }

    CHECK(at + rest == (const uint8_t*)whole + whole_size && SDL_memcmp(at, texture + 1, rest) == 0, "%d x %d : the rest isn't what it was", width,
        height);
    CHECK(texture->first_mip == count && texture->width == width && texture->mip_count == whole->mip_count, "%d x %d : %d levels taken, %d said",
        width, height, count, texture->first_mip);
    CHECK(rest <= TEXTURE_BASE_SIZE || (width >> count) % 8 != 0 || (height >> count) % 8 != 0, "%d x %d : %d bytes are left", width, height,
        (int)rest);
    SDL_free(whole);
    SDL_free(texture);
    SDL_free(pixels);
    pbr_image_free(&image);
}

// --- Meshes -------------------------------------------------------------------------------------------

typedef struct
{
    MeshVertex* vertices;
    int* charts;
    uint32_t* indices;
    DetailSource* parts;
    int vertex_count;
    int part_count;
} Surface3D;

// A bumpy sphere next to another : `charts` cut each in eight, whose borders have their vertices twice.
static Surface3D make_spheres(int spheres, int across, int down)
{
    const int cut = 4;
    Surface3D s = { 0 };
    int chart_columns = across / cut;
    int chart_rows = down / 2;
    int per_sphere = cut * 2 * (chart_columns + 1) * (chart_rows + 1);
    int triangles = cut * 2 * chart_columns * chart_rows * 2;
    s.vertices = SDL_calloc((size_t)(spheres * per_sphere), sizeof(MeshVertex));
    s.charts = SDL_malloc(sizeof(int) * (size_t)(spheres * per_sphere));
    s.indices = SDL_malloc(sizeof(uint32_t) * (size_t)(spheres * triangles * 3));
    s.parts = SDL_malloc(sizeof(DetailSource) * (size_t)spheres);
    s.part_count = spheres;
    int index_count = 0;

    for (int b = 0; b < spheres; b++)
    {
        s.parts[b].first_index = index_count;

        for (int chart = 0; chart < cut * 2; chart++)
        {
            int first = s.vertex_count;

            for (int row = 0; row <= chart_rows; row++)
            {
                for (int column = 0; column <= chart_columns; column++)
                {
                    int x = (chart % cut) * chart_columns + column;
                    float u = (float)x / (float)across;
                    float v = (float)((chart / cut) * chart_rows + row) / (float)down;
                    float angle = 2.0f * SDL_PI_F * (float)(x % across) / (float)across; // it closes exactly
                    float polar = SDL_PI_F * (0.02f + 0.96f * v);
                    float radius = 1.0f + 0.05f * SDL_sinf(angle * 5.0f) * SDL_sinf(polar * 7.0f);
                    MeshVertex* vertex = &s.vertices[s.vertex_count];
                    vertex->x = (float)b * 3.0f + radius * SDL_sinf(polar) * SDL_cosf(angle);
                    vertex->y = radius * SDL_cosf(polar);
                    vertex->z = radius * SDL_sinf(polar) * SDL_sinf(angle);
                    vertex->nx = SDL_sinf(polar) * SDL_cosf(angle);
                    vertex->ny = SDL_cosf(polar);
                    vertex->nz = SDL_sinf(polar) * SDL_sinf(angle);
                    vertex->r = vertex->g = vertex->b = vertex->a = vertex->tx = vertex->tw = 1.0f;
                    vertex->u = u * 4.0f;
                    vertex->v = v * 2.0f;
                    s.charts[s.vertex_count++] = b * cut * 2 + chart;
                }
            }

            for (int i = 0; i < chart_rows * chart_columns; i++)
            {
                uint32_t a = (uint32_t)(first + (i / chart_columns) * (chart_columns + 1) + i % chart_columns);
                uint32_t c = a + (uint32_t)chart_columns + 1;
                const uint32_t corners[6] = { a, a + 1, c, a + 1, c + 1, c };
                SDL_memcpy(&s.indices[index_count], corners, sizeof(corners));
                index_count += 6;
            }
        }

        s.parts[b].index_count = index_count - s.parts[b].first_index;
    }

    return s;
}

static void free_spheres(Surface3D* s)
{
    SDL_free(s->vertices);
    SDL_free(s->charts);
    SDL_free(s->indices);
    SDL_free(s->parts);
}

static int SDLCALL compare_edges(const void* a, const void* b)
{
    return SDL_memcmp(a, b, sizeof(float) * 6);
}

// Edges that a single triangle has : the sphere's two ends are open, and nothing else should be.
static int count_open_edges(const MeshVertex* vertices, const uint32_t* indices, int index_count, int* out_at_ends)
{
    float (*edges)[6] = SDL_malloc(sizeof(float[6]) * (size_t)SDL_max(1, index_count));
    int open = 0;
    *out_at_ends = 0;

    for (int i = 0; i < index_count; i++)
    {
        const float* a = &vertices[indices[i]].x;
        const float* b = &vertices[indices[i % 3 == 2 ? i - 2 : i + 1]].x;
        int swapped = SDL_memcmp(a, b, sizeof(float) * 3) > 0;
        SDL_memcpy(&edges[i][0], swapped ? b : a, sizeof(float) * 3);
        SDL_memcpy(&edges[i][3], swapped ? a : b, sizeof(float) * 3);
    }

    SDL_qsort(edges, (size_t)index_count, sizeof(float[6]), compare_edges);

    for (int i = 0; i < index_count;)
    {
        int end = i + 1;

        while (end < index_count && compare_edges(edges[i], edges[end]) == 0)
        {
            end++;
        }

        if (end - i == 1)
        {
            int is_at_end = SDL_fabsf(edges[i][1]) > 0.9f && SDL_fabsf(edges[i][4]) > 0.9f;
            *out_at_ends += is_at_end;
            open += !is_at_end;
        }

        i = end;
    }

    SDL_free(edges);
    return open;
}

static void test_mesh(int spheres, int across, int down, int has_charts, unsigned flags)
{
    Surface3D s = make_spheres(spheres, across, down);
    MeshDetailBuild build;
    CHECK(mesh_detail_build(s.vertices, s.vertex_count, s.indices, has_charts ? s.charts : NULL, s.parts, s.part_count, flags, &build),
        "a mesh isn't built");
    const MeshDetail* detail = &build.detail;
    MeshVertex* vertices = SDL_malloc(sizeof(MeshVertex) * (size_t)SDL_max(1, build.vertex_count));
    CHECK(detail->part_count == s.part_count, "%d parts, out of %d", detail->part_count, s.part_count);
    int first_vertex = 0;

    for (int v = 0; v < build.vertex_count; v++)
    {
        int is_valid = build.sources[v] >= 0 && build.sources[v] < s.vertex_count;
        CHECK(is_valid, "vertex %d was none", v);
        vertices[v] = s.vertices[is_valid ? build.sources[v] : 0];
    }

    for (int p = 0; p < detail->piece_count; p++)
    {
        const DetailPiece* piece = &detail->pieces[p];
        const DetailLayout* layout = &build.layouts[p];
        CHECK(piece->first_vertex == first_vertex, "piece %d doesn't follow the one before", p);
        CHECK(layout->vertex_counts[0] == piece->vertex_count && layout->index_counts[0] == layout->index_count, "piece %d isn't all there", p);
        CHECK(layout->base >= 0 && layout->base < piece->level_count, "piece %d : base %d out of %d", p, layout->base, piece->level_count);
        first_vertex += piece->vertex_count;

        for (int l = 1; l < piece->level_count; l++)
        {
            CHECK(layout->vertex_counts[l] <= layout->vertex_counts[l - 1] && layout->index_counts[l] <= layout->index_counts[l - 1],
                "piece %d : level %d is larger than the one before", p, l);
        }
    }

    for (int p = 0; p < detail->part_count; p++)
    {
        const DetailPart* part = &detail->parts[p];
        const DetailPiece* piece = &detail->pieces[part->piece];
        const DetailLayout* layout = &build.layouts[part->piece];
        const MeshVertex* piece_vertices = vertices + piece->first_vertex;
        const uint32_t* piece_indices = build.indices + layout->first_index;
        CHECK(part->levels[0].index_count == s.parts[p].index_count, "part %d : %d indices, out of %d", p, part->levels[0].index_count,
            s.parts[p].index_count);
        CHECK(piece->level_count >= 4 && part->levels[3].index_count < part->levels[0].index_count / 4, "part %d : %d levels, the fourth with %d indices out of %d",
            p, piece->level_count, piece->level_count > 3 ? part->levels[3].index_count : 0, part->levels[0].index_count);

        for (int l = 0; l < piece->level_count; l++)
        {
            const DetailLevel* level = &part->levels[l];
            const uint32_t* indices = piece_indices + level->first_index;
            int out_of_level = 0;
            int mixed = 0;
            int at_ends;
            CHECK(level->first_index >= 0 && level->first_index + level->index_count <= layout->index_counts[l], "part %d, level %d : its indices come later",
                p, l);

            for (int i = 0; i < level->index_count; i++)
            {
                out_of_level += indices[i] >= (uint32_t)layout->vertex_counts[l];
                mixed += s.charts[build.sources[piece->first_vertex + (int)indices[i]]] != s.charts[build.sources[piece->first_vertex + (int)indices[i - i % 3]]];
            }

            CHECK(out_of_level == 0, "part %d, level %d : %d vertices come later", p, l, out_of_level);
            CHECK(!has_charts || mixed == 0, "part %d, level %d : %d triangles are on two lightmap charts", p, l, mixed);

            if (out_of_level > 0)
            {
                continue;
            }

            int open = count_open_edges(piece_vertices, indices, level->index_count, &at_ends);
            CHECK(open == 0, "part %d, level %d : %d edges are open", p, l, open);

            // As close as it says, from where the surface was.
            float* positions = SDL_malloc(sizeof(float) * 3 * (size_t)piece->vertex_count);

            for (int v = 0; v < piece->vertex_count; v++)
            {
                SDL_memcpy(&positions[v * 3], &piece_vertices[v].x, sizeof(float) * 3);
            }

            ProxyBvh* bvh = proxy_bvh_create(positions, indices, level->index_count / 3);
            float furthest = 0.0f;

            for (int i = s.parts[p].first_index; i < s.parts[p].first_index + s.parts[p].index_count; i += 7)
            {
                const MeshVertex* vertex = &s.vertices[s.indices[i]];
                ProxyHit hit;

                if (proxy_bvh_closest(bvh, &vertex->x, &vertex->nx, 10.0f, &hit))
                {
                    furthest = SDL_max(furthest, hit.distance);
                }
            }

            CHECK(furthest <= level->error * 1.05f + 1e-4f, "part %d, level %d : %.4f m away, %.4f said", p, l, furthest, level->error);
            CHECK(l > 3 || level->error < 0.1f, "part %d, level %d : an error of %.4f m", p, l, level->error);
            CHECK(l == 0 || level->error >= part->levels[l - 1].error, "part %d, level %d : better than the one before", p, l);
            proxy_bvh_free(bvh);
            SDL_free(positions);
        }

        // Its clusters hold it all.
        for (int i = 0; i < part->levels[0].index_count; i += 11)
        {
            const float* at = &piece_vertices[piece_indices[part->levels[0].first_index + i]].x;
            int inside = 0;

            for (int c = 0; c < part->cluster_count && !inside; c++)
            {
                const float* b = detail->clusters[part->first_cluster + c].bounds;
                inside = at[0] >= b[0] && at[0] <= b[3] && at[1] >= b[1] && at[1] <= b[4] && at[2] >= b[2] && at[2] <= b[5];
            }

            CHECK(inside, "part %d : a vertex is in no cluster", p);
        }
    }

    SDL_free(vertices);
    mesh_detail_free(&build);
    free_spheres(&s);
}

// A floor whose texture repeats every four meters.
static void test_density(void)
{
    enum { TILES = 32 };
    MeshVertex* vertices = SDL_calloc((TILES + 1) * (TILES + 1), sizeof(MeshVertex));
    uint32_t* indices = SDL_malloc(sizeof(uint32_t) * TILES * TILES * 6);
    DetailSource part = { 0, TILES * TILES * 6 };
    MeshDetailBuild build;

    for (int i = 0; i < (TILES + 1) * (TILES + 1); i++)
    {
        vertices[i].x = (float)(i % (TILES + 1));
        vertices[i].z = (float)(i / (TILES + 1));
        vertices[i].ny = vertices[i].r = vertices[i].g = vertices[i].b = vertices[i].a = vertices[i].tx = vertices[i].tw = 1.0f;
        vertices[i].u = vertices[i].x * 0.25f;
        vertices[i].v = vertices[i].z * 0.25f;
    }

    for (int i = 0; i < TILES * TILES; i++)
    {
        uint32_t a = (uint32_t)((i / TILES) * (TILES + 1) + i % TILES);
        const uint32_t corners[6] = { a, a + TILES + 1, a + 1, a + 1, a + TILES + 1, a + TILES + 2 };
        SDL_memcpy(&indices[i * 6], corners, sizeof(corners));
    }

    CHECK(mesh_detail_build(vertices, (TILES + 1) * (TILES + 1), indices, NULL, &part, 1, 0, &build), "a floor isn't built");
    CHECK(build.indices == NULL && build.detail.piece_count == 1 && build.detail.pieces[0].level_count == 1, "a floor is changed without having to be");

    for (int c = 0; c < build.detail.cluster_count; c++)
    {
        const DetailCluster* cluster = &build.detail.clusters[c];
        CHECK(SDL_fabsf(cluster->density - 0.25f) < 1e-3f, "%.4f of the texture per meter", cluster->density);
        CHECK(cluster->bounds[3] - cluster->bounds[0] <= 8.0f && cluster->bounds[5] - cluster->bounds[2] <= 8.0f, "a cluster is %.1f x %.1f m",
            cluster->bounds[3] - cluster->bounds[0], cluster->bounds[5] - cluster->bounds[2]);
    }

    mesh_detail_free(&build);
    SDL_free(vertices);
    SDL_free(indices);
}

int main(void)
{
    Uint64 begin = SDL_GetTicks();

    test_plan();
    test_streaming();
    test_texture(1024, 1024, 1);
    test_texture(1024, 256, 0);
    test_texture(300, 500, 1);
    test_texture(333, 77, 1);
    test_texture(16, 16, 1);
    test_density();
    test_mesh(1, 64, 32, 0, MESH_DETAIL_LEVELS | MESH_DETAIL_PIECES);
    test_mesh(2, 64, 32, 1, MESH_DETAIL_LEVELS | MESH_DETAIL_PIECES);
    test_mesh(12, 256, 128, 0, MESH_DETAIL_LEVELS | MESH_DETAIL_PIECES);
    test_mesh(3, 128, 64, 1, MESH_DETAIL_LEVELS);

    jobs_shutdown();
    printf("%s : %d checks, %d failed, in %.1f s.\n", failures ? "FAILED" : "Passed", checks, failures, (double)(SDL_GetTicks() - begin) / 1000.0);
    return failures != 0;
}
