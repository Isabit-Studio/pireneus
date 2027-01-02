#include "terrain/terrain.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#include "terrain/terrain_plants.h"

#define CELLS TERRAIN_CHUNK_CELLS
#define DEG_TO_RAD (SDL_PI_F / 180.0f)

// --- Making one ---------------------------------------------------------------------------------------

static const uint8_t ground_weight[TERRAIN_LAYERS] = { 255, 0, 0, 0 };
static SDL_AtomicInt last_id;

Terrain* terrain_create(int kind, float voxel_size, const int chunks[3])
{
    int count = 1;

    for (int axis = 0; axis < 3; axis++)
    {
        if (chunks[axis] < 1 || chunks[axis] > TERRAIN_MAX_AXIS)
        {
            printf("A terrain can't have %d chunks along an axis : %d at most.\n", chunks[axis], TERRAIN_MAX_AXIS);
            return NULL;
        }

        count *= chunks[axis];
    }

    if (count > TERRAIN_MAX_CHUNKS || !(voxel_size > 0.0f))
    {
        printf("A terrain can't have %d chunks : %d at most.\n", count, TERRAIN_MAX_CHUNKS);
        return NULL;
    }

    Terrain* terrain = SDL_calloc(1, sizeof(Terrain));
    TerrainChunk* data = SDL_calloc((size_t)count, sizeof(TerrainChunk));

    if (!terrain || !data)
    {
        SDL_free(terrain);
        SDL_free(data);
        return NULL;
    }

    terrain->kind = SDL_clamp(kind, 0, TERRAIN_KIND_COUNT - 1);
    terrain->voxel_size = voxel_size;
    terrain->data = data;
    terrain->revision = 1;
    terrain->plants_revision = 1;
    terrain->id = (uint32_t)SDL_AddAtomicInt(&last_id, 1) + 1u;
    terrain->auto_cliffs = 1;
    terrain->cliff_angle = 38.0f;
    terrain->cliff_blend = 14.0f;
    terrain->lod_distance = 4.0f;

    for (int axis = 0; axis < 3; axis++)
    {
        terrain->chunks[axis] = chunks[axis];
        terrain->origin[axis] = (float)(chunks[axis] * CELLS) * 0.5f;
    }

    for (int i = 0; i < count; i++)
    {
        data[i].distance = TERRAIN_DISTANCE_MAX;
        data[i].revision = 1;
        data[i].plants_revision = 1;
        SDL_memcpy(data[i].weight, ground_weight, sizeof(ground_weight));
    }

    terrain_default_layers(terrain);
    return terrain;
}

void terrain_default_layers(Terrain* terrain)
{
    static const TerrainLayer defaults[TERRAIN_LAYERS] = {
        { "", { 0.090f, 0.125f, 0.040f }, 0.95f, 4.0f, 0.8f },  // grass
        { "", { 0.150f, 0.135f, 0.120f }, 0.85f, 6.0f, 0.8f },  // rock
        { "", { 0.380f, 0.300f, 0.190f }, 0.95f, 4.0f, 0.5f },  // sand
        { "", { 0.800f, 0.830f, 0.880f }, 0.70f, 6.0f, 0.15f }  // snow
    };

    SDL_memcpy(terrain->layers, defaults, sizeof(defaults));
}

static void free_chunk(TerrainChunk* chunk)
{
    SDL_free(chunk->distances);
    SDL_free(chunk->weights);
    SDL_free(chunk->plants);
    chunk->distances = NULL;
    chunk->weights = NULL;
    chunk->plants = NULL;
    chunk->plant_count = chunk->plant_capacity = 0;
}

void terrain_destroy(Terrain* terrain)
{
    if (!terrain)
    {
        return;
    }

    for (int i = 0; i < terrain_chunk_count(terrain); i++)
    {
        free_chunk(&terrain->data[i]);
    }

    SDL_free(terrain->data);
    SDL_free(terrain);
}

// --- Where things are ---------------------------------------------------------------------------------

int terrain_chunk_count(const Terrain* terrain)
{
    return terrain->chunks[0] * terrain->chunks[1] * terrain->chunks[2];
}

int terrain_chunk_index(const Terrain* terrain, int x, int y, int z)
{
    if (x < 0 || y < 0 || z < 0 || x >= terrain->chunks[0] || y >= terrain->chunks[1] || z >= terrain->chunks[2])
    {
        return -1;
    }

    return (z * terrain->chunks[1] + y) * terrain->chunks[0] + x;
}

void terrain_chunk_position(const Terrain* terrain, int chunk, int out[3])
{
    out[0] = chunk % terrain->chunks[0];
    out[1] = (chunk / terrain->chunks[0]) % terrain->chunks[1];
    out[2] = chunk / (terrain->chunks[0] * terrain->chunks[1]);
}

void terrain_size(const Terrain* terrain, int out[3])
{
    for (int axis = 0; axis < 3; axis++)
    {
        out[axis] = terrain->chunks[axis] * CELLS;
    }
}

Vec3 terrain_to_voxels(const Terrain* terrain, Vec3 p)
{
    float s = 1.0f / terrain->voxel_size;
    return vec3(p.x * s + terrain->origin[0], p.y * s + terrain->origin[1], p.z * s + terrain->origin[2]);
}

Vec3 terrain_to_local(const Terrain* terrain, Vec3 p)
{
    float s = terrain->voxel_size;
    return vec3((p.x - terrain->origin[0]) * s, (p.y - terrain->origin[1]) * s, (p.z - terrain->origin[2]) * s);
}

void terrain_bounds(const Terrain* terrain, float out[6])
{
    for (int axis = 0; axis < 3; axis++)
    {
        out[axis] = -terrain->origin[axis] * terrain->voxel_size;
        out[axis + 3] = ((float)(terrain->chunks[axis] * CELLS) - terrain->origin[axis]) * terrain->voxel_size;
    }
}

void terrain_chunk_bounds(const Terrain* terrain, int chunk, float out[6])
{
    int position[3];
    terrain_chunk_position(terrain, chunk, position);

    for (int axis = 0; axis < 3; axis++)
    {
        out[axis] = ((float)(position[axis] * CELLS) - terrain->origin[axis]) * terrain->voxel_size;
        out[axis + 3] = out[axis] + (float)CELLS * terrain->voxel_size;
    }
}

Vec3 terrain_up(const Terrain* terrain, Vec3 local)
{
    return terrain->kind == TERRAIN_PLANET && vec3_dot(local, local) > 1e-12f ? vec3_normalize(local) : vec3(0.0f, 1.0f, 0.0f);
}

// --- Reading it ---------------------------------------------------------------------------------------

static int cell_index(int x, int y, int z)
{
    return (z * CELLS + y) * CELLS + x;
}

static const TerrainChunk* chunk_of(const Terrain* terrain, int* x, int* y, int* z)
{
    *x = SDL_clamp(*x, 0, terrain->chunks[0] * CELLS - 1);
    *y = SDL_clamp(*y, 0, terrain->chunks[1] * CELLS - 1);
    *z = SDL_clamp(*z, 0, terrain->chunks[2] * CELLS - 1);

    const TerrainChunk* chunk = &terrain->data[((*z / CELLS) * terrain->chunks[1] + *y / CELLS) * terrain->chunks[0] + *x / CELLS];
    *x %= CELLS;
    *y %= CELLS;
    *z %= CELLS;
    return chunk;
}

int terrain_sample(const Terrain* terrain, int x, int y, int z)
{
    const TerrainChunk* chunk = chunk_of(terrain, &x, &y, &z);
    return chunk->distances ? chunk->distances[cell_index(x, y, z)] : chunk->distance;
}

static const uint8_t* weights_at(const Terrain* terrain, int x, int y, int z)
{
    const TerrainChunk* chunk = chunk_of(terrain, &x, &y, &z);
    return chunk->weights ? &chunk->weights[cell_index(x, y, z) * TERRAIN_LAYERS] : chunk->weight;
}

void terrain_read(const Terrain* terrain, const int first[3], const int count[3], int step, int16_t* out)
{
    int size[3];
    terrain_size(terrain, size);

    for (int k = 0; k < count[2]; k++)
    {
        int z = SDL_clamp(first[2] + k * step, 0, size[2] - 1);

        for (int j = 0; j < count[1]; j++)
        {
            int y = SDL_clamp(first[1] + j * step, 0, size[1] - 1);
            const TerrainChunk* row = &terrain->data[((z / CELLS) * terrain->chunks[1] + y / CELLS) * terrain->chunks[0]];
            int offset = cell_index(0, y % CELLS, z % CELLS);

            for (int i = 0; i < count[0]; i++)
            {
                int x = SDL_clamp(first[0] + i * step, 0, size[0] - 1);
                const TerrainChunk* chunk = &row[x / CELLS];
                *out++ = chunk->distances ? chunk->distances[offset + x % CELLS] : chunk->distance;
            }
        }
    }
}

// In voxels, between the eight samples around.
static float interpolate(const Terrain* terrain, Vec3 p)
{
    float fx = SDL_floorf(p.x), fy = SDL_floorf(p.y), fz = SDL_floorf(p.z);
    const int first[3] = { (int)fx, (int)fy, (int)fz };
    const int count[3] = { 2, 2, 2 };
    int16_t s[8];
    terrain_read(terrain, first, count, 1, s);

    float u = p.x - fx, v = p.y - fy, w = p.z - fz;
    float a = (float)s[0] + (float)(s[1] - s[0]) * u;
    float b = (float)s[2] + (float)(s[3] - s[2]) * u;
    float c = (float)s[4] + (float)(s[5] - s[4]) * u;
    float d = (float)s[6] + (float)(s[7] - s[6]) * u;
    float e = a + (b - a) * v;
    float f = c + (d - c) * v;
    return (e + (f - e) * w) / (float)TERRAIN_DISTANCE_ONE;
}

float terrain_distance(const Terrain* terrain, Vec3 local)
{
    return interpolate(terrain, terrain_to_voxels(terrain, local)) * terrain->voxel_size;
}

static Vec3 gradient(const Terrain* terrain, Vec3 p)
{
    return vec3(
        interpolate(terrain, vec3(p.x + 1.0f, p.y, p.z)) - interpolate(terrain, vec3(p.x - 1.0f, p.y, p.z)),
        interpolate(terrain, vec3(p.x, p.y + 1.0f, p.z)) - interpolate(terrain, vec3(p.x, p.y - 1.0f, p.z)),
        interpolate(terrain, vec3(p.x, p.y, p.z + 1.0f)) - interpolate(terrain, vec3(p.x, p.y, p.z - 1.0f)));
}

Vec3 terrain_normal(const Terrain* terrain, Vec3 local)
{
    Vec3 g = gradient(terrain, terrain_to_voxels(terrain, local));
    return vec3_dot(g, g) > 1e-10f ? vec3_normalize(g) : terrain_up(terrain, local);
}

void terrain_weights(const Terrain* terrain, Vec3 p, float out[TERRAIN_LAYERS])
{
    float fx = SDL_floorf(p.x), fy = SDL_floorf(p.y), fz = SDL_floorf(p.z);
    float u = p.x - fx, v = p.y - fy, w = p.z - fz;
    float sum = 0.0f;

    for (int l = 0; l < TERRAIN_LAYERS; l++)
    {
        out[l] = 0.0f;
    }

    for (int i = 0; i < 8; i++)
    {
        int dx = i & 1, dy = (i >> 1) & 1, dz = i >> 2;
        float weight = (dx ? u : 1.0f - u) * (dy ? v : 1.0f - v) * (dz ? w : 1.0f - w);
        const uint8_t* weights = weights_at(terrain, (int)fx + dx, (int)fy + dy, (int)fz + dz);

        for (int l = 0; l < TERRAIN_LAYERS; l++)
        {
            out[l] += weight * (float)weights[l];
            sum += weight * (float)weights[l];
        }
    }

    for (int l = 0; l < TERRAIN_LAYERS; l++)
    {
        out[l] = sum > 0.0f ? out[l] / sum : l == 0 ? 1.0f : 0.0f;
    }
}

void terrain_surface_weights(const Terrain* terrain, Vec3 voxels, Vec3 normal, float out[TERRAIN_LAYERS])
{
    terrain_weights(terrain, voxels, out);

    if (!terrain->auto_cliffs)
    {
        return;
    }

    Vec3 up = terrain_up(terrain, terrain_to_local(terrain, voxels));
    float flat = SDL_cosf(SDL_clamp(terrain->cliff_angle, 0.0f, 180.0f) * DEG_TO_RAD);
    float steep = SDL_cosf(SDL_clamp(terrain->cliff_angle + SDL_max(terrain->cliff_blend, 0.1f), 0.1f, 180.0f) * DEG_TO_RAD);
    float t = SDL_clamp((flat - vec3_dot(normal, up)) / SDL_max(flat - steep, 1e-4f), 0.0f, 1.0f);
    float cliff = t * t * (3.0f - 2.0f * t);

    for (int l = 0; l < TERRAIN_LAYERS; l++)
    {
        out[l] = out[l] * (1.0f - cliff) + (l == TERRAIN_LAYER_CLIFF ? cliff : 0.0f);
    }
}

int terrain_raycast(const Terrain* terrain, Vec3 origin, Vec3 direction, float max_distance, float* out_distance, Vec3* out_normal)
{
    float bounds[6];
    terrain_bounds(terrain, bounds);
    float from = 0.0f;
    float to = max_distance;

    for (int axis = 0; axis < 3; axis++)
    {
        float o = (&origin.x)[axis];
        float d = (&direction.x)[axis];

        if (SDL_fabsf(d) < 1e-9f)
        {
            if (o < bounds[axis] || o > bounds[axis + 3])
            {
                return 0;
            }

            continue;
        }

        float a = (bounds[axis] - o) / d;
        float b = (bounds[axis + 3] - o) / d;
        from = SDL_max(from, SDL_min(a, b));
        to = SDL_min(to, SDL_max(a, b));
    }

    if (from >= to)
    {
        return 0;
    }

    // As far as the distance says there's nothing, but no more than half of it : sculpting leaves them approximate.
    float voxel = terrain->voxel_size;
    float previous = from;
    float t = from;
    float d = terrain_distance(terrain, vec3_add(origin, vec3_scale(direction, t)));

    if (d <= 0.0f)
    {
        // Already in the ground : where a plain is cut, the ray enters by its side. From inside, there's nothing to see.
        if (from <= 0.0f)
        {
            return 0;
        }
    }

    while (d > 0.0f)
    {
        previous = t;
        t += SDL_max(d * 0.5f, voxel * 0.2f);

        if (t > to)
        {
            return 0;
        }

        d = terrain_distance(terrain, vec3_add(origin, vec3_scale(direction, t)));
    }

    float low = previous;
    float high = t;

    for (int i = 0; i < 12; i++)
    {
        float middle = (low + high) * 0.5f;

        if (terrain_distance(terrain, vec3_add(origin, vec3_scale(direction, middle))) > 0.0f)
        {
            low = middle;
        }
        else
        {
            high = middle;
        }
    }

    if (out_distance)
    {
        *out_distance = high;
    }

    if (out_normal)
    {
        *out_normal = terrain_normal(terrain, vec3_add(origin, vec3_scale(direction, high)));
    }

    return 1;
}

// --- Writing it ---------------------------------------------------------------------------------------

int terrain_open_chunk(Terrain* terrain, int index, int with_weights)
{
    TerrainChunk* chunk = &terrain->data[index];

    if (!chunk->distances)
    {
        chunk->distances = SDL_malloc(sizeof(int16_t) * TERRAIN_CHUNK_SAMPLES);

        if (!chunk->distances)
        {
            return 0;
        }

        for (int i = 0; i < TERRAIN_CHUNK_SAMPLES; i++)
        {
            chunk->distances[i] = chunk->distance;
        }
    }

    if (with_weights && !chunk->weights)
    {
        chunk->weights = SDL_malloc(TERRAIN_LAYERS * TERRAIN_CHUNK_SAMPLES);

        if (!chunk->weights)
        {
            return 0;
        }

        for (int i = 0; i < TERRAIN_CHUNK_SAMPLES; i++)
        {
            SDL_memcpy(&chunk->weights[i * TERRAIN_LAYERS], chunk->weight, TERRAIN_LAYERS);
        }
    }

    return 1;
}

void terrain_compact_chunk(Terrain* terrain, int index)
{
    TerrainChunk* chunk = &terrain->data[index];
    int same = chunk->distances != NULL;

    for (int i = 1; same && i < TERRAIN_CHUNK_SAMPLES; i++)
    {
        same = chunk->distances[i] == chunk->distances[0];
    }

    if (same)
    {
        chunk->distance = chunk->distances[0];
        SDL_free(chunk->distances);
        chunk->distances = NULL;
    }

    same = chunk->weights != NULL;

    for (int i = 1; same && i < TERRAIN_CHUNK_SAMPLES; i++)
    {
        same = SDL_memcmp(&chunk->weights[i * TERRAIN_LAYERS], chunk->weights, TERRAIN_LAYERS) == 0;
    }

    if (same)
    {
        SDL_memcpy(chunk->weight, chunk->weights, TERRAIN_LAYERS);
        SDL_free(chunk->weights);
        chunk->weights = NULL;
    }
}

// The chunks whose mesh reads samples of [lo, hi] (voxels, included) : a cell before a chunk and one after it, of the
// coarsest level, and the samples around those for their normals.
static void touch_samples(Terrain* terrain, const int lo[3], const int hi[3])
{
    const int margin = 16;
    int first[3];
    int last[3];

    for (int axis = 0; axis < 3; axis++)
    {
        first[axis] = SDL_clamp((lo[axis] - margin) / CELLS, 0, terrain->chunks[axis] - 1);
        last[axis] = SDL_clamp((hi[axis] + margin) / CELLS, 0, terrain->chunks[axis] - 1);
    }

    for (int z = first[2]; z <= last[2]; z++)
    {
        for (int y = first[1]; y <= last[1]; y++)
        {
            for (int x = first[0]; x <= last[0]; x++)
            {
                terrain->data[terrain_chunk_index(terrain, x, y, z)].revision++;
            }
        }
    }

    terrain->revision++;
}

void terrain_touch_chunk(Terrain* terrain, int chunk)
{
    int position[3];
    terrain_chunk_position(terrain, chunk, position);
    const int lo[3] = { position[0] * CELLS, position[1] * CELLS, position[2] * CELLS };
    const int hi[3] = { lo[0] + CELLS - 1, lo[1] + CELLS - 1, lo[2] + CELLS - 1 };
    touch_samples(terrain, lo, hi);
}

void terrain_touch(Terrain* terrain)
{
    for (int i = 0; i < terrain_chunk_count(terrain); i++)
    {
        terrain->data[i].revision++;
    }

    terrain->revision++;
}

// What a border's sample may be : ground under a plain, air over it, and all around what floats. A plain goes on to its
// sides, where it's cut.
static int close_sample(const Terrain* terrain, int x, int y, int z, int distance)
{
    int size[3];
    terrain_size(terrain, size);

    if (terrain->kind == TERRAIN_FLAT)
    {
        return y == 0 ? SDL_min(distance, -TERRAIN_DISTANCE_ONE) : y == size[1] - 1 ? SDL_max(distance, TERRAIN_DISTANCE_ONE) : distance;
    }

    int border = x == 0 || y == 0 || z == 0 || x == size[0] - 1 || y == size[1] - 1 || z == size[2] - 1;
    return border ? SDL_max(distance, TERRAIN_DISTANCE_ONE) : distance;
}

void terrain_close_borders(Terrain* terrain, int index)
{
    TerrainChunk* chunk = &terrain->data[index];
    int position[3];
    int inside = 1;
    terrain_chunk_position(terrain, index, position);

    for (int axis = 0; axis < 3; axis++)
    {
        inside &= position[axis] > 0 && position[axis] < terrain->chunks[axis] - 1;
    }

    if (inside || (!chunk->distances && !terrain_open_chunk(terrain, index, 0)))
    {
        return;
    }

    for (int z = 0; z < CELLS; z++)
    {
        for (int y = 0; y < CELLS; y++)
        {
            for (int x = 0; x < CELLS; x++)
            {
                int16_t* d = &chunk->distances[cell_index(x, y, z)];
                *d = (int16_t)close_sample(terrain, position[0] * CELLS + x, position[1] * CELLS + y, position[2] * CELLS + z, *d);
            }
        }
    }
}

// --- Undoing it ---------------------------------------------------------------------------------------

static int copy_bytes(const void* from, size_t size, void** out)
{
    *out = from ? SDL_malloc(size) : NULL;

    if (*out)
    {
        SDL_memcpy(*out, from, size);
    }

    return !from || *out;
}

static int copy_samples(const TerrainChunk* from, TerrainChunk* out)
{
    void* distances;
    void* weights;
    int copied = copy_bytes(from->distances, sizeof(int16_t) * TERRAIN_CHUNK_SAMPLES, &distances);
    copied &= copy_bytes(from->weights, TERRAIN_LAYERS * TERRAIN_CHUNK_SAMPLES, &weights);

    if (!copied)
    {
        SDL_free(distances);
        SDL_free(weights);
        return 0;
    }

    out->distances = distances;
    out->weights = weights;
    out->distance = from->distance;
    SDL_memcpy(out->weight, from->weight, sizeof(out->weight));
    return 1;
}

void terrain_remember_chunk(const Terrain* terrain, TerrainPatch* patch, int index, int only_plants)
{
    const TerrainChunk* chunk = &terrain->data[index];

    for (int i = 0; patch && i < patch->count; i++)
    {
        TerrainPatchChunk* known = &patch->chunks[i];

        if (known->chunk == index)
        {
            // Only its plants were changed until now : its samples are still what they were.
            if (known->only_plants && !only_plants && copy_samples(chunk, &known->before))
            {
                known->only_plants = 0;
            }

            return;
        }
    }

    if (!patch)
    {
        return;
    }

    if (patch->count == patch->capacity)
    {
        int capacity = SDL_max(16, patch->capacity * 2);
        TerrainPatchChunk* grown = SDL_realloc(patch->chunks, sizeof(TerrainPatchChunk) * (size_t)capacity);

        if (!grown)
        {
            return;
        }

        patch->chunks = grown;
        patch->capacity = capacity;
    }

    TerrainPatchChunk* added = &patch->chunks[patch->count];
    void* plants;
    SDL_zerop(added);
    added->chunk = index;
    added->only_plants = only_plants;

    if (!copy_bytes(chunk->plant_count > 0 ? chunk->plants : NULL, sizeof(TerrainPlant) * (size_t)chunk->plant_count, &plants))
    {
        return;
    }

    added->before.plants = plants;
    added->before.plant_count = added->before.plant_capacity = chunk->plant_count;

    if (!only_plants && !copy_samples(chunk, &added->before))
    {
        free_chunk(&added->before);
        return;
    }

    patch->count++;
}

static void swap_plants(TerrainChunk* a, TerrainChunk* b)
{
    TerrainPlant* plants = a->plants;
    int count = a->plant_count;
    int capacity = a->plant_capacity;
    a->plants = b->plants;
    a->plant_count = b->plant_count;
    a->plant_capacity = b->plant_capacity;
    b->plants = plants;
    b->plant_count = count;
    b->plant_capacity = capacity;
}

void terrain_swap_patch(Terrain* terrain, TerrainPatch* patch)
{
    for (int i = 0; i < patch->count; i++)
    {
        TerrainPatchChunk* changed = &patch->chunks[i];

        if (changed->chunk < 0 || changed->chunk >= terrain_chunk_count(terrain))
        {
            continue;
        }

        TerrainChunk* chunk = &terrain->data[changed->chunk];

        if (chunk->plant_count > 0 || changed->before.plant_count > 0)
        {
            swap_plants(chunk, &changed->before);
            chunk->plants_revision++;
            terrain->plants_revision++;
        }

        if (changed->only_plants)
        {
            continue;
        }

        // The revisions only go up : whoever made a mesh sees that it's no longer that one.
        TerrainChunk before = changed->before;
        changed->before.distances = chunk->distances;
        changed->before.weights = chunk->weights;
        changed->before.distance = chunk->distance;
        SDL_memcpy(changed->before.weight, chunk->weight, sizeof(chunk->weight));
        chunk->distances = before.distances;
        chunk->weights = before.weights;
        chunk->distance = before.distance;
        SDL_memcpy(chunk->weight, before.weight, sizeof(chunk->weight));
        terrain_touch_chunk(terrain, changed->chunk);
    }
}

void terrain_free_patch(TerrainPatch* patch)
{
    for (int i = 0; i < patch->count; i++)
    {
        free_chunk(&patch->chunks[i].before);
    }

    SDL_free(patch->chunks);
    SDL_zerop(patch);
}

size_t terrain_patch_size(const TerrainPatch* patch)
{
    size_t size = 0;

    for (int i = 0; i < patch->count; i++)
    {
        size += sizeof(TerrainPatchChunk);
        size += patch->chunks[i].before.distances ? sizeof(int16_t) * TERRAIN_CHUNK_SAMPLES : 0;
        size += patch->chunks[i].before.weights ? TERRAIN_LAYERS * TERRAIN_CHUNK_SAMPLES : 0;
        size += sizeof(TerrainPlant) * (size_t)patch->chunks[i].before.plant_count;
    }

    return size;
}

// --- Brushes ------------------------------------------------------------------------------------------

static float hash_noise(int x, int y, int z, uint32_t seed)
{
    uint32_t h = (uint32_t)x * 0x8DA6B343u ^ (uint32_t)y * 0xD8163841u ^ (uint32_t)z * 0xCB1AB31Fu ^ seed * 0x9E3779B9u;
    h = (h ^ (h >> 15)) * 0x2C1B3C6Du;
    h = (h ^ (h >> 12)) * 0x297A2D39u;
    return (float)((h ^ (h >> 15)) & 0xFFFFFFu) / (float)0x7FFFFF - 1.0f;
}

static float smooth_noise(Vec3 p, uint32_t seed)
{
    float fx = SDL_floorf(p.x), fy = SDL_floorf(p.y), fz = SDL_floorf(p.z);
    float u = p.x - fx, v = p.y - fy, w = p.z - fz;
    float sum = 0.0f;
    u = u * u * (3.0f - 2.0f * u);
    v = v * v * (3.0f - 2.0f * v);
    w = w * w * (3.0f - 2.0f * w);

    for (int i = 0; i < 8; i++)
    {
        int dx = i & 1, dy = (i >> 1) & 1, dz = i >> 2;
        sum += (dx ? u : 1.0f - u) * (dy ? v : 1.0f - v) * (dz ? w : 1.0f - w) * hash_noise((int)fx + dx, (int)fy + dy, (int)fz + dz, seed);
    }

    return sum;
}

// A box of samples being changed, with those around it.
typedef struct
{
    int first[3];
    int count[3];
    int16_t* values;
} Box;

static int box_index(const Box* box, int x, int y, int z)
{
    return (z * box->count[1] + y) * box->count[0] + x;
}

// Sculpting moves the surface, and leaves the samples farther from it as they were : the next strokes would find a
// second surface there. This brings them back to no more than a voxel farther than their neighbors. Those right next to
// the surface stay as they are, as it would move.
static void repair_distances(Box* box)
{
    const int strides[3] = { 1, box->count[0], box->count[0] * box->count[1] };

    for (int pass = 0; pass < 2; pass++)
    {
        int step = pass == 0 ? 1 : -1;

        for (int k = 1; k < box->count[2] - 1; k++)
        {
            for (int j = 1; j < box->count[1] - 1; j++)
            {
                for (int i = 1; i < box->count[0] - 1; i++)
                {
                    int index = pass == 0 ? box_index(box, i, j, k) :
                        box_index(box, box->count[0] - 1 - i, box->count[1] - 1 - j, box->count[2] - 1 - k);
                    int d = box->values[index];
                    int inside = d < 0;
                    int magnitude = inside ? -d : d;
                    int nearest = TERRAIN_DISTANCE_MAX;
                    int at_surface = 0;

                    for (int axis = 0; axis < 3; axis++)
                    {
                        int before = box->values[index - strides[axis] * step];
                        int after = box->values[index + strides[axis] * step];
                        at_surface |= (before < 0) != inside || (after < 0) != inside;
                        nearest = SDL_min(nearest, SDL_min(SDL_abs(before), SDL_abs(after)));
                    }

                    if (!at_surface && magnitude > nearest + TERRAIN_DISTANCE_ONE)
                    {
                        magnitude = nearest + TERRAIN_DISTANCE_ONE;
                        box->values[index] = (int16_t)(inside ? -magnitude : magnitude);
                    }
                }
            }
        }
    }
}

// 1 at the brush's center, 0 from its edge on.
static float brush_weight(float distance, float radius, float falloff)
{
    float from = radius * (1.0f - SDL_clamp(falloff, 0.0f, 1.0f));

    if (distance >= radius)
    {
        return 0.0f;
    }

    if (distance <= from)
    {
        return 1.0f;
    }

    float t = 1.0f - (distance - from) / SDL_max(radius - from, 1e-6f);
    return t * t * (3.0f - 2.0f * t);
}

static int paint(Terrain* terrain, const TerrainBrush* brush, Vec3 center, float radius, const int lo[3], const int hi[3], TerrainPatch* patch)
{
    int layer = SDL_clamp(brush->layer, 0, TERRAIN_LAYERS - 1);
    int changed = 0;

    for (int cz = lo[2] / CELLS; cz <= hi[2] / CELLS; cz++)
    {
        for (int cy = lo[1] / CELLS; cy <= hi[1] / CELLS; cy++)
        {
            for (int cx = lo[0] / CELLS; cx <= hi[0] / CELLS; cx++)
            {
                int index = terrain_chunk_index(terrain, cx, cy, cz);
                TerrainChunk* chunk = &terrain->data[index];

                // All air, or all ground : there's nothing to see there.
                if (!chunk->distances)
                {
                    continue;
                }

                terrain_remember_chunk(terrain, patch, index, 0);

                if (!terrain_open_chunk(terrain, index, 1))
                {
                    return changed;
                }

                for (int z = SDL_max(lo[2], cz * CELLS); z <= SDL_min(hi[2], cz * CELLS + CELLS - 1); z++)
                {
                    for (int y = SDL_max(lo[1], cy * CELLS); y <= SDL_min(hi[1], cy * CELLS + CELLS - 1); y++)
                    {
                        for (int x = SDL_max(lo[0], cx * CELLS); x <= SDL_min(hi[0], cx * CELLS + CELLS - 1); x++)
                        {
                            float distance = vec3_length(vec3_sub(vec3((float)x, (float)y, (float)z), center));
                            float amount = brush_weight(distance, radius, brush->falloff) * SDL_clamp(brush->strength, 0.0f, 1.0f);
                            uint8_t* weights = &chunk->weights[cell_index(x % CELLS, y % CELLS, z % CELLS) * TERRAIN_LAYERS];

                            if (amount <= 0.0f || weights[layer] == 255)
                            {
                                continue;
                            }

                            // At least one step : a light brush would otherwise never get to the end. The others share
                            // what's left, in the same proportions ; what rounding loses goes to the painted layer.
                            int wanted = SDL_min(255, weights[layer] + SDL_max(1, (int)((float)(255 - weights[layer]) * amount + 0.5f)));
                            int others = 255 - weights[layer];
                            int left = 255 - wanted;
                            int sum = 0;

                            for (int l = 0; l < TERRAIN_LAYERS; l++)
                            {
                                if (l != layer)
                                {
                                    weights[l] = (uint8_t)(weights[l] * left / others);
                                    sum += weights[l];
                                }
                            }

                            weights[layer] = (uint8_t)(255 - sum);
                            changed = 1;
                        }
                    }
                }
            }
        }
    }

    return changed;
}

// The new distance of a sample, in voxels. `around` : the average of its neighbors'.
static float sculpt(const Terrain* terrain, const TerrainBrush* brush, Vec3 p, Vec3 center, float radius, float d, float around)
{
    float distance = vec3_length(vec3_sub(p, center));
    float weight = brush_weight(distance, radius, brush->falloff);
    float strength = brush->strength / terrain->voxel_size;
    float amount = SDL_clamp(brush->strength, 0.0f, 1.0f) * weight;

    switch (brush->mode)
    {
    case TERRAIN_BRUSH_RAISE:
        return d - strength * weight;

    case TERRAIN_BRUSH_NOISE:
    {
        // Two sizes of bumps, that don't depend on where the brush is : strokes add up to the same relief.
        float scale = 4.0f / SDL_max(radius, 4.0f);
        float noise = smooth_noise(vec3_scale(p, scale), brush->seed) * 0.7f + smooth_noise(vec3_scale(p, scale * 2.3f), brush->seed + 1) * 0.3f;
        return d - strength * weight * noise;
    }

    case TERRAIN_BRUSH_ADD:
        return SDL_min(d, distance - radius);

    case TERRAIN_BRUSH_DIG:
        return SDL_max(d, radius - distance);

    case TERRAIN_BRUSH_SMOOTH:
        return d + (around - d) * amount;

    case TERRAIN_BRUSH_FLATTEN:
    {
        Vec3 local = terrain_to_local(terrain, p);
        float height;

        if (terrain->kind == TERRAIN_PLANET && vec3_dot(brush->normal, brush->normal) < 1e-8f)
        {
            height = vec3_length(local) - vec3_length(brush->target);
        }
        else
        {
            Vec3 normal = vec3_dot(brush->normal, brush->normal) > 1e-8f ? vec3_normalize(brush->normal) : vec3(0.0f, 1.0f, 0.0f);
            height = vec3_dot(vec3_sub(local, brush->target), normal);
        }

        return d + (height / terrain->voxel_size - d) * amount;
    }

    default:
        return d;
    }
}

int terrain_apply_brush(Terrain* terrain, const TerrainBrush* brush, TerrainPatch* patch)
{
    Vec3 center = terrain_to_voxels(terrain, brush->center);
    float radius = SDL_max(brush->radius / terrain->voxel_size, 0.5f);
    int whole_ball = brush->mode == TERRAIN_BRUSH_ADD || brush->mode == TERRAIN_BRUSH_DIG;

    // A ball's distances change beyond its surface, and repair_distances() needs some room too.
    float reach = whole_ball ? radius + 3.0f : radius;
    int size[3];
    int lo[3];
    int hi[3];
    terrain_size(terrain, size);

    for (int axis = 0; axis < 3; axis++)
    {
        float c = (&center.x)[axis];

        if (!(c + reach >= 0.0f) || !(c - reach <= (float)(size[axis] - 1)))
        {
            return 0;
        }

        lo[axis] = SDL_clamp((int)SDL_floorf(c - reach), 0, size[axis] - 1);
        hi[axis] = SDL_clamp((int)SDL_ceilf(c + reach), 0, size[axis] - 1);
    }

    if (brush->mode == TERRAIN_BRUSH_PAINT)
    {
        int painted = paint(terrain, brush, center, radius, lo, hi, patch);

        if (painted)
        {
            touch_samples(terrain, lo, hi);
        }

        return painted;
    }

    // What's near is repaired too.
    const int margin = 6;
    Box box;
    size_t total = 1;

    for (int axis = 0; axis < 3; axis++)
    {
        box.first[axis] = lo[axis] - margin;
        box.count[axis] = hi[axis] - lo[axis] + 1 + margin * 2;
        total *= (size_t)box.count[axis];
    }

    int16_t* before = SDL_malloc(sizeof(int16_t) * total);
    box.values = SDL_malloc(sizeof(int16_t) * total);

    if (!before || !box.values)
    {
        SDL_free(before);
        SDL_free(box.values);
        return 0;
    }

    terrain_read(terrain, box.first, box.count, 1, before);
    SDL_memcpy(box.values, before, sizeof(int16_t) * total);

    const int strides[3] = { 1, box.count[0], box.count[0] * box.count[1] };

    for (int k = margin; k < box.count[2] - margin; k++)
    {
        for (int j = margin; j < box.count[1] - margin; j++)
        {
            for (int i = margin; i < box.count[0] - margin; i++)
            {
                int index = box_index(&box, i, j, k);
                int d = before[index];

                // So far from the ground that the distance isn't known : what pushes the surface can't tell where it
                // would be. repair_distances() has them follow.
                if (!whole_ball && SDL_abs(d) >= TERRAIN_DISTANCE_MAX && brush->mode != TERRAIN_BRUSH_FLATTEN)
                {
                    continue;
                }

                int around = 0;

                for (int axis = 0; axis < 3; axis++)
                {
                    around += before[index - strides[axis]] + before[index + strides[axis]];
                }

                Vec3 p = vec3((float)(box.first[0] + i), (float)(box.first[1] + j), (float)(box.first[2] + k));
                float value = sculpt(terrain, brush, p, center, radius, (float)d / (float)TERRAIN_DISTANCE_ONE,
                    (float)around / (float)(6 * TERRAIN_DISTANCE_ONE)) * (float)TERRAIN_DISTANCE_ONE;
                int rounded = (int)SDL_floorf(SDL_clamp(value, (float)-TERRAIN_DISTANCE_MAX, (float)TERRAIN_DISTANCE_MAX) + 0.5f);
                box.values[index] = (int16_t)close_sample(terrain, box.first[0] + i, box.first[1] + j, box.first[2] + k, rounded);
            }
        }
    }

    repair_distances(&box);

    int changed = 0;
    int from[3];
    int to[3];

    for (int axis = 0; axis < 3; axis++)
    {
        from[axis] = SDL_max(box.first[axis] + 1, 0);
        to[axis] = SDL_min(box.first[axis] + box.count[axis] - 2, size[axis] - 1);
    }

    for (int cz = from[2] / CELLS; cz <= to[2] / CELLS; cz++)
    {
        for (int cy = from[1] / CELLS; cy <= to[1] / CELLS; cy++)
        {
            for (int cx = from[0] / CELLS; cx <= to[0] / CELLS; cx++)
            {
                int index = terrain_chunk_index(terrain, cx, cy, cz);
                int opened = 0;

                for (int z = SDL_max(from[2], cz * CELLS); z <= SDL_min(to[2], cz * CELLS + CELLS - 1); z++)
                {
                    for (int y = SDL_max(from[1], cy * CELLS); y <= SDL_min(to[1], cy * CELLS + CELLS - 1); y++)
                    {
                        int first_x = SDL_max(from[0], cx * CELLS);
                        int last_x = SDL_min(to[0], cx * CELLS + CELLS - 1);
                        int row = box_index(&box, first_x - box.first[0], y - box.first[1], z - box.first[2]);
                        size_t row_size = sizeof(int16_t) * (size_t)(last_x - first_x + 1);

                        if (SDL_memcmp(&box.values[row], &before[row], row_size) == 0)
                        {
                            continue;
                        }

                        if (!opened)
                        {
                            terrain_remember_chunk(terrain, patch, index, 0);
                            opened = terrain_open_chunk(terrain, index, 0);

                            if (!opened)
                            {
                                continue;
                            }
                        }

                        SDL_memcpy(&terrain->data[index].distances[cell_index(first_x % CELLS, y % CELLS, z % CELLS)], &box.values[row], row_size);
                        changed = 1;
                    }
                }
            }
        }
    }

    SDL_free(before);
    SDL_free(box.values);

    if (changed)
    {
        touch_samples(terrain, from, to);
        terrain_settle_plants(terrain, from, to, patch);
    }

    return changed;
}

// --- Stored -------------------------------------------------------------------------------------------
// The settings, then each chunk : what it has, its values if they're the same everywhere, and its samples. Distances are
// stored as differences with the previous one : mostly the same small numbers, which compress several times better.

#define FILE_MAGIC 0x52455450u // "PTER"
#define FILE_VERSION 2u
#define FILE_VERSION_BEFORE_PLANTS 1u

typedef struct
{
    uint8_t* data;
    size_t size;
    size_t capacity;
    int failed;
} Writer;

static void write_bytes(Writer* writer, const void* data, size_t size)
{
    if (writer->size + size > writer->capacity)
    {
        size_t capacity = SDL_max(writer->capacity * 2, writer->size + size + 4096);
        uint8_t* grown = writer->failed ? NULL : SDL_realloc(writer->data, capacity);

        if (!grown)
        {
            writer->failed = 1;
            return;
        }

        writer->data = grown;
        writer->capacity = capacity;
    }

    SDL_memcpy(writer->data + writer->size, data, size);
    writer->size += size;
}

static void write_u32(Writer* writer, uint32_t value)
{
    value = SDL_Swap32LE(value);
    write_bytes(writer, &value, sizeof(value));
}

static void write_float(Writer* writer, float value)
{
    uint32_t bits;
    SDL_memcpy(&bits, &value, sizeof(bits));
    write_u32(writer, bits);
}

typedef struct
{
    const uint8_t* data;
    size_t size;
    size_t position;
    int failed;
} Reader;

static const uint8_t* read_bytes(Reader* reader, size_t size)
{
    if (reader->failed || size > reader->size - reader->position)
    {
        reader->failed = 1;
        return NULL;
    }

    const uint8_t* data = reader->data + reader->position;
    reader->position += size;
    return data;
}

static uint32_t read_u32(Reader* reader)
{
    const uint8_t* data = read_bytes(reader, 4);
    return data ? (uint32_t)data[0] | (uint32_t)data[1] << 8 | (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24 : 0;
}

static float read_float(Reader* reader)
{
    uint32_t bits = read_u32(reader);
    float value;
    SDL_memcpy(&value, &bits, sizeof(value));
    return value == value ? value : 0.0f;
}

static void write_plant_type(Writer* w, const TerrainPlantType* type)
{
    write_bytes(w, type->name, sizeof(type->name));
    write_bytes(w, type->model, sizeof(type->model));
    write_bytes(w, type->material, sizeof(type->material));
    write_bytes(w, type->impostor, sizeof(type->impostor));
    write_float(w, type->impostor_distance);
    write_float(w, type->draw_distance);
    write_u32(w, (type->casts_shadows ? 1u : 0u) | (type->no_lightmaps ? 2u : 0u));
    write_float(w, type->density);
    write_float(w, type->scale[0]);
    write_float(w, type->scale[1]);
    write_float(w, type->tilt);
    write_float(w, type->align);
    write_float(w, type->slope[0]);
    write_float(w, type->slope[1]);
    write_u32(w, type->layers);
    write_float(w, type->sink);
    write_u32(w, (uint32_t)type->collision);
    write_float(w, type->trunk_radius);
    write_float(w, type->trunk_height);
}

static void write_plants(Writer* w, const TerrainChunk* chunk)
{
    write_u32(w, (uint32_t)chunk->plant_count);

    for (int i = 0; i < chunk->plant_count; i++)
    {
        const TerrainPlant* plant = &chunk->plants[i];
        write_float(w, plant->position[0]);
        write_float(w, plant->position[1]);
        write_float(w, plant->position[2]);
        write_float(w, plant->scale);
        write_u32(w, (uint32_t)(uint16_t)plant->up[0] | (uint32_t)(uint16_t)plant->up[1] << 16);
        write_u32(w, (uint32_t)(uint16_t)plant->up[2] | (uint32_t)plant->turn << 16);
        write_u32(w, plant->type);
    }
}

void* terrain_serialize(const Terrain* terrain, size_t* out_size)
{
    Writer w;
    SDL_zero(w);

    write_u32(&w, FILE_MAGIC);
    write_u32(&w, FILE_VERSION);
    write_u32(&w, (uint32_t)terrain->kind);
    write_float(&w, terrain->voxel_size);

    for (int axis = 0; axis < 3; axis++)
    {
        write_u32(&w, (uint32_t)terrain->chunks[axis]);
        write_float(&w, terrain->origin[axis]);
    }

    for (int l = 0; l < TERRAIN_LAYERS; l++)
    {
        const TerrainLayer* layer = &terrain->layers[l];
        write_bytes(&w, layer->material, sizeof(layer->material));
        write_float(&w, layer->color[0]);
        write_float(&w, layer->color[1]);
        write_float(&w, layer->color[2]);
        write_float(&w, layer->roughness);
        write_float(&w, layer->size);
        write_float(&w, layer->variation);
    }

    write_u32(&w, (uint32_t)terrain->auto_cliffs);
    write_float(&w, terrain->cliff_angle);
    write_float(&w, terrain->cliff_blend);
    write_float(&w, terrain->lod_distance);
    write_float(&w, terrain->gravity);
    write_float(&w, terrain->gravity_radius);

    const TerrainGeneration* g = &terrain->generation;
    write_u32(&w, g->seed);
    write_float(&w, g->size);
    write_float(&w, g->height);
    write_float(&w, g->depth);
    write_float(&w, g->feature_size);
    write_u32(&w, (uint32_t)g->octaves);
    write_float(&w, g->roughness);
    write_float(&w, g->ridges);
    write_float(&w, g->caves);
    write_float(&w, g->low);
    write_float(&w, g->high);

    for (int t = 0; t < TERRAIN_MAX_PLANT_TYPES; t++)
    {
        write_plant_type(&w, &terrain->plant_types[t]);
    }

    for (int c = 0; c < terrain_chunk_count(terrain); c++)
    {
        const TerrainChunk* chunk = &terrain->data[c];
        write_u32(&w, (chunk->distances ? 1u : 0u) | (chunk->weights ? 2u : 0u) | (uint32_t)(uint16_t)chunk->distance << 16);
        write_bytes(&w, chunk->weight, TERRAIN_LAYERS);

        if (chunk->distances)
        {
            // The low bytes, then the high ones, that are nearly all the same.
            static const int planes = 2;
            uint8_t bytes[CELLS * CELLS];

            for (int plane = 0; plane < planes; plane++)
            {
                uint16_t previous = 0;

                for (int i = 0; i < TERRAIN_CHUNK_SAMPLES; i++)
                {
                    uint16_t value = (uint16_t)chunk->distances[i];
                    uint16_t difference = (uint16_t)(value - previous);
                    previous = value;
                    bytes[i % (CELLS * CELLS)] = (uint8_t)(difference >> (8 * plane));

                    if (i % (CELLS * CELLS) == CELLS * CELLS - 1)
                    {
                        write_bytes(&w, bytes, sizeof(bytes));
                    }
                }
            }
        }

        if (chunk->weights)
        {
            write_bytes(&w, chunk->weights, TERRAIN_LAYERS * TERRAIN_CHUNK_SAMPLES);
        }

        write_plants(&w, chunk);
    }

    if (w.failed)
    {
        SDL_free(w.data);
        return NULL;
    }

    *out_size = w.size;
    return w.data;
}

static void read_text(Reader* reader, char* out, size_t size)
{
    const uint8_t* text = read_bytes(reader, size);

    if (text)
    {
        SDL_memcpy(out, text, size);
        out[size - 1] = '\0';
    }
}

static void read_plant_type(Reader* r, TerrainPlantType* type)
{
    read_text(r, type->name, sizeof(type->name));
    read_text(r, type->model, sizeof(type->model));
    read_text(r, type->material, sizeof(type->material));
    read_text(r, type->impostor, sizeof(type->impostor));
    type->impostor_distance = read_float(r);
    type->draw_distance = read_float(r);
    uint32_t flags = read_u32(r);
    type->casts_shadows = (flags & 1u) != 0;
    type->no_lightmaps = (flags & 2u) != 0;
    type->density = read_float(r);
    type->scale[0] = read_float(r);
    type->scale[1] = read_float(r);
    type->tilt = read_float(r);
    type->align = read_float(r);
    type->slope[0] = read_float(r);
    type->slope[1] = read_float(r);
    type->layers = read_u32(r);
    type->sink = read_float(r);
    type->collision = (int)read_u32(r);
    type->trunk_radius = read_float(r);
    type->trunk_height = read_float(r);
}

static int read_plants(Reader* r, TerrainChunk* chunk)
{
    enum { STORED_SIZE = 28 };
    uint32_t count = read_u32(r);

    if (r->failed || count > (r->size - r->position) / STORED_SIZE)
    {
        return 0;
    }

    chunk->plants = count > 0 ? SDL_calloc(count, sizeof(TerrainPlant)) : NULL;

    if (count > 0 && !chunk->plants)
    {
        return 0;
    }

    chunk->plant_count = chunk->plant_capacity = (int)count;

    for (uint32_t i = 0; i < count; i++)
    {
        TerrainPlant* plant = &chunk->plants[i];
        plant->position[0] = read_float(r);
        plant->position[1] = read_float(r);
        plant->position[2] = read_float(r);
        plant->scale = read_float(r);
        uint32_t a = read_u32(r);
        uint32_t b = read_u32(r);
        plant->up[0] = (int16_t)(uint16_t)a;
        plant->up[1] = (int16_t)(uint16_t)(a >> 16);
        plant->up[2] = (int16_t)(uint16_t)b;
        plant->turn = (uint16_t)(b >> 16);
        uint32_t type = read_u32(r);
        plant->type = (uint16_t)SDL_min(type, TERRAIN_MAX_PLANT_TYPES - 1);
    }

    return 1;
}

static int read_chunk(Reader* reader, TerrainChunk* chunk)
{
    uint32_t flags = read_u32(reader);
    const uint8_t* weight = read_bytes(reader, TERRAIN_LAYERS);

    if (!weight)
    {
        return 0;
    }

    chunk->distance = (int16_t)(uint16_t)(flags >> 16);
    SDL_memcpy(chunk->weight, weight, TERRAIN_LAYERS);

    if (flags & 1u)
    {
        const uint8_t* low = read_bytes(reader, TERRAIN_CHUNK_SAMPLES);
        const uint8_t* high = read_bytes(reader, TERRAIN_CHUNK_SAMPLES);
        chunk->distances = high ? SDL_malloc(sizeof(int16_t) * TERRAIN_CHUNK_SAMPLES) : NULL;

        if (!chunk->distances)
        {
            return 0;
        }

        uint16_t value = 0;

        for (int i = 0; i < TERRAIN_CHUNK_SAMPLES; i++)
        {
            value = (uint16_t)(value + (low[i] | high[i] << 8));
            chunk->distances[i] = (int16_t)value;
        }
    }

    if (flags & 2u)
    {
        const uint8_t* weights = read_bytes(reader, TERRAIN_LAYERS * TERRAIN_CHUNK_SAMPLES);
        chunk->weights = weights ? SDL_malloc(TERRAIN_LAYERS * TERRAIN_CHUNK_SAMPLES) : NULL;

        if (!chunk->weights)
        {
            return 0;
        }

        SDL_memcpy(chunk->weights, weights, TERRAIN_LAYERS * TERRAIN_CHUNK_SAMPLES);
    }

    return 1;
}

Terrain* terrain_deserialize(const void* data, size_t size)
{
    Reader r = { data, size, 0, 0 };

    uint32_t magic = read_u32(&r);
    uint32_t version = read_u32(&r);

    if (magic != FILE_MAGIC || (version != FILE_VERSION && version != FILE_VERSION_BEFORE_PLANTS))
    {
        return NULL;
    }

    int kind = (int)read_u32(&r);
    float voxel_size = read_float(&r);
    int chunks[3];
    float origin[3];

    for (int axis = 0; axis < 3; axis++)
    {
        chunks[axis] = (int)read_u32(&r);
        origin[axis] = read_float(&r);
    }

    Terrain* terrain = r.failed ? NULL : terrain_create(kind, voxel_size, chunks);

    if (!terrain)
    {
        return NULL;
    }

    SDL_memcpy(terrain->origin, origin, sizeof(origin));

    for (int l = 0; l < TERRAIN_LAYERS; l++)
    {
        TerrainLayer* layer = &terrain->layers[l];
        const uint8_t* material = read_bytes(&r, sizeof(layer->material));

        if (material)
        {
            SDL_memcpy(layer->material, material, sizeof(layer->material));
            layer->material[sizeof(layer->material) - 1] = '\0';
        }

        layer->color[0] = read_float(&r);
        layer->color[1] = read_float(&r);
        layer->color[2] = read_float(&r);
        layer->roughness = read_float(&r);
        layer->size = read_float(&r);
        layer->variation = read_float(&r);
    }

    terrain->auto_cliffs = (int)read_u32(&r);
    terrain->cliff_angle = read_float(&r);
    terrain->cliff_blend = read_float(&r);
    terrain->lod_distance = read_float(&r);
    terrain->gravity = read_float(&r);
    terrain->gravity_radius = read_float(&r);

    TerrainGeneration* g = &terrain->generation;
    g->seed = read_u32(&r);
    g->size = read_float(&r);
    g->height = read_float(&r);
    g->depth = read_float(&r);
    g->feature_size = read_float(&r);
    g->octaves = (int)read_u32(&r);
    g->roughness = read_float(&r);
    g->ridges = read_float(&r);
    g->caves = read_float(&r);
    g->low = read_float(&r);
    g->high = read_float(&r);

    for (int t = 0; version != FILE_VERSION_BEFORE_PLANTS && t < TERRAIN_MAX_PLANT_TYPES; t++)
    {
        read_plant_type(&r, &terrain->plant_types[t]);
    }

    for (int c = 0; c < terrain_chunk_count(terrain); c++)
    {
        if (!read_chunk(&r, &terrain->data[c]) || (version != FILE_VERSION_BEFORE_PLANTS && !read_plants(&r, &terrain->data[c])))
        {
            terrain_destroy(terrain);
            return NULL;
        }
    }

    return terrain;
}
