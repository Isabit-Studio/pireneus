// Baked lighting, read at runtime (bake_data.h) : lookups, and a compiled game's own copy of it.

#include "bake/bake_data.h"

#include <SDL3/SDL.h>

#include "bake/bake_data_internal.h"

uint32_t bake_key(const char* name)
{
    uint32_t hash = 2166136261u;

    for (const char* c = name; *c; c++)
    {
        hash = (hash ^ (uint8_t)*c) * 16777619u;
    }

    return hash;
}

void bake_free(BakeResult* result)
{
    if (!result)
    {
        return;
    }

    SDL_free(result->sorted);

    if (result->storage)
    {
        SDL_free(result->crowds);
        SDL_free(result->objects);
        SDL_free(result->storage);
        SDL_free(result);
        return;
    }

    for (int i = 0; i < result->object_count; i++)
    {
        SDL_free(result->objects[i].uvs);
        SDL_free(result->objects[i].rects);
        SDL_free(result->objects[i].part_pages);
    }

    for (int i = 0; i < result->crowd_count; i++)
    {
        SDL_free((void*)result->crowds[i].uvs);
        SDL_free((void*)result->crowds[i].rects);
        SDL_free((void*)result->crowds[i].lights);
    }

    SDL_free(result->crowds);
    SDL_free(result->crowd_groups);

    for (int i = 0; i < result->reflection_probe_count; i++)
    {
        SDL_free((void*)result->reflection_probes[i].pixels);
    }

    SDL_free(result->reflection_probes);
    SDL_free(result->objects);
    SDL_free(result->pages);
    SDL_free(result->probe_data);
    SDL_free(result->culling_bits);
    SDL_free(result);
}

uint32_t bake_id(const BakeResult* result)
{
    if (result->id != 0 || !result->pages)
    {
        return result->id | 1u;
    }

    // A part of the texels is enough : light that changes does it everywhere.
    size_t count = (size_t)result->page_count * (size_t)result->page_size * (size_t)result->page_size * 4;
    size_t step = SDL_max((size_t)1, count / 1000003) | 1;
    uint32_t hash = 2166136261u;

    for (size_t i = 0; i < count; i += step)
    {
        hash = (hash ^ result->pages[i]) * 16777619u;
    }

    ((BakeResult*)result)->id = hash | 1u;
    return result->id;
}

int bake_page_count(const BakeResult* result)
{
    return result->page_count;
}

int bake_page_size(const BakeResult* result)
{
    return result->page_size;
}

const uint16_t* bake_page_pixels(const BakeResult* result, int page)
{
    return &result->pages[(size_t)page * (size_t)result->page_size * (size_t)result->page_size * 4];
}

int bake_reflection_probe_count(const BakeResult* result)
{
    return result->reflection_probe_count;
}

const BakeReflectionProbe* bake_reflection_probe(const BakeResult* result, int index)
{
    return &result->reflection_probes[index];
}

static int SDLCALL compare_keys(void* user_data, const void* a, const void* b)
{
    const BakeObjectEntry* objects = user_data;
    uint32_t x = objects[*(const int*)a].key;
    uint32_t y = objects[*(const int*)b].key;
    return x < y ? -1 : x > y ? 1 : *(const int*)a - *(const int*)b;
}

int bake_object_count(const BakeResult* result)
{
    return result->object_count;
}

int bake_find_object(const BakeResult* result, uint32_t key)
{
    if (!result->sorted && result->object_count > 0)
    {
        int* sorted = SDL_malloc(sizeof(int) * (size_t)result->object_count);

        for (int i = 0; i < result->object_count; i++)
        {
            sorted[i] = i;
        }

        SDL_qsort_r(sorted, (size_t)result->object_count, sizeof(int), compare_keys, result->objects);
        ((BakeResult*)result)->sorted = sorted;
    }

    int lo = 0;
    int hi = result->object_count;

    while (lo < hi)
    {
        int middle = (lo + hi) / 2;

        if (result->objects[result->sorted[middle]].key < key)
        {
            lo = middle + 1;
        }
        else
        {
            hi = middle;
        }
    }

    return lo < result->object_count && result->objects[result->sorted[lo]].key == key ? result->sorted[lo] : -1;
}

int bake_object_lightmap(const BakeResult* result, int i, int vertex_count, const float** out_uvs, const int** out_part_pages,
    int* out_part_count)
{
    if (i < 0 || i >= result->object_count || !result->objects[i].uvs || result->objects[i].vertex_count != vertex_count)
    {
        return 0;
    }

    *out_uvs = result->objects[i].uvs;
    *out_part_pages = result->objects[i].part_pages;
    *out_part_count = result->objects[i].part_count;
    return 1;
}

const uint16_t* bake_object_lightmap_rects(const BakeResult* result, int i)
{
    return i >= 0 && i < result->object_count ? result->objects[i].rects : NULL;
}

int bake_crowd_count(const BakeResult* result)
{
    return result->crowd_count;
}

const BakeCrowdLightmaps* bake_crowd(const BakeResult* result, int index)
{
    return &result->crowds[index];
}

const BakeCrowdGroup* bake_find_crowd_group(const BakeResult* result, uint32_t key)
{
    int lo = 0;
    int hi = result->crowd_group_count;

    while (lo < hi)
    {
        int middle = (lo + hi) / 2;

        if (result->crowd_groups[middle].key < key)
        {
            lo = middle + 1;
        }
        else
        {
            hi = middle;
        }
    }

    return lo < result->crowd_group_count && result->crowd_groups[lo].key == key ? &result->crowd_groups[lo] : NULL;
}

int bake_sun_shadows(const BakeResult* result, float out_direction[3])
{
    if (!result->has_sun)
    {
        return 0;
    }

    SDL_memcpy(out_direction, result->sun_direction, sizeof(result->sun_direction));
    return 1;
}

int bake_probes_cover_scene(const BakeResult* result)
{
    return result->probes_cover;
}

int bake_probe_volume(const BakeResult* result, BakeProbeVolume* out_volume)
{
    if (!result->has_probes)
    {
        return 0;
    }

    *out_volume = result->probes;
    out_volume->data = result->probe_data;
    return 1;
}

int bake_culling_cell(const BakeResult* result, const float point[3])
{
    int cell[3];

    if (!result->has_culling)
    {
        return -1;
    }

    for (int a = 0; a < 3; a++)
    {
        cell[a] = (int)SDL_floorf((point[a] - result->culling_origin[a]) / result->culling_cell);

        if (cell[a] < 0 || cell[a] >= result->culling_cells[a])
        {
            return -1;
        }
    }

    return (cell[2] * result->culling_cells[1] + cell[1]) * result->culling_cells[0] + cell[0];
}

int bake_visible_from(const BakeResult* result, int cell, int object)
{
    if (cell < 0 || object < 0 || object >= result->culling_objects)
    {
        return 1;
    }

    const uint8_t* bits = &result->culling_bits[(size_t)cell * (size_t)((result->culling_objects + 7) / 8)];
    return (bits[object >> 3] >> (object & 7)) & 1;
}

// --- A compiled game's ----------------------------------------------------------------------------

BakeResult* bake_from_compiled(void* blob, size_t size)
{
    const BakeCompiledHeader* header = blob;

    if (!blob || size < sizeof(BakeCompiledHeader))
    {
        SDL_free(blob);
        return NULL;
    }

    BakeResult* result = SDL_calloc(1, sizeof(BakeResult));
    uint8_t* bytes = blob;
    result->storage = blob;
    result->page_size = header->page_size;
    result->page_count = header->page_count;
    result->id = header->id;
    result->object_count = header->object_count;
    result->has_sun = header->has_sun;
    SDL_memcpy(result->sun_direction, header->sun_direction, sizeof(result->sun_direction));
    result->has_probes = header->has_probes;
    result->probes = header->probes;
    result->probes.data = NULL;
    result->probes_cover = header->probes_cover;
    result->has_culling = header->has_culling;
    SDL_memcpy(result->culling_origin, header->culling_origin, sizeof(result->culling_origin));
    result->culling_cell = header->culling_cell;
    SDL_memcpy(result->culling_cells, header->culling_cells, sizeof(result->culling_cells));
    result->culling_objects = header->culling_objects;
    result->culling_bits = bytes + header->culling_offset;
    result->objects = SDL_calloc((size_t)SDL_max(1, header->object_count), sizeof(BakeObjectEntry));
    result->reflection_probe_count = header->reflection_probe_count;
    result->reflection_probes = (BakeReflectionProbe*)(bytes + header->reflection_probes_offset);

    const BakeCompiledObject* objects = (const BakeCompiledObject*)(bytes + header->objects_offset);

    for (int i = 0; i < header->object_count; i++)
    {
        BakeObjectEntry* entry = &result->objects[i];
        entry->key = objects[i].key;
        entry->vertex_count = objects[i].vertex_count;
        entry->part_count = objects[i].part_count;
        entry->part_pages = objects[i].part_count > 0 ? (int*)(bytes + objects[i].part_pages_offset) : NULL;
        entry->uvs = objects[i].part_count > 0 ? (float*)(bytes + objects[i].uvs_offset) : NULL;
        entry->rects = objects[i].rects_offset > 0 ? (uint16_t*)(bytes + objects[i].rects_offset) : NULL;
    }

    const BakeCompiledCrowd* crowds = (const BakeCompiledCrowd*)(bytes + header->crowds_offset);
    result->crowds = SDL_calloc((size_t)SDL_max(1, header->crowd_count), sizeof(BakeCrowdLightmaps));
    result->crowd_count = header->crowd_count;
    result->crowd_groups = (BakeCrowdGroup*)(bytes + header->crowd_groups_offset);
    result->crowd_group_count = header->crowd_group_count;

    for (int i = 0; i < header->crowd_count; i++)
    {
        BakeCrowdLightmaps* crowd = &result->crowds[i];
        int has_lightmaps = crowds[i].uvs_offset > 0;
        crowd->key = crowds[i].key;
        crowd->vertex_count = crowds[i].vertex_count;
        crowd->count = crowds[i].count;
        crowd->uvs = has_lightmaps ? (const float*)(bytes + crowds[i].uvs_offset) : NULL;
        crowd->rects = has_lightmaps ? (const uint16_t*)(bytes + crowds[i].rects_offset) : NULL;
        crowd->lights = has_lightmaps ? (const BakeCrowdLight*)(bytes + crowds[i].lights_offset) : NULL;
    }

    return result;
}
