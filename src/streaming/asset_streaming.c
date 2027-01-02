#include "streaming/asset_streaming.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#include "debug.h"
#include "streaming/stream_plan.h"

#define UPDATE_MS 1.0                     // a frame, on the main thread
#define PLAN_MS 50                        // between two plans : reading takes longer than that
#define MAX_REQUESTED (48ull << 20)       // bytes on their way : few enough for the order to follow the camera
#define WRITE_SIZE (256u << 10)           // bytes written at once : a tenth of a millisecond or so
#define DEFAULT_BUDGET (1024ull << 20)    // when the GPU doesn't say what it has
#define MIN_BUDGET (64ull << 20)
#define VRAM_SHARE 0.85                   // of what the system grants
#define BUDGET_STEP 16                    // the GPU's share changes all the time : by less than a 16th, it's the same
#define RETRY_MS 2000                     // when there was no video memory left

typedef struct
{
    int is_used;
    Texture* texture;          // one of the two
    Mesh* mesh;
    GpuFormat format;
    int width;
    int height;
    int base;
    AssetStreamingLevel levels[ASSET_STREAMING_MAX_LEVELS];
    uint32_t sizes[ASSET_STREAMING_MAX_LEVELS];
    int base_vertices;         // a mesh's, without any streamed level
    int base_indices;
    uint64_t base_size;
    AssetStreamingSource source;

    int resident;              // the finest level that's there
    int requested;             // from this one to `resident`, they're on their way
    void* data[ASSET_STREAMING_MAX_LEVELS]; // those that were read, until they're there
    int target;
    int has_failed;            // a level can't be read : it stays as it is
    uint64_t retry_at;         // milliseconds : no finer level before that

    float wanted;              // as it's being said ; then the last one
    int is_visible;
    float last_wanted;
    int last_visible;
    uint64_t needed_at;        // milliseconds : when all that's there last was
} Asset;

// A finer version of an asset, being filled.
typedef struct
{
    int asset;                 // -1 : none
    Texture* texture;
    Mesh* mesh;
    int finest;                // the level it'll have
    int level;                 // the one being written
    int row;                   // of the texture's level ; bytes of the mesh's
} Job;

static AssetStreamingSettings settings = { 1, 0, 0.0f, 1.0f };
static Asset* assets;
static int asset_count;
static int asset_capacity;
static int first_free = -1;    // the free ones are linked by `target`
static Job job = { .asset = -1 };
static StreamPlanItem* items;  // one per asset in use
static int* item_assets;
static int* order;
static int item_capacity;
static uint64_t requested_size;
static uint64_t automatic_budget;
static uint64_t planned_at;
static Uint64 wanted_at;      // when what's wanted started being said, for the plan that follows ; 0 : it wasn't
static AssetStreamingStats stats;

// Texture* to asset.
typedef struct
{
    const Texture* texture;    // NULL : empty
    int asset;                 // -1 : removed
} TextureSlot;

static TextureSlot* table;
static int table_size;         // a power of two
static int table_used;         // removed ones included

void asset_streaming_default_settings(AssetStreamingSettings* out_settings)
{
    out_settings->enabled = 1;
    out_settings->budget = 0;
    out_settings->texture_detail = 0.0f;
    out_settings->mesh_error = 1.0f;
}

void asset_streaming_set(const AssetStreamingSettings* new_settings)
{
    settings = *new_settings;
}

// --- The assets ---------------------------------------------------------------------------------------

static uint32_t slot_of(const Texture* texture)
{
    return (uint32_t)(((uintptr_t)texture >> 4) * 2654435761u) ^ (uint32_t)((uintptr_t)texture >> 18);
}

static void table_insert(const Texture* texture, int asset)
{
    for (uint32_t i = slot_of(texture);; i++)
    {
        TextureSlot* slot = &table[i & (uint32_t)(table_size - 1)];

        if (!slot->texture || slot->texture == texture)
        {
            table_used += !slot->texture;
            slot->texture = texture;
            slot->asset = asset;
            return;
        }
    }
}

static int table_reserve(void)
{
    if (table_used * 2 < table_size)
    {
        return 1;
    }

    TextureSlot* previous = table;
    int previous_size = table_size;
    int kept = 0;

    for (int i = 0; i < previous_size; i++)
    {
        kept += previous[i].texture && previous[i].asset >= 0;
    }

    int size = 256;

    while (size < kept * 4)
    {
        size *= 2;
    }

    TextureSlot* grown = SDL_calloc((size_t)size, sizeof(TextureSlot));

    if (!grown)
    {
        return 0;
    }

    table = grown;
    table_size = size;
    table_used = 0;

    for (int i = 0; i < previous_size; i++)
    {
        if (previous[i].texture && previous[i].asset >= 0)
        {
            table_insert(previous[i].texture, previous[i].asset);
        }
    }

    SDL_free(previous);
    return 1;
}

int asset_streaming_find_texture(const Texture* texture)
{
    if (!texture || table_size == 0)
    {
        return -1;
    }

    for (uint32_t i = slot_of(texture);; i++)
    {
        const TextureSlot* slot = &table[i & (uint32_t)(table_size - 1)];

        if (!slot->texture || slot->texture == texture)
        {
            return slot->texture ? slot->asset : -1;
        }
    }
}

static Asset* add_asset(int base, const AssetStreamingLevel* levels, const AssetStreamingSource* source, int* out_index)
{
    if (base <= 0 || base > ASSET_STREAMING_MAX_LEVELS || !table_reserve())
    {
        return NULL;
    }

    int index = first_free;

    if (index >= 0)
    {
        first_free = assets[index].target;
    }
    else
    {
        if (asset_count == asset_capacity)
        {
            int capacity = SDL_max(256, asset_capacity * 2);
            Asset* grown = SDL_realloc(assets, sizeof(Asset) * (size_t)capacity);

            if (!grown)
            {
                return NULL;
            }

            assets = grown;
            asset_capacity = capacity;
        }

        index = asset_count++;
    }

    Asset* asset = &assets[index];
    SDL_zerop(asset);
    asset->is_used = 1;
    asset->base = asset->resident = asset->requested = asset->target = base;
    asset->wanted = asset->last_wanted = (float)base;
    asset->source = *source;
    asset->needed_at = SDL_GetTicks();
    SDL_memcpy(asset->levels, levels, sizeof(AssetStreamingLevel) * (size_t)base);

    for (int l = 0; l < base; l++)
    {
        asset->sizes[l] = levels[l].size;
    }

    planned_at = 0;
    *out_index = index;
    return asset;
}

int asset_streaming_add_texture(Texture* texture, GpuFormat format, int width, int height, int base, const AssetStreamingLevel* levels,
    const AssetStreamingSource* source)
{
    int index = -1;
    Asset* asset = texture ? add_asset(base, levels, source, &index) : NULL;

    if (!asset)
    {
        return -1;
    }

    asset->texture = texture;
    asset->format = format;
    asset->width = width;
    asset->height = height;

    for (int l = base; l < base + gpu_texture_level_count(texture); l++)
    {
        asset->base_size += gpu_format_level_size(format, SDL_max(1, width >> l), SDL_max(1, height >> l));
    }

    table_insert(texture, index);
    return index;
}

int asset_streaming_add_mesh(Mesh* mesh, int vertex_count, int index_count, int base, const AssetStreamingLevel* levels,
    const AssetStreamingSource* source)
{
    int index = -1;
    Asset* asset = mesh ? add_asset(base, levels, source, &index) : NULL;

    if (!asset)
    {
        return -1;
    }

    asset->mesh = mesh;
    asset->base_vertices = vertex_count;
    asset->base_indices = index_count;
    asset->base_size = sizeof(MeshVertex) * (uint64_t)vertex_count + sizeof(uint32_t) * (uint64_t)index_count;
    return index;
}

static void abandon_job(void)
{
    if (job.texture)
    {
        destroy_texture(job.texture);
    }

    destroy_mesh(job.mesh);
    SDL_zero(job);
    job.asset = -1;
}

// Gives up on what's on its way, from its finest level to the one before `level`.
static void cancel_to(Asset* asset, int level)
{
    for (; asset->requested < level; asset->requested++)
    {
        void** data = &asset->data[asset->requested];

        if (*data)
        {
            SDL_free(*data);
            *data = NULL;
        }
        else
        {
            asset->source.cancel(asset->source.context, asset->levels[asset->requested].part);
            requested_size -= asset->sizes[asset->requested];
        }
    }
}

void asset_streaming_remove(int index)
{
    if (index < 0 || index >= asset_count || !assets[index].is_used)
    {
        return;
    }

    Asset* asset = &assets[index];

    if (job.asset == index)
    {
        abandon_job();
    }

    cancel_to(asset, asset->resident);

    if (asset->texture)
    {
        table_insert(asset->texture, -1);
    }

    SDL_zerop(asset);
    asset->target = first_free;
    first_free = index;
}

// --- What's wanted ------------------------------------------------------------------------------------

static void want(Asset* asset, float level, int is_visible)
{
    asset->wanted = SDL_min(asset->wanted, SDL_max(0.0f, level));
    asset->is_visible |= is_visible;
}

void asset_streaming_want_texture(int index, float size, int is_visible)
{
    if (index < 0)
    {
        return;
    }

    // One texel per pixel : a texture that isn't square is as detailed as the square one with as many texels.
    Asset* asset = &assets[index];
    float texels = SDL_sqrtf((float)asset->width * (float)asset->height);
    want(asset, size > 0.0f ? SDL_logf(texels / size) * 1.44269504f - settings.texture_detail : (float)asset->base, is_visible);
}

void asset_streaming_want_level(int index, int level, int is_visible)
{
    if (index >= 0)
    {
        want(&assets[index], (float)level, is_visible);
    }
}

int asset_streaming_level(int index)
{
    return index >= 0 ? assets[index].resident : 0;
}

int asset_streaming_wanted(int index)
{
    return index >= 0 ? SDL_min((int)assets[index].last_wanted, assets[index].base) : 0;
}

int asset_streaming_is_due(void)
{
    if (asset_count == 0 || SDL_GetTicks() - planned_at < PLAN_MS)
    {
        return 0;
    }

    wanted_at = SDL_GetPerformanceCounter();
    return 1;
}

static void end_wants(uint64_t now)
{
    for (int i = 0; i < asset_count; i++)
    {
        Asset* asset = &assets[i];

        if (!asset->is_used)
        {
            continue;
        }

        asset->last_wanted = settings.enabled ? asset->wanted : 0.0f;
        asset->last_visible = asset->is_visible;
        asset->wanted = (float)asset->base;
        asset->is_visible = 0;

        if (asset->last_wanted < (float)(asset->resident + 1))
        {
            asset->needed_at = now;
        }
    }
}

// --- What's to be there -------------------------------------------------------------------------------

static uint64_t find_budget(uint64_t memory)
{
    if (!settings.enabled)
    {
        return UINT64_MAX;
    }

    if (settings.budget > 0)
    {
        return (uint64_t)settings.budget << 20;
    }

    RendererStats renderer;
    renderer_get_stats(&renderer);

    if (renderer.vram_budget == 0)
    {
        return DEFAULT_BUDGET;
    }

    // All the rest first : what this has isn't part of it.
    uint64_t rest = renderer.vram_used > memory ? renderer.vram_used - memory : 0;
    uint64_t share = (uint64_t)((double)renderer.vram_budget * VRAM_SHARE);
    uint64_t budget = SDL_max(share > rest ? share - rest : 0, MIN_BUDGET);
    uint64_t difference = budget > automatic_budget ? budget - automatic_budget : automatic_budget - budget;

    // Otherwise, near the limit, things would come and go endlessly.
    if (difference >= automatic_budget / BUDGET_STEP)
    {
        automatic_budget = budget;
    }

    return automatic_budget;
}

static int reserve_items(void)
{
    if (asset_count <= item_capacity)
    {
        return 1;
    }

    int capacity = asset_capacity;
    StreamPlanItem* grown_items = SDL_realloc(items, sizeof(StreamPlanItem) * (size_t)capacity);
    items = grown_items ? grown_items : items;
    int* grown_assets = SDL_realloc(item_assets, sizeof(int) * (size_t)capacity);
    item_assets = grown_assets ? grown_assets : item_assets;
    int* grown_order = SDL_realloc(order, sizeof(int) * (size_t)capacity);
    order = grown_order ? grown_order : order;

    if (!grown_items || !grown_assets || !grown_order)
    {
        return 0;
    }

    item_capacity = capacity;
    return 1;
}

static uint64_t asset_size(const Asset* asset, int level)
{
    uint64_t size = asset->base_size;

    for (int l = level; l < asset->base; l++)
    {
        size += asset->sizes[l];
    }

    return size;
}

static void make_plan(uint64_t now)
{
    if (!reserve_items())
    {
        return;
    }

    int count = 0;
    uint64_t base_size = 0;
    stats.memory = stats.texture_memory = stats.wanted = stats.whole = 0;
    stats.textures = stats.meshes = 0;

    for (int i = 0; i < asset_count; i++)
    {
        const Asset* asset = &assets[i];

        if (!asset->is_used)
        {
            continue;
        }

        StreamPlanItem* item = &items[count];
        item_assets[count++] = i;
        item->sizes = asset->sizes;
        item->base = asset->base;
        item->resident = asset->resident;
        item->wanted = asset->has_failed ? (float)asset->resident : asset->last_wanted;
        item->is_visible = asset->last_visible;
        item->idle = (uint32_t)SDL_min(now - asset->needed_at, UINT32_MAX);

        uint64_t size = asset_size(asset, asset->resident);
        base_size += asset->base_size;
        stats.memory += size;
        stats.texture_memory += asset->texture ? size : 0;
        stats.wanted += asset_size(asset, SDL_min((int)item->wanted, asset->base));
        stats.whole += asset_size(asset, 0);
        stats.textures += asset->texture != NULL;
        stats.meshes += asset->mesh != NULL;
    }

    stats.budget = find_budget(stats.memory);
    stats.bias = stream_plan(items, count, stats.budget > base_size ? stats.budget - base_size : 0, order);

    for (int i = 0; i < count; i++)
    {
        assets[item_assets[i]].target = items[i].target;
    }
}

// How much it lacks, for the order things are read in : what's seen first, then what's the furthest from what it needs.
static float urgency(const Asset* asset)
{
    return (asset->last_visible ? 100.0f : 0.0f) + SDL_min((float)asset->requested - asset->last_wanted, 50.0f);
}

static int SDLCALL compare_urgency(const void* a, const void* b)
{
    float x = urgency(&assets[*(const int*)a]);
    float y = urgency(&assets[*(const int*)b]);
    return x > y ? -1 : x < y ? 1 : *(const int*)a - *(const int*)b;
}

// Returns whether anything is missing.
static int request_levels(uint64_t now, int wait)
{
    int count = 0;

    for (int i = 0; i < asset_count; i++)
    {
        Asset* asset = &assets[i];

        if (!asset->is_used)
        {
            continue;
        }

        // No longer wanted, unless it's about to be there.
        if (asset->requested < asset->target && job.asset != i)
        {
            cancel_to(asset, SDL_min(asset->target, asset->resident));
        }

        if (asset->target < asset->requested && !asset->has_failed && now >= asset->retry_at && (!wait || asset->last_visible || !settings.enabled))
        {
            order[count++] = i;
        }
    }

    if (count > 1)
    {
        SDL_qsort(order, (size_t)count, sizeof(int), compare_urgency);
    }

    for (int i = 0; i < count; i++)
    {
        Asset* asset = &assets[order[i]];

        while (asset->requested > asset->target && requested_size < MAX_REQUESTED)
        {
            asset->requested--;
            asset->source.request(asset->source.context, asset->levels[asset->requested].part);
            requested_size += asset->sizes[asset->requested];
        }
    }

    return count > 0;
}

// --- Changing what's there ----------------------------------------------------------------------------

static void replace(Asset* asset, Texture* texture, Mesh* mesh, int level)
{
    if (texture)
    {
        gpu_swap_textures(asset->texture, texture);
        destroy_texture(texture);
    }
    else
    {
        gpu_swap_meshes(asset->mesh, mesh);
        destroy_mesh(mesh);
    }

    for (int l = level; l < asset->resident; l++)
    {
        SDL_free(asset->data[l]);
        asset->data[l] = NULL;
    }

    asset->resident = level;
}

static int vertices_from(const Asset* asset, int level)
{
    return level < asset->base ? asset->levels[level].vertex_count : asset->base_vertices;
}

static int indices_from(const Asset* asset, int level)
{
    return level < asset->base ? asset->levels[level].index_count : asset->base_indices;
}

// Straight away : the GPU copies what's kept.
static void drop_levels(Uint64 deadline)
{
    for (int i = 0; i < asset_count && SDL_GetPerformanceCounter() < deadline; i++)
    {
        Asset* asset = &assets[i];

        if (!asset->is_used || asset->target <= asset->resident || job.asset == i)
        {
            continue;
        }

        cancel_to(asset, asset->resident);
        Texture* texture = asset->texture ? gpu_resize_texture(asset->texture, asset->resident - asset->target) : NULL;
        Mesh* mesh = asset->mesh ? gpu_resize_mesh(asset->mesh, vertices_from(asset, asset->target), indices_from(asset, asset->target)) : NULL;

        if (texture || mesh)
        {
            stats.memory -= asset_size(asset, asset->resident) - asset_size(asset, asset->target);
            replace(asset, texture, mesh, asset->target);
            asset->requested = asset->resident;
        }
    }
}

// What was read since.
static void take_levels(int wait)
{
    for (int i = 0; i < asset_count; i++)
    {
        Asset* asset = &assets[i];

        // The coarsest first : the finer ones are of no use without it.
        for (int l = asset->resident - 1; asset->is_used && l >= asset->requested; l--)
        {
            if (asset->data[l])
            {
                continue;
            }

            int result = asset->source.take(asset->source.context, asset->levels[l].part, wait, &asset->data[l]);

            if (result < 0)
            {
                if (!asset->has_failed)
                {
                    printf("A part of a %s can't be read : it stays as it is.\n", asset->texture ? "texture" : "mesh");
                }

                // That one is no longer on its way ; the finer ones are.
                requested_size -= asset->sizes[l];
                asset->has_failed = 1;
                asset->data[l] = SDL_malloc(1);

                if (job.asset == i)
                {
                    abandon_job();
                }

                cancel_to(asset, asset->resident);
                break;
            }

            if (result == 0)
            {
                break;
            }

            requested_size -= asset->sizes[l];
            stats.read += asset->sizes[l];
        }
    }
}

// The finest level up to which all of them were read.
static int finest_ready(const Asset* asset)
{
    int level = asset->resident;

    while (level > asset->requested && asset->data[level - 1])
    {
        level--;
    }

    return level;
}

static int start_job(void)
{
    int best = -1;

    for (int i = 0; i < asset_count; i++)
    {
        if (assets[i].is_used && finest_ready(&assets[i]) < assets[i].resident && (best < 0 || urgency(&assets[i]) > urgency(&assets[best])))
        {
            best = i;
        }
    }

    if (best < 0)
    {
        return 0;
    }

    Asset* asset = &assets[best];
    job.asset = best;
    job.finest = finest_ready(asset);
    job.level = asset->resident - 1;
    job.row = 0;
    job.texture = asset->texture ? gpu_resize_texture(asset->texture, asset->resident - job.finest) : NULL;
    job.mesh = asset->mesh ? gpu_resize_mesh(asset->mesh, vertices_from(asset, job.finest), indices_from(asset, job.finest)) : NULL;

    if (!job.texture && !job.mesh)
    {
        // No memory.
        asset->retry_at = SDL_GetTicks() + RETRY_MS;
        job.asset = -1;
        cancel_to(asset, asset->resident);
        return 1;
    }

    return 1;
}

// A little more of the job's level. Returns whether that level is done.
static int write_texture_rows(const Asset* asset)
{
    int width = SDL_max(1, asset->width >> job.level);
    int height = SDL_max(1, asset->height >> job.level);
    int block = gpu_format_is_compressed(asset->format) ? 4 : 1;
    int rows = (height + block - 1) / block;
    size_t row_size = gpu_format_level_size(asset->format, width, block);
    int count = SDL_min(rows - job.row, SDL_max(1, (int)(WRITE_SIZE / row_size)));
    gpu_write_texture(job.texture, job.level - job.finest, job.row, count, (const uint8_t*)asset->data[job.level] + row_size * (size_t)job.row);
    job.row += count;
    return job.row >= rows;
}

static int write_mesh_part(const Asset* asset)
{
    const int first_vertex = vertices_from(asset, job.level + 1);
    const int first_index = indices_from(asset, job.level + 1);
    const int vertices = asset->levels[job.level].vertex_count - first_vertex;
    const int indices = asset->levels[job.level].index_count - first_index;
    const MeshVertex* vertex_data = asset->data[job.level];
    const uint32_t* index_data = (const uint32_t*)(vertex_data + vertices);

    // job.row : vertices, then indices.
    if (job.row < vertices)
    {
        int count = SDL_min(vertices - job.row, (int)(WRITE_SIZE / sizeof(MeshVertex)));
        gpu_write_mesh(job.mesh, first_vertex + job.row, vertex_data + job.row, count, 0, NULL, 0);
        job.row += count;
    }
    else if (job.row - vertices < indices)
    {
        int done = job.row - vertices;
        int count = SDL_min(indices - done, (int)(WRITE_SIZE / sizeof(uint32_t)));
        gpu_write_mesh(job.mesh, 0, NULL, 0, first_index + done, index_data + done, count);
        job.row += count;
    }

    return job.row >= vertices + indices;
}

static void continue_job(void)
{
    Asset* asset = &assets[job.asset];

    if (!(job.texture ? write_texture_rows(asset) : write_mesh_part(asset)))
    {
        return;
    }

    job.row = 0;

    if (--job.level >= job.finest)
    {
        return;
    }

    stats.memory += asset_size(asset, job.finest) - asset_size(asset, asset->resident);
    replace(asset, job.texture, job.mesh, job.finest);
    job.texture = NULL;
    job.mesh = NULL;
    job.asset = -1;
}

// ---------------------------------------------------------------------------------------------------------

static int count_loading(void)
{
    int count = 0;

    for (int i = 0; i < asset_count; i++)
    {
        count += assets[i].is_used && assets[i].requested < assets[i].resident;
    }

    return count;
}

static void work(Uint64 deadline)
{
    // At least one piece a frame, however long the frame was.
    for (int first = 1; first || SDL_GetPerformanceCounter() < deadline; first = 0)
    {
        if (job.asset >= 0)
        {
            continue_job();
        }
        else if (!start_job())
        {
            break;
        }
    }
}

void asset_streaming_update(int wait)
{
    Uint64 start = SDL_GetPerformanceCounter();
    Uint64 deadline = start + (Uint64)(UPDATE_MS * 0.001 * (double)SDL_GetPerformanceFrequency());
    uint64_t now = SDL_GetTicks();

    Uint64 began = wanted_at ? wanted_at : start;

    if (asset_count == 0)
    {
        return;
    }

    if (wait || wanted_at)
    {
        planned_at = now;
        wanted_at = 0;
        end_wants(now);
        make_plan(now);

        // As much at a time as there ever is, until it's all there.
        while (request_levels(now, wait) && wait)
        {
            take_levels(1);
            work(UINT64_MAX);
        }
    }

    if (wait)
    {
        take_levels(1);
        work(UINT64_MAX);
    }
    else
    {
        drop_levels(deadline);
        take_levels(0);
        work(deadline);
    }

    stats.loading = count_loading();
    stats.update_ms = (float)((double)(SDL_GetPerformanceCounter() - began) * 1000.0 / (double)SDL_GetPerformanceFrequency());
    stats.worst_ms = wait ? 0.0f : SDL_max(stats.worst_ms, stats.update_ms);

    if (wait)
    {
        DEBUG_LOG("[streaming] %d textures, %d meshes : %.1f MB of %.1f, in %.1f ms\n", stats.textures, stats.meshes, (double)stats.memory / 1048576.0,
            (double)stats.whole / 1048576.0, stats.update_ms);
    }
}

void asset_streaming_get_stats(AssetStreamingStats* out_stats)
{
    *out_stats = stats;
}

void asset_streaming_shutdown(void)
{
    for (int i = 0; i < asset_count; i++)
    {
        asset_streaming_remove(i);
    }

    SDL_free(assets);
    SDL_free(table);
    SDL_free(items);
    SDL_free(item_assets);
    SDL_free(order);
    assets = NULL;
    table = NULL;
    items = NULL;
    item_assets = order = NULL;
    asset_count = asset_capacity = item_capacity = table_size = table_used = 0;
    first_free = -1;
    requested_size = automatic_budget = 0;
    wanted_at = 0;
    SDL_zero(stats);
}
