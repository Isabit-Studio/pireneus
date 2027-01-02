// Baked lighting's files, next to the scenes : written by the editor, read back by it and by the asset compiler
// (a game has its own format, see bake/bake_data.h). Older versions are still read.

#include "bake/bake.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#include "bake/bake_data_internal.h"

#define FILE_MAGIC "PIRBAKE5"
#define FILE_MAGIC_V4 "PIRBAKE4" // no crowds
#define FILE_MAGIC_V3 "PIRBAKE3" // no chart rectangles
#define FILE_MAGIC_V2 "PIRBAKE2" // the probe volume : two densities, in another layout
#define FILE_MAGIC_V1 "PIRBAKE1" // one lightmap page per object, no sun visibility
#define MAX_BRICKS 131072

static const int level_step[BAKE_MAX_PROBE_LEVELS + 1] = { 1, 3, 9, 27, 81 };

typedef struct
{
    uint8_t* data;
    size_t size;
    size_t capacity;
    size_t read;
    int failed;
} Stream;

static void put(Stream* s, const void* data, size_t size)
{
    if (s->size + size > s->capacity)
    {
        s->capacity = SDL_max(s->capacity * 2, s->size + size + 4096);
        s->data = SDL_realloc(s->data, s->capacity);
    }

    SDL_memcpy(s->data + s->size, data, size);
    s->size += size;
}

static void put_u32(Stream* s, uint32_t value)
{
    put(s, &value, sizeof(value));
}

static void get(Stream* s, void* out, size_t size)
{
    if (s->failed || s->read + size > s->size)
    {
        s->failed = 1;
        SDL_memset(out, 0, size);
        return;
    }

    SDL_memcpy(out, s->data + s->read, size);
    s->read += size;
}

static uint32_t get_u32(Stream* s)
{
    uint32_t value = 0;
    get(s, &value, sizeof(value));
    return value;
}

int bake_save(const BakeResult* result, const char* path)
{
    Stream s;
    SDL_zero(s);
    put(&s, FILE_MAGIC, 8);

    put_u32(&s, (uint32_t)result->page_size);
    put_u32(&s, (uint32_t)result->page_count);
    put(&s, result->pages, (size_t)result->page_count * (size_t)result->page_size * (size_t)result->page_size * 4 * sizeof(uint16_t));

    put_u32(&s, (uint32_t)result->object_count);

    for (int i = 0; i < result->object_count; i++)
    {
        const BakeObjectEntry* entry = &result->objects[i];
        put_u32(&s, entry->key);
        put_u32(&s, (uint32_t)entry->vertex_count);
        put_u32(&s, entry->uvs ? (uint32_t)entry->part_count : 0u);

        if (entry->uvs)
        {
            put(&s, entry->part_pages, sizeof(int) * (size_t)entry->part_count);
            put(&s, entry->uvs, sizeof(float) * 2 * (size_t)entry->vertex_count);
            put_u32(&s, entry->rects != NULL);

            if (entry->rects)
            {
                put(&s, entry->rects, sizeof(uint16_t) * 4 * (size_t)entry->vertex_count);
            }
        }
    }

    put_u32(&s, (uint32_t)result->has_sun);
    put(&s, result->sun_direction, sizeof(result->sun_direction));

    put_u32(&s, (uint32_t)result->has_probes);

    if (result->has_probes)
    {
        put(&s, &result->probes, sizeof(result->probes));
        put(&s, result->probe_data, result->probes.size);
    }

    put_u32(&s, (uint32_t)result->has_culling);

    if (result->has_culling)
    {
        put(&s, result->culling_origin, sizeof(result->culling_origin));
        put(&s, &result->culling_cell, sizeof(result->culling_cell));
        put(&s, result->culling_cells, sizeof(result->culling_cells));
        put_u32(&s, (uint32_t)result->culling_objects);
        put(&s, result->culling_bits, (size_t)result->culling_cells[0] * (size_t)result->culling_cells[1] * (size_t)result->culling_cells[2] *
            (size_t)((result->culling_objects + 7) / 8));
    }

    put_u32(&s, (uint32_t)result->reflection_probe_count);

    for (int i = 0; i < result->reflection_probe_count; i++)
    {
        const BakeReflectionProbe* probe = &result->reflection_probes[i];
        put_u32(&s, probe->key);
        put(&s, probe->position, sizeof(probe->position));
        put(&s, probe->box_min, sizeof(probe->box_min));
        put(&s, probe->box_max, sizeof(probe->box_max));
        put(&s, &probe->blend, sizeof(probe->blend));
        put_u32(&s, (uint32_t)probe->width);
        put_u32(&s, (uint32_t)probe->height);
        put(&s, probe->pixels, (size_t)probe->width * (size_t)probe->height * 4 * sizeof(uint16_t));
    }

    put_u32(&s, (uint32_t)result->probes_cover);
    put_u32(&s, (uint32_t)result->crowd_count);

    for (int i = 0; i < result->crowd_count; i++)
    {
        const BakeCrowdLightmaps* crowd = &result->crowds[i];
        put_u32(&s, crowd->key);
        put_u32(&s, (uint32_t)crowd->vertex_count);
        put_u32(&s, (uint32_t)crowd->count);
        put_u32(&s, crowd->uvs != NULL);

        if (crowd->uvs)
        {
            put(&s, crowd->uvs, sizeof(float) * 2 * (size_t)crowd->vertex_count);
            put(&s, crowd->rects, sizeof(uint16_t) * 4 * (size_t)crowd->vertex_count);
            put(&s, crowd->lights, sizeof(BakeCrowdLight) * (size_t)crowd->count);
        }
    }

    put_u32(&s, (uint32_t)result->crowd_group_count);
    put(&s, result->crowd_groups, sizeof(BakeCrowdGroup) * (size_t)result->crowd_group_count);

    int saved = SDL_SaveFile(path, s.data, s.size);
    SDL_free(s.data);

    if (!saved)
    {
        printf("Could not save the baked lighting '%s': %s\n", path, SDL_GetError());
    }

    return saved;
}

// BakeProbeVolume, as files before PIRBAKE3 have it.
typedef struct
{
    const void* data;
    uint32_t size;
    float origin[3];
    float cell_size;
    int cells[3];
    uint32_t offsets[3];
} OldProbeVolume;

static int valid_probe_volume(const BakeProbeVolume* volume)
{
    uint64_t roots = 1;

    for (int a = 0; a < 3; a++)
    {
        if (volume->cells[a] < 1 || volume->cells[a] > MAX_BRICKS)
        {
            return 0;
        }

        roots = SDL_min(roots * (uint64_t)volume->cells[a], (uint64_t)MAX_BRICKS + 1);
    }

    return volume->levels >= 1 && volume->levels <= BAKE_MAX_PROBE_LEVELS && volume->spacing > 0.0f && volume->size <= (1u << 30) &&
        roots <= MAX_BRICKS && volume->blocks_offset == roots * 8u && volume->probes_offset >= volume->blocks_offset && volume->probes_offset <= volume->size;
}

// An array as the file has it. NULL if it's cut short.
static void* get_array(Stream* s, int count, size_t size)
{
    if (s->failed || count < 0 || (size_t)count > (s->size - s->read) / size)
    {
        s->failed = 1;
        return NULL;
    }

    void* data = SDL_malloc(size * (size_t)SDL_max(1, count));
    get(s, data, size * (size_t)count);
    return data;
}

static void load_crowds(Stream* s, BakeResult* result)
{
    int count = (int)get_u32(s);

    if (s->failed || count < 0 || (size_t)count > (s->size - s->read) / 16)
    {
        s->failed = 1;
        return;
    }

    result->crowds = SDL_calloc((size_t)SDL_max(1, count), sizeof(BakeCrowdLightmaps));
    result->crowd_count = count;

    for (int i = 0; i < count && !s->failed; i++)
    {
        BakeCrowdLightmaps* crowd = &result->crowds[i];
        crowd->key = get_u32(s);
        crowd->vertex_count = (int32_t)get_u32(s);
        crowd->count = (int32_t)get_u32(s);

        if (get_u32(s))
        {
            crowd->uvs = get_array(s, crowd->vertex_count, sizeof(float) * 2);
            crowd->rects = get_array(s, crowd->vertex_count, sizeof(uint16_t) * 4);
            crowd->lights = get_array(s, crowd->count, sizeof(BakeCrowdLight));
        }

        for (int p = 0; p < crowd->count && crowd->lights; p++)
        {
            s->failed |= crowd->lights[p].page != BAKE_NO_PAGE && crowd->lights[p].page >= result->page_count;
        }
    }

    int group_count = (int)get_u32(s);
    result->crowd_groups = get_array(s, group_count, sizeof(BakeCrowdGroup));
    result->crowd_group_count = s->failed ? 0 : group_count;

    for (int i = 0; i < result->crowd_group_count && !s->failed; i++)
    {
        const BakeCrowdGroup* group = &result->crowd_groups[i];
        s->failed = group->crowd < 0 || group->crowd >= count || group->first < 0 || group->count < 0 ||
            group->first > result->crowds[group->crowd].count - group->count;
    }
}

BakeResult* bake_load(const char* path)
{
    Stream s;
    SDL_zero(s);
    s.data = SDL_LoadFile(path, &s.size);

    if (!s.data)
    {
        return NULL;
    }

    char magic[8];
    get(&s, magic, 8);

    int version = s.failed ? 0 : SDL_memcmp(magic, FILE_MAGIC, 8) == 0 ? 5 : SDL_memcmp(magic, FILE_MAGIC_V4, 8) == 0 ? 4 :
        SDL_memcmp(magic, FILE_MAGIC_V3, 8) == 0 ? 3 : SDL_memcmp(magic, FILE_MAGIC_V2, 8) == 0 ? 2 : SDL_memcmp(magic, FILE_MAGIC_V1, 8) == 0 ? 1 : 0;

    if (version == 0)
    {
        SDL_free(s.data);
        return NULL;
    }

    BakeResult* result = SDL_calloc(1, sizeof(BakeResult));
    result->page_size = (int)get_u32(&s);
    result->page_count = (int)get_u32(&s);

    size_t page_bytes = (size_t)result->page_count * (size_t)result->page_size * (size_t)result->page_size * 4 * sizeof(uint16_t);

    if (result->page_size <= 0 || result->page_size > 8192 || result->page_count < 0 || result->page_count > 256)
    {
        s.failed = 1;
    }
    else
    {
        result->pages = SDL_malloc(SDL_max(page_bytes, 1));
        get(&s, result->pages, page_bytes);
    }

    result->object_count = s.failed ? 0 : (int)get_u32(&s);

    if (result->object_count < 0 || result->object_count > 1 << 20)
    {
        s.failed = 1;
        result->object_count = 0;
    }

    result->objects = SDL_calloc((size_t)SDL_max(1, result->object_count), sizeof(BakeObjectEntry));

    for (int i = 0; i < result->object_count && !s.failed; i++)
    {
        BakeObjectEntry* entry = &result->objects[i];
        entry->key = get_u32(&s);
        entry->vertex_count = (int)get_u32(&s);

        // Version 1 : one page for the whole object, -1 for none.
        int part_count = (int)get_u32(&s);
        int single_page = part_count;

        if (version == 1)
        {
            part_count = single_page >= 0 ? 1 : 0;
        }

        if (part_count < 0 || part_count > (1 << 16) || entry->vertex_count < 0 || entry->vertex_count >= (1 << 26))
        {
            s.failed = 1;
            break;
        }

        if (part_count > 0)
        {
            entry->part_count = part_count;
            entry->part_pages = SDL_malloc(sizeof(int) * (size_t)part_count);

            if (version == 1)
            {
                entry->part_pages[0] = single_page;
            }
            else
            {
                get(&s, entry->part_pages, sizeof(int) * (size_t)part_count);
            }

            entry->uvs = SDL_malloc(sizeof(float) * 2 * (size_t)SDL_max(1, entry->vertex_count));
            get(&s, entry->uvs, sizeof(float) * 2 * (size_t)entry->vertex_count);

            if (version >= 4 && get_u32(&s))
            {
                entry->rects = SDL_malloc(sizeof(uint16_t) * 4 * (size_t)SDL_max(1, entry->vertex_count));
                get(&s, entry->rects, sizeof(uint16_t) * 4 * (size_t)entry->vertex_count);
            }
        }
    }

    if (version >= 2 && !s.failed)
    {
        result->has_sun = (int)get_u32(&s);
        get(&s, result->sun_direction, sizeof(result->sun_direction));
    }

    result->has_probes = s.failed ? 0 : (int)get_u32(&s);

    if (result->has_probes && version < 3)
    {
        // Another layout : skipped, everything else in the file is still good.
        OldProbeVolume old;
        get(&s, &old, sizeof(old));
        s.failed |= old.size > s.size - s.read;
        s.read += s.failed ? 0 : old.size;
        result->has_probes = 0;
        printf("The baked lighting '%s' has probes in an older format : bake again to get them back.\n", path);
    }

    if (result->has_probes)
    {
        get(&s, &result->probes, sizeof(result->probes));

        if (!valid_probe_volume(&result->probes))
        {
            s.failed = 1;
        }
        else
        {
            result->probe_data = SDL_malloc(SDL_max(result->probes.size, 1u));
            get(&s, result->probe_data, result->probes.size);
        }
    }

    result->has_culling = s.failed ? 0 : (int)get_u32(&s);

    if (result->has_culling)
    {
        get(&s, result->culling_origin, sizeof(result->culling_origin));
        get(&s, &result->culling_cell, sizeof(result->culling_cell));
        get(&s, result->culling_cells, sizeof(result->culling_cells));
        result->culling_objects = (int)get_u32(&s);
        size_t bytes = (size_t)result->culling_cells[0] * (size_t)result->culling_cells[1] * (size_t)result->culling_cells[2] *
            (size_t)((result->culling_objects + 7) / 8);

        if (bytes > (1u << 28))
        {
            s.failed = 1;
        }
        else
        {
            result->culling_bits = SDL_malloc(SDL_max(bytes, 1));
            get(&s, result->culling_bits, bytes);
        }
    }

    // Reflection probes : files from before they existed simply end here.
    if (!s.failed && s.read < s.size)
    {
        int count = (int)get_u32(&s);

        if (count < 0 || count > 1024)
        {
            s.failed = 1;
        }

        result->reflection_probes = SDL_calloc((size_t)SDL_max(1, count), sizeof(BakeReflectionProbe));

        for (int i = 0; i < count && !s.failed; i++)
        {
            BakeReflectionProbe* probe = &result->reflection_probes[i];
            probe->key = get_u32(&s);
            get(&s, probe->position, sizeof(probe->position));
            get(&s, probe->box_min, sizeof(probe->box_min));
            get(&s, probe->box_max, sizeof(probe->box_max));
            get(&s, &probe->blend, sizeof(probe->blend));
            probe->width = (int)get_u32(&s);
            probe->height = (int)get_u32(&s);

            if (probe->width <= 0 || probe->height <= 0 || probe->width > 8192 || probe->height > 8192)
            {
                s.failed = 1;
                break;
            }

            size_t bytes = (size_t)probe->width * (size_t)probe->height * 4 * sizeof(uint16_t);
            uint16_t* pixels = SDL_malloc(bytes);
            get(&s, pixels, bytes);
            probe->pixels = pixels;
            result->reflection_probe_count = i + 1;
        }
    }

    // As do those from before the volumes : their probes are all around the scene.
    result->probes_cover = 1;

    if (!s.failed && s.read < s.size)
    {
        result->probes_cover = get_u32(&s) != 0;
    }

    if (version >= 5 && !s.failed)
    {
        load_crowds(&s, result);
    }

    SDL_free(s.data);

    if (s.failed)
    {
        printf("The baked lighting '%s' is damaged : ignored.\n", path);
        bake_free(result);
        return NULL;
    }

    if (result->has_probes)
    {
        result->probes.data = result->probe_data;
    }

    return result;
}

BakeResult* bake_empty(void)
{
    BakeResult* result = SDL_calloc(1, sizeof(BakeResult));
    result->page_size = 256;
    result->objects = SDL_calloc(1, sizeof(BakeObjectEntry));
    result->pages = SDL_calloc(1, sizeof(uint16_t));
    return result;
}

void bake_set_reflection_probe(BakeResult* result, const BakeReflectionProbe* probe)
{
    int index = -1;

    for (int i = 0; i < result->reflection_probe_count; i++)
    {
        if (result->reflection_probes[i].key == probe->key)
        {
            index = i;
            SDL_free((void*)result->reflection_probes[i].pixels);
        }
    }

    if (index < 0)
    {
        result->reflection_probes = SDL_realloc(result->reflection_probes, sizeof(BakeReflectionProbe) * (size_t)(result->reflection_probe_count + 1));
        index = result->reflection_probe_count++;
    }

    size_t bytes = (size_t)probe->width * (size_t)probe->height * 4 * sizeof(uint16_t);
    uint16_t* pixels = SDL_malloc(bytes);
    SDL_memcpy(pixels, probe->pixels, bytes);
    result->reflection_probes[index] = *probe;
    result->reflection_probes[index].pixels = pixels;
}

typedef struct
{
    const BakeProbeVolume* volume;
    const uint8_t* data;
    BakeProbePoint* probes;
    BakeProbeBrick* bricks;
    int probe_count;
    int brick_count;
} LayoutWalk;

static void walk_brick(LayoutWalk* walk, uint32_t brick, uint32_t block, const float corner[3], int level)
{
    const BakeProbeVolume* volume = walk->volume;
    float spacing = volume->spacing * (float)level_step[level];

    if (brick == BAKE_NO_BRICK || volume->probes_offset + ((uint64_t)brick + 1) * BAKE_BRICK_PROBES * BAKE_PROBE_BYTES > volume->size)
    {
        return;
    }

    // Its probes around the intervals that no finer brick covers.
    uint8_t used[BAKE_BRICK_PROBES] = { 0 };
    int any_used = 0;

    for (int i = 0; i < BAKE_BRICK_CHILDREN; i++)
    {
        int cell[3] = { i % 3, i / 3 % 3, i / 9 };
        uint64_t reference = volume->blocks_offset + ((uint64_t)block * BAKE_BRICK_CHILDREN + (uint64_t)i) * 8u;

        if (level > 0 && block != BAKE_NO_BRICK && reference + 8u <= volume->probes_offset)
        {
            uint32_t child[2];
            SDL_memcpy(child, walk->data + reference, sizeof(child));

            if (child[0] != BAKE_NO_BRICK)
            {
                const float position[3] = { corner[0] + (float)cell[0] * spacing, corner[1] + (float)cell[1] * spacing, corner[2] + (float)cell[2] * spacing };
                walk_brick(walk, child[0], child[1], position, level - 1);
                continue;
            }
        }

        for (int c = 0; c < 8; c++)
        {
            used[((cell[2] + (c >> 2)) * 4 + cell[1] + ((c >> 1) & 1)) * 4 + cell[0] + (c & 1)] = 1;
        }

        any_used = 1;
    }

    if (!any_used)
    {
        return;
    }

    if (walk->bricks)
    {
        BakeProbeBrick* out = &walk->bricks[walk->brick_count];
        SDL_memcpy(out->corner, corner, sizeof(out->corner));
        out->level = (uint32_t)level;
    }

    walk->brick_count++;

    for (int p = 0; p < BAKE_BRICK_PROBES; p++)
    {
        if (!used[p])
        {
            continue;
        }

        if (walk->probes)
        {
            BakeProbePoint* out = &walk->probes[walk->probe_count];
            out->position[0] = corner[0] + (float)(p % 4) * spacing;
            out->position[1] = corner[1] + (float)(p / 4 % 4) * spacing;
            out->position[2] = corner[2] + (float)(p / 16) * spacing;
            out->probe = (brick * BAKE_BRICK_PROBES + (uint32_t)p) | (uint32_t)level << 30;
        }

        walk->probe_count++;
    }
}

int bake_probe_layout(const BakeResult* result, BakeProbePoint* out_probes, int* out_probe_count, BakeProbeBrick* out_bricks, int* out_brick_count)
{
    *out_probe_count = 0;
    *out_brick_count = 0;

    if (!result->has_probes)
    {
        return 0;
    }

    const BakeProbeVolume* volume = &result->probes;
    LayoutWalk walk = { volume, result->probe_data, out_probes, out_bricks, 0, 0 };
    float size = volume->spacing * (float)level_step[volume->levels];

    for (int c = 0; c < volume->cells[0] * volume->cells[1] * volume->cells[2]; c++)
    {
        int cell[3] = { c % volume->cells[0], c / volume->cells[0] % volume->cells[1], c / (volume->cells[0] * volume->cells[1]) };
        float corner[3];
        uint32_t reference[2];

        for (int a = 0; a < 3; a++)
        {
            corner[a] = volume->origin[a] + (float)cell[a] * size;
        }

        SDL_memcpy(reference, result->probe_data + (size_t)c * 8, sizeof(reference));
        walk_brick(&walk, reference[0], reference[1], corner, volume->levels - 1);
    }

    *out_probe_count = walk.probe_count;
    *out_brick_count = walk.brick_count;
    return 1;
}

