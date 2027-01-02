#include "terrain/terrain_generate.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#include "jobs/jobs.h"
#include "terrain/terrain_plants.h"

#define CELLS TERRAIN_CHUNK_CELLS
#define GRID (CELLS + 1) // one more on each axis, to know how fast the distance changes
#define MAX_DRAWN 2048   // chunks : each one takes a draw call, and a few of the GPU's descriptors

// --- Noise ----------------------------------------------------------------------------------------------

static uint32_t hash3(int x, int y, int z, uint32_t seed)
{
    uint32_t h = (uint32_t)x * 0x8DA6B343u ^ (uint32_t)y * 0xD8163841u ^ (uint32_t)z * 0xCB1AB31Fu ^ (seed * 0x9E3779B9u + 0x7F4A7C15u);
    h = (h ^ (h >> 15)) * 0x2C1B3C6Du;
    h = (h ^ (h >> 12)) * 0x297A2D39u;
    return h ^ (h >> 15);
}

static float corner(uint32_t hash, float x, float y, float z)
{
    // Perlin's twelve directions.
    switch (hash & 15u)
    {
    case 0: case 12: return x + y;
    case 1: case 13: return -x + y;
    case 2: return x - y;
    case 3: return -x - y;
    case 4: return x + z;
    case 5: return -x + z;
    case 6: return x - z;
    case 7: return -x - z;
    case 8: return y + z;
    case 9: case 14: return -y + z;
    case 10: return y - z;
    default: return -y - z;
    }
}

static float mix(float a, float b, float t)
{
    return a + (b - a) * t;
}

// Gradient noise, from about -1 to 1.
static float noise3(Vec3 p, uint32_t seed)
{
    float fx = SDL_floorf(p.x), fy = SDL_floorf(p.y), fz = SDL_floorf(p.z);
    int ix = (int)fx, iy = (int)fy, iz = (int)fz;
    float x = p.x - fx, y = p.y - fy, z = p.z - fz;
    float u = x * x * x * (x * (x * 6.0f - 15.0f) + 10.0f);
    float v = y * y * y * (y * (y * 6.0f - 15.0f) + 10.0f);
    float w = z * z * z * (z * (z * 6.0f - 15.0f) + 10.0f);
    float n[8];

    for (int i = 0; i < 8; i++)
    {
        int dx = i & 1, dy = (i >> 1) & 1, dz = i >> 2;
        n[i] = corner(hash3(ix + dx, iy + dy, iz + dz, seed), x - (float)dx, y - (float)dy, z - (float)dz);
    }

    return mix(mix(mix(n[0], n[1], u), mix(n[2], n[3], u), v), mix(mix(n[4], n[5], u), mix(n[6], n[7], u), v), w);
}

static float smooth_step(float from, float to, float x)
{
    float t = SDL_clamp((x - from) / SDL_max(to - from, 1e-6f), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// The relief at a place, from about -0.5 to 1 : hills, or the crests of mountains where `ridges` asks for them, each
// octave twice as small as the last.
static float relief(const TerrainGeneration* g, Vec3 p)
{
    float frequency = 1.0f / SDL_max(g->feature_size, 0.1f);
    float amplitude = 1.0f;
    float total = 0.0f;
    float sum = 0.0f;
    float crest = 1.0f;

    // Bent by another noise : rivers and crests aren't straight.
    Vec3 q = vec3_scale(p, frequency * 0.7f);
    float bend = 0.35f / frequency;
    p = vec3_add(p, vec3(noise3(q, g->seed + 101) * bend, noise3(q, g->seed + 102) * bend, noise3(q, g->seed + 103) * bend));

    for (int octave = 0; octave < SDL_clamp(g->octaves, 1, 10); octave++)
    {
        float n = noise3(vec3_scale(p, frequency), g->seed + (uint32_t)octave);
        float ridge = 1.0f - SDL_fabsf(n) * 1.6f;
        ridge = SDL_max(ridge, 0.0f) * SDL_max(ridge, 0.0f) * crest;
        crest = SDL_clamp(ridge * 1.5f, 0.0f, 1.0f); // small crests only on the large ones
        sum += amplitude * mix(n, ridge * 1.5f - 0.5f, SDL_clamp(g->ridges, 0.0f, 1.0f));
        total += amplitude;
        amplitude *= SDL_clamp(g->roughness, 0.0f, 1.0f);
        frequency *= 2.03f;
    }

    return sum / total;
}

// How far outside the caves a point is, meters : tunnels, where two noises are both near 0.
static float cave_distance(const TerrainGeneration* g, Vec3 p)
{
    float size = SDL_max(g->feature_size * 0.35f, 4.0f);
    Vec3 q = vec3_scale(p, 1.0f / size);
    float a = noise3(q, g->seed + 201) + 0.35f * noise3(vec3_scale(q, 2.1f), g->seed + 203);
    float b = noise3(q, g->seed + 202) + 0.35f * noise3(vec3_scale(q, 2.1f), g->seed + 204);
    float width = 0.05f + 0.2f * SDL_clamp(g->caves, 0.0f, 1.0f);
    return (SDL_sqrtf(a * a + b * b) - width) * size * 0.7f;
}

// --- The three kinds ------------------------------------------------------------------------------------

typedef struct
{
    Terrain* terrain;
    const TerrainGeneration* g;
    SDL_AtomicInt failed;
} Generation;

// What only depends on the place seen from above, once per column.
typedef struct
{
    float top;
    float bottom;            // islands
} Column;

static Column column_at(const Terrain* terrain, const TerrainGeneration* g, float x, float z)
{
    Column column = { 0.0f, -1e30f };
    column.top = g->height > 0.0f ? g->height * relief(g, vec3(x, 0.0f, z)) : 0.0f;

    if (terrain->kind != TERRAIN_ISLAND)
    {
        return column;
    }

    // Its outline isn't a circle, its top goes down to its edge, and its underside hangs in points.
    float outline = 1.0f + 0.35f * noise3(vec3(x / g->size * 1.3f, 7.7f, z / g->size * 1.3f), g->seed + 301) +
        0.12f * noise3(vec3(x / g->size * 4.1f, 3.1f, z / g->size * 4.1f), g->seed + 302);
    float inside = outline * 0.85f - SDL_sqrtf(x * x + z * z) / g->size; // 0 at its edge
    float rock = 0.85f + 0.75f * noise3(vec3(x / g->feature_size * 1.7f, 1.3f, z / g->feature_size * 1.7f), g->seed + 303) +
        0.35f * noise3(vec3(x / g->feature_size * 5.3f, 4.9f, z / g->feature_size * 5.3f), g->seed + 304);
    column.top = column.top * smooth_step(0.0f, 0.35f, inside) + g->height * 0.15f * smooth_step(0.0f, 0.12f, inside);
    column.bottom = inside > 0.0f ? -g->depth * SDL_max(rock, 0.25f) * SDL_powf(inside / 0.85f, 0.85f) - g->depth * 0.06f * smooth_step(0.0f, 0.1f, inside) : -inside * g->size;
    return column;
}

// Meters from the ground, more or less : negative inside.
static float distance_at(const Terrain* terrain, const TerrainGeneration* g, Vec3 p, const Column* column)
{
    float d;

    if (terrain->kind == TERRAIN_PLANET)
    {
        float r = vec3_length(p);
        float band = g->height * 1.3f + (float)TERRAIN_BAND * terrain->voxel_size * 2.0f;
        float altitude = r - g->size;

        if (SDL_fabsf(altitude) < band && r > 1e-3f && g->height > 0.0f)
        {
            altitude -= g->height * relief(g, vec3_scale(p, g->size / r));
        }

        d = altitude;
    }
    else
    {
        d = SDL_max(p.y - column->top, column->bottom - p.y);
    }

    if (g->caves > 0.0f && d < (float)TERRAIN_BAND * terrain->voxel_size)
    {
        d = SDL_max(d, -cave_distance(g, p));
    }

    return d;
}

static void fill_weights(const Terrain* terrain, const TerrainGeneration* g, Vec3 p, uint8_t out[TERRAIN_LAYERS])
{
    float altitude = terrain->kind == TERRAIN_PLANET ? vec3_length(p) - g->size : p.y;

    // Not the same height everywhere.
    altitude += noise3(vec3_scale(p, 3.0f / SDL_max(g->feature_size, 1.0f)), g->seed + 401) * SDL_max(g->height, 1.0f) * 0.12f;
    float blend = SDL_max(g->height * 0.06f, terrain->voxel_size);
    float low = terrain->kind == TERRAIN_ISLAND && p.y < -g->depth * 0.2f ? 0.0f : 1.0f - smooth_step(g->low - blend, g->low + blend, altitude);
    float high = smooth_step(g->high - blend, g->high + blend, altitude);
    int l = (int)(low * 255.0f + 0.5f);
    int h = (int)(high * 255.0f + 0.5f);
    h = SDL_min(h, 255 - l);

    out[TERRAIN_LAYER_GROUND] = (uint8_t)(255 - l - h);
    out[TERRAIN_LAYER_CLIFF] = 0;
    out[TERRAIN_LAYER_LOW] = (uint8_t)l;
    out[TERRAIN_LAYER_HIGH] = (uint8_t)h;
}

static void generate_chunks(void* context, int begin, int end)
{
    Generation* generation = context;
    Terrain* terrain = generation->terrain;
    const TerrainGeneration* g = generation->g;
    float* raw = SDL_malloc(sizeof(float) * GRID * GRID * GRID);
    Column* columns = SDL_malloc(sizeof(Column) * GRID * GRID);

    for (int index = begin; raw && columns && index < end; index++)
    {
        int position[3];
        terrain_chunk_position(terrain, index, position);
        const int first[3] = { position[0] * CELLS, position[1] * CELLS, position[2] * CELLS };
        float limit = (float)TERRAIN_BAND * terrain->voxel_size;

        for (int z = 0; terrain->kind != TERRAIN_PLANET && z < GRID; z++)
        {
            for (int x = 0; x < GRID; x++)
            {
                Vec3 p = terrain_to_local(terrain, vec3((float)(first[0] + x), 0.0f, (float)(first[2] + z)));
                columns[z * GRID + x] = column_at(terrain, g, p.x, p.z);
            }
        }

        int all_air = 1;
        int all_ground = 1;

        for (int z = 0; z < GRID; z++)
        {
            for (int y = 0; y < GRID; y++)
            {
                for (int x = 0; x < GRID; x++)
                {
                    Vec3 p = terrain_to_local(terrain, vec3((float)(first[0] + x), (float)(first[1] + y), (float)(first[2] + z)));
                    float d = distance_at(terrain, g, p, &columns[z * GRID + x]);
                    raw[(z * GRID + y) * GRID + x] = d;

                    // Divided by how fast it changes, below : this far, it stays out of reach.
                    all_air &= d > limit * 8.0f;
                    all_ground &= d < -limit * 8.0f;
                }
            }
        }

        TerrainChunk* chunk = &terrain->data[index];

        if (all_air || all_ground)
        {
            chunk->distance = (int16_t)(all_air ? TERRAIN_DISTANCE_MAX : -TERRAIN_DISTANCE_MAX);
            terrain_close_borders(terrain, index);
            terrain_compact_chunk(terrain, index);
            continue;
        }

        if (!terrain_open_chunk(terrain, index, 1))
        {
            SDL_SetAtomicInt(&generation->failed, 1);
            break;
        }

        for (int z = 0; z < CELLS; z++)
        {
            for (int y = 0; y < CELLS; y++)
            {
                for (int x = 0; x < CELLS; x++)
                {
                    int from = (z * GRID + y) * GRID + x;
                    int to = (z * CELLS + y) * CELLS + x;
                    float d = raw[from];
                    float dx = raw[from + 1] - d, dy = raw[from + GRID] - d, dz = raw[from + GRID * GRID] - d;
                    float slope = SDL_sqrtf(dx * dx + dy * dy + dz * dz) / terrain->voxel_size;
                    float voxels = d / SDL_max(slope, 1.0f) / terrain->voxel_size;
                    chunk->distances[to] = (int16_t)SDL_floorf(SDL_clamp(voxels, (float)-TERRAIN_BAND, (float)TERRAIN_BAND) * (float)TERRAIN_DISTANCE_ONE + 0.5f);

                    Vec3 p = terrain_to_local(terrain, vec3((float)(first[0] + x), (float)(first[1] + y), (float)(first[2] + z)));
                    fill_weights(terrain, g, p, &chunk->weights[to * TERRAIN_LAYERS]);
                }
            }
        }

        terrain_close_borders(terrain, index);
        terrain_compact_chunk(terrain, index);
    }

    if (!raw || !columns)
    {
        SDL_SetAtomicInt(&generation->failed, 1);
    }

    SDL_free(raw);
    SDL_free(columns);
}

// --- What it's asked for ----------------------------------------------------------------------------------

void terrain_default_generation(int kind, TerrainGeneration* out)
{
    SDL_zerop(out);
    out->seed = 1;
    out->octaves = 5;
    out->roughness = 0.45f;

    switch (kind)
    {
    case TERRAIN_PLANET:
        out->size = 64.0f;
        out->height = 14.0f;
        out->depth = 0.0f;
        out->feature_size = 38.0f;
        out->ridges = 0.45f;
        out->low = -2.0f;
        out->high = 4.5f;
        break;

    case TERRAIN_ISLAND:
        out->size = 48.0f;
        out->height = 16.0f;
        out->depth = 44.0f;
        out->feature_size = 30.0f;
        out->ridges = 0.35f;
        out->low = -100.0f;
        out->high = 8.0f;
        break;

    default:
        out->size = 256.0f;
        out->height = 0.0f;
        out->depth = 24.0f;
        out->feature_size = 90.0f;
        out->ridges = 0.3f;
        out->low = -6.0f;
        out->high = 18.0f;
        break;
    }
}

float terrain_default_voxel_size(int kind)
{
    return kind == TERRAIN_ISLAND ? 0.75f : 1.0f;
}

// Room above and below, for the sculpting : how far the volume goes, meters from the origin.
static void find_reach(int kind, float voxel_size, const TerrainGeneration* g, float out_low[3], float out_high[3])
{
    float room = SDL_max(8.0f * voxel_size, g->height * 0.5f);

    for (int axis = 0; axis < 3; axis++)
    {
        float side = kind == TERRAIN_FLAT ? g->size * 0.5f : g->size + (kind == TERRAIN_PLANET ? g->height + room : g->size * 0.2f + room);
        out_low[axis] = -side;
        out_high[axis] = side;
    }

    if (kind == TERRAIN_FLAT)
    {
        out_low[1] = -g->depth - g->height * 0.5f;
        out_high[1] = g->height + SDL_max(room, 24.0f * voxel_size);
    }
    else if (kind == TERRAIN_ISLAND)
    {
        out_low[1] = -g->depth * 1.3f - room;
        out_high[1] = g->height * 1.2f + room;
    }
}

int terrain_generation_chunks(int kind, float voxel_size, const TerrainGeneration* g, int out_chunks[3], int* out_drawn)
{
    float low[3];
    float high[3];
    float side = (float)CELLS * voxel_size;
    double total = 1.0;
    int fits = 1;
    find_reach(kind, voxel_size, g, low, high);

    for (int axis = 0; axis < 3; axis++)
    {
        float wanted = SDL_ceilf((high[axis] - low[axis]) / side - 0.01f);
        out_chunks[axis] = (int)SDL_clamp(wanted, 1.0f, 100000.0f);
        fits &= out_chunks[axis] <= TERRAIN_MAX_AXIS;
        total *= (double)out_chunks[axis];
    }

    // The ground's surface in chunks, and those that it only cuts a corner of.
    float radius = g->size / side;
    double area = kind == TERRAIN_FLAT ? (double)out_chunks[0] * out_chunks[2] * (1.0 + (double)g->height / (double)side * 0.5) :
        kind == TERRAIN_PLANET ? 4.0 * 3.14159 * (double)(radius * radius) * 1.6 + 8.0 : 3.14159 * (double)(radius * radius) * 3.5 + 8.0;
    int drawn = (int)SDL_min(area * (1.0 + (double)g->caves), total);

    if (out_drawn)
    {
        *out_drawn = drawn;
    }

    return fits && total <= (double)TERRAIN_MAX_CHUNKS && drawn <= MAX_DRAWN;
}

Terrain* terrain_generate(int kind, float voxel_size, const TerrainGeneration* wanted)
{
    TerrainGeneration g = *wanted; // `wanted` may be the terrain's that's replaced
    int chunks[3];
    float low[3];
    float high[3];

    if (!(voxel_size > 0.0f) || !(g.size > 0.0f) || !terrain_generation_chunks(kind, voxel_size, &g, chunks, NULL))
    {
        printf("This terrain is too large : make it smaller, or its voxels larger.\n");
        return NULL;
    }

    g.feature_size = SDL_max(g.feature_size, voxel_size);
    Terrain* terrain = terrain_create(kind, voxel_size, chunks);

    if (!terrain)
    {
        return NULL;
    }

    find_reach(kind, voxel_size, &g, low, high);

    // The origin stays in the middle of what floats, and of a plain's sides ; upward, where the ground's level is.
    if (kind != TERRAIN_PLANET)
    {
        terrain->origin[1] = SDL_roundf(-low[1] / voxel_size);
    }

    // Half a voxel away from the samples : a flat ground would otherwise be exactly on some.
    terrain->origin[1] += kind == TERRAIN_FLAT ? 0.5f : 0.0f;

    if (kind == TERRAIN_PLANET)
    {
        terrain->gravity = 9.81f;
        terrain->gravity_radius = g.size * 2.5f;
    }

    terrain->generation = g;

    Generation generation = { terrain, &g, { 0 } };
    jobs_parallel_for(terrain_chunk_count(terrain), 4, generate_chunks, &generation);

    if (SDL_GetAtomicInt(&generation.failed))
    {
        printf("Could not generate the terrain : there's no memory left.\n");
        terrain_destroy(terrain);
        return NULL;
    }

    return terrain;
}

Terrain* terrain_regenerate(const Terrain* from, const TerrainGeneration* generation)
{
    Terrain* terrain = terrain_generate(from->kind, from->voxel_size, generation);

    if (!terrain)
    {
        return NULL;
    }

    SDL_memcpy(terrain->layers, from->layers, sizeof(terrain->layers));
    terrain->auto_cliffs = from->auto_cliffs;
    terrain->cliff_angle = from->cliff_angle;
    terrain->cliff_blend = from->cliff_blend;
    terrain->lod_distance = from->lod_distance;
    terrain->gravity = from->gravity;
    terrain->gravity_radius = from->gravity_radius;
    terrain_take_plants(terrain, from);
    return terrain;
}
