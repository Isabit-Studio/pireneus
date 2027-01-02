#include "terrain/terrain_plants.h"

#include <SDL3/SDL.h>

#define CELLS TERRAIN_CHUNK_CELLS
#define DEG_TO_RAD (SDL_PI_F / 180.0f)
#define PACKING 0.8f     // places tried at random, no closer than this to each other, end up with a density of about 1
#define TRIES 6          // per plant that there's room for, at full strength : by then, nearly all of it is taken
#define ON_GROUND 0.01f  // voxels : closer to it, a plant is on the ground

void terrain_default_plant_type(TerrainPlantType* out)
{
    SDL_zerop(out);
    out->casts_shadows = 1;
    out->density = 4.0f;
    out->scale[0] = 0.8f;
    out->scale[1] = 1.25f;
    out->tilt = 3.0f;
    out->slope[1] = 35.0f;
    out->layers = (1u << TERRAIN_LAYERS) - 1u;
    out->collision = TERRAIN_PLANT_NO_COLLISION;
    out->trunk_radius = 0.3f;
    out->trunk_height = 4.0f;
}

int terrain_count_plants(const Terrain* terrain, int type)
{
    int count = 0;

    for (int c = 0; c < terrain_chunk_count(terrain); c++)
    {
        const TerrainChunk* chunk = &terrain->data[c];
        count += type < 0 ? chunk->plant_count : 0;

        for (int i = 0; type >= 0 && i < chunk->plant_count; i++)
        {
            count += chunk->plants[i].type == type;
        }
    }

    return count;
}

static uint32_t hash_bytes(uint32_t hash, const void* data, size_t size)
{
    const uint8_t* bytes = data;

    for (size_t i = 0; i < size; i++)
    {
        hash = (hash ^ bytes[i]) * 16777619u;
    }

    return hash;
}

uint32_t terrain_hash_plants(const Terrain* terrain, int chunk, int type)
{
    const TerrainChunk* plants = &terrain->data[chunk];
    const TerrainPlantType* kind = &terrain->plant_types[type];
    uint32_t hash = hash_bytes(2166136261u, kind->model, SDL_strlen(kind->model) + 1);
    int count = 0;
    hash = hash_bytes(hash, &kind->sink, sizeof(kind->sink));

    for (int i = 0; i < plants->plant_count; i++)
    {
        const TerrainPlant* plant = &plants->plants[i];

        if (plant->type == type)
        {
            hash = hash_bytes(hash, plant->position, sizeof(plant->position));
            hash = hash_bytes(hash, &plant->scale, sizeof(plant->scale));
            hash = hash_bytes(hash, plant->up, sizeof(plant->up));
            hash = hash_bytes(hash, &plant->turn, sizeof(plant->turn));
            count++;
        }
    }

    return count > 0 ? SDL_max(hash, 1u) : 0u;
}

uint32_t terrain_plants_bake_key(const char* object_name, int chunk, int type, uint32_t hash)
{
    const int32_t place[2] = { chunk, type };
    uint32_t key = hash_bytes(2166136261u, object_name, SDL_strlen(object_name) + 1);
    key = hash_bytes(key, place, sizeof(place));
    return hash_bytes(key, &hash, sizeof(hash));
}

float terrain_plant_spacing(const TerrainPlantType* type)
{
    return PACKING * 10.0f / SDL_sqrtf(SDL_max(type->density, 0.001f)); // the density is for 10 m x 10 m
}

// --- Where one stands ---------------------------------------------------------------------------------

static uint32_t next_random(uint32_t* state)
{
    *state += 0x9E3779B9u;
    uint32_t h = *state;
    h = (h ^ (h >> 16)) * 0x85EBCA6Bu;
    h = (h ^ (h >> 13)) * 0xC2B2AE35u;
    return h ^ (h >> 16);
}

static float next_float(uint32_t* state)
{
    return (float)(next_random(state) >> 8) / 16777216.0f;
}

void terrain_plant_rotation(const TerrainPlant* plant, float out[4])
{
    Vec3 up = vec3_normalize(vec3(plant->up[0], plant->up[1], plant->up[2]));
    float a[4] = { up.z, 0.0f, -up.x, 1.0f + up.y }; // the shortest way from +Y to `up`
    float length = SDL_sqrtf(a[0] * a[0] + a[2] * a[2] + a[3] * a[3]);

    // Upside down, at a planet's south pole : any way is as short.
    if (length < 1e-4f)
    {
        a[0] = length = 1.0f;
        a[2] = a[3] = 0.0f;
    }

    float half = (float)plant->turn / 65536.0f * SDL_PI_F;
    float s = SDL_sinf(half) / length;
    float c = SDL_cosf(half) / length;
    out[0] = a[0] * c - a[2] * s;
    out[1] = a[3] * s;
    out[2] = a[2] * c + a[0] * s;
    out[3] = a[3] * c;
}

Mat4 terrain_plant_matrix(const Terrain* terrain, const TerrainPlant* plant)
{
    float q[4];
    float s = plant->scale;
    Mat4 m = mat4_identity();
    terrain_plant_rotation(plant, q);

    m.m[0] = (1.0f - 2.0f * (q[1] * q[1] + q[2] * q[2])) * s;
    m.m[1] = 2.0f * (q[0] * q[1] - q[2] * q[3]) * s;
    m.m[2] = 2.0f * (q[0] * q[2] + q[1] * q[3]) * s;
    m.m[4] = 2.0f * (q[0] * q[1] + q[2] * q[3]) * s;
    m.m[5] = (1.0f - 2.0f * (q[0] * q[0] + q[2] * q[2])) * s;
    m.m[6] = 2.0f * (q[1] * q[2] - q[0] * q[3]) * s;
    m.m[8] = 2.0f * (q[0] * q[2] - q[1] * q[3]) * s;
    m.m[9] = 2.0f * (q[1] * q[2] + q[0] * q[3]) * s;
    m.m[10] = (1.0f - 2.0f * (q[0] * q[0] + q[1] * q[1])) * s;

    float sink = terrain->plant_types[plant->type].sink;

    for (int axis = 0; axis < 3; axis++)
    {
        m.m[axis * 4 + 3] = plant->position[axis] - m.m[axis * 4 + 1] * sink;
    }

    return m;
}

// Its own +Y. Its tilt comes from its turn : the same wherever the ground takes it.
static void stand_up(const TerrainPlantType* type, Vec3 up, Vec3 normal, TerrainPlant* plant)
{
    Vec3 own = vec3_normalize(vec3_add(vec3_scale(up, 1.0f - type->align), vec3_scale(normal, type->align)));

    if (type->tilt > 0.0f)
    {
        uint32_t state = plant->turn;
        float angle = type->tilt * DEG_TO_RAD * SDL_sqrtf(next_float(&state));
        float way = next_float(&state) * 2.0f * SDL_PI_F;
        Vec3 side = vec3_normalize(vec3_cross(own, SDL_fabsf(own.y) < 0.9f ? vec3(0.0f, 1.0f, 0.0f) : vec3(1.0f, 0.0f, 0.0f)));
        Vec3 other = vec3_cross(own, side);
        Vec3 lean = vec3_add(vec3_scale(side, SDL_cosf(way)), vec3_scale(other, SDL_sinf(way)));
        own = vec3_add(vec3_scale(own, SDL_cosf(angle)), vec3_scale(lean, SDL_sinf(angle)));
    }

    plant->up[0] = (int16_t)SDL_lroundf(SDL_clamp(own.x, -1.0f, 1.0f) * 32767.0f);
    plant->up[1] = (int16_t)SDL_lroundf(SDL_clamp(own.y, -1.0f, 1.0f) * 32767.0f);
    plant->up[2] = (int16_t)SDL_lroundf(SDL_clamp(own.z, -1.0f, 1.0f) * 32767.0f);
}

// The ground from a point : under it, or over it when the point is inside. 0 : none within `range` meters.
static int find_ground(const Terrain* terrain, Vec3 p, float range, Vec3* out, Vec3* out_normal)
{
    Vec3 up = terrain_up(terrain, p);
    float voxel = terrain->voxel_size;
    float d = terrain_distance(terrain, p);
    float distance = 0.0f;

    if (d > 0.0f)
    {
        if (!terrain_raycast(terrain, p, vec3_scale(up, -1.0f), range, &distance, out_normal))
        {
            return 0;
        }

        *out = vec3_sub(p, vec3_scale(up, distance));
        return 1;
    }

    float low = 0.0f;
    float high = 0.0f;

    while (d <= 0.0f)
    {
        low = high;
        high += SDL_max(-d * 0.5f, voxel * 0.2f);

        if (high > range)
        {
            return 0;
        }

        d = terrain_distance(terrain, vec3_add(p, vec3_scale(up, high)));
    }

    for (int i = 0; i < 12; i++)
    {
        float middle = (low + high) * 0.5f;

        if (terrain_distance(terrain, vec3_add(p, vec3_scale(up, middle))) > 0.0f)
        {
            high = middle;
        }
        else
        {
            low = middle;
        }
    }

    *out = vec3_add(p, vec3_scale(up, low));
    *out_normal = terrain_normal(terrain, *out);
    return 1;
}

static int chunk_at(const Terrain* terrain, Vec3 local)
{
    Vec3 p = terrain_to_voxels(terrain, local);
    return terrain_chunk_index(terrain, (int)SDL_floorf(p.x / CELLS), (int)SDL_floorf(p.y / CELLS), (int)SDL_floorf(p.z / CELLS));
}

// Whether a type grows on some ground.
static int grows_at(const Terrain* terrain, const TerrainPlantType* type, Vec3 p, Vec3 normal)
{
    float slope = SDL_acosf(SDL_clamp(vec3_dot(normal, terrain_up(terrain, p)), -1.0f, 1.0f)) / DEG_TO_RAD;
    float weights[TERRAIN_LAYERS];
    float accepted = 0.0f;

    if (slope < type->slope[0] || slope > type->slope[1])
    {
        return 0;
    }

    terrain_surface_weights(terrain, terrain_to_voxels(terrain, p), normal, weights);

    for (int l = 0; l < TERRAIN_LAYERS; l++)
    {
        accepted += type->layers >> l & 1u ? weights[l] : 0.0f;
    }

    return accepted >= 0.5f;
}

// --- Changing them ------------------------------------------------------------------------------------

static void changed_chunk(Terrain* terrain, int chunk)
{
    terrain->data[chunk].plants_revision++;
    terrain->plants_revision++;
}

void terrain_touch_plants(Terrain* terrain)
{
    for (int c = 0; c < terrain_chunk_count(terrain); c++)
    {
        if (terrain->data[c].plant_count > 0)
        {
            changed_chunk(terrain, c);
        }
    }
}

static int add_plant(Terrain* terrain, int index, const TerrainPlant* plant)
{
    TerrainChunk* chunk = &terrain->data[index];

    if (chunk->plant_count == chunk->plant_capacity)
    {
        int capacity = SDL_max(16, chunk->plant_capacity * 2);
        TerrainPlant* grown = SDL_realloc(chunk->plants, sizeof(TerrainPlant) * (size_t)capacity);

        if (!grown)
        {
            return 0;
        }

        chunk->plants = grown;
        chunk->plant_capacity = capacity;
    }

    chunk->plants[chunk->plant_count++] = *plant;
    return 1;
}

void terrain_settle_plants(Terrain* terrain, const int lo[3], const int hi[3], TerrainPatch* patch)
{
    int first[3];
    int last[3];
    float range = 0.0f;
    Vec3 from = vec3((float)lo[0] - 1.0f, (float)lo[1] - 1.0f, (float)lo[2] - 1.0f);
    Vec3 to = vec3((float)hi[0] + 1.0f, (float)hi[1] + 1.0f, (float)hi[2] + 1.0f);

    for (int axis = 0; axis < 3; axis++)
    {
        first[axis] = SDL_clamp((lo[axis] - 1) / CELLS, 0, terrain->chunks[axis] - 1);
        last[axis] = SDL_clamp((hi[axis] + 1) / CELLS, 0, terrain->chunks[axis] - 1);
        range = SDL_max(range, (float)(hi[axis] - lo[axis] + 2) * terrain->voxel_size);
    }

    // Those that leave their chunk go to another one, maybe seen later : they're then on the ground already.
    for (int z = first[2]; z <= last[2]; z++)
    {
        for (int y = first[1]; y <= last[1]; y++)
        {
            for (int x = first[0]; x <= last[0]; x++)
            {
                int index = terrain_chunk_index(terrain, x, y, z);
                TerrainChunk* chunk = &terrain->data[index];
                int moved = 0;

                for (int i = 0; i < chunk->plant_count; i++)
                {
                    TerrainPlant plant = chunk->plants[i];
                    const TerrainPlantType* type = &terrain->plant_types[plant.type];
                    Vec3 p = vec3(plant.position[0], plant.position[1], plant.position[2]);
                    Vec3 v = terrain_to_voxels(terrain, p);

                    if (v.x < from.x || v.y < from.y || v.z < from.z || v.x > to.x || v.y > to.y || v.z > to.z)
                    {
                        continue;
                    }

                    Vec3 normal;
                    Vec3 ground = p;
                    int found = 1;

                    if (SDL_fabsf(terrain_distance(terrain, p)) <= ON_GROUND * terrain->voxel_size)
                    {
                        normal = terrain_normal(terrain, p);
                    }
                    else
                    {
                        found = find_ground(terrain, p, range, &ground, &normal);
                    }

                    int target = found ? chunk_at(terrain, ground) : -1;

                    if (target >= 0)
                    {
                        plant.position[0] = ground.x;
                        plant.position[1] = ground.y;
                        plant.position[2] = ground.z;
                        stand_up(type, terrain_up(terrain, ground), normal, &plant);

                        if (target == index && SDL_memcmp(&plant, &chunk->plants[i], sizeof(plant)) == 0)
                        {
                            continue;
                        }
                    }

                    if (!moved)
                    {
                        terrain_remember_chunk(terrain, patch, index, 1);
                        moved = 1;
                    }

                    if (target == index)
                    {
                        chunk->plants[i] = plant;
                        continue;
                    }

                    // The others stay in order : what's baked of them goes by it.
                    chunk->plant_count--;
                    SDL_memmove(&chunk->plants[i], &chunk->plants[i + 1], sizeof(TerrainPlant) * (size_t)(chunk->plant_count - i));
                    i--;

                    if (target >= 0)
                    {
                        terrain_remember_chunk(terrain, patch, target, 1);
                        add_plant(terrain, target, &plant);
                        changed_chunk(terrain, target);
                    }
                }

                if (moved)
                {
                    changed_chunk(terrain, index);
                }
            }
        }
    }
}

void terrain_take_plants(Terrain* terrain, const Terrain* from)
{
    float bounds[6];
    float range = 0.0f;
    terrain_bounds(terrain, bounds);
    SDL_memcpy(terrain->plant_types, from->plant_types, sizeof(terrain->plant_types));

    for (int axis = 0; axis < 3; axis++)
    {
        range = SDL_max(range, bounds[axis + 3] - bounds[axis]);
    }

    for (int c = 0; c < terrain_chunk_count(from); c++)
    {
        for (int i = 0; i < from->data[c].plant_count; i++)
        {
            TerrainPlant plant = from->data[c].plants[i];
            const TerrainPlantType* type = &terrain->plant_types[plant.type];
            Vec3 p = vec3(plant.position[0], plant.position[1], plant.position[2]);
            Vec3 normal;
            int inside = 1;

            for (int axis = 0; axis < 3; axis++)
            {
                inside &= plant.position[axis] >= bounds[axis] && plant.position[axis] <= bounds[axis + 3];
            }

            if (!inside || !find_ground(terrain, p, range, &p, &normal) || !grows_at(terrain, type, p, normal))
            {
                continue;
            }

            int target = chunk_at(terrain, p);
            plant.position[0] = p.x;
            plant.position[1] = p.y;
            plant.position[2] = p.z;
            stand_up(type, terrain_up(terrain, p), normal, &plant);

            if (target >= 0 && add_plant(terrain, target, &plant))
            {
                changed_chunk(terrain, target);
            }
        }
    }
}

// --- Sowing -------------------------------------------------------------------------------------------

// The plants around, found by where they are.
typedef struct
{
    float position[3];
    int type;
    int next;            // in the same bucket ; -1 : the last one
} Neighbor;

typedef struct
{
    float cell;
    int* buckets;        // bucket_count : a power of two
    int bucket_count;
    Neighbor* neighbors;
    int count;
    int capacity;
} Neighbors;

static int bucket_of(const Neighbors* neighbors, int x, int y, int z)
{
    uint32_t h = (uint32_t)x * 0x8DA6B343u ^ (uint32_t)y * 0xD8163841u ^ (uint32_t)z * 0xCB1AB31Fu;
    return (int)((h ^ (h >> 15)) & (uint32_t)(neighbors->bucket_count - 1));
}

static int cell_of(const Neighbors* neighbors, float value)
{
    return (int)SDL_floorf(value / neighbors->cell);
}

static int add_neighbor(Neighbors* neighbors, const TerrainPlant* plant)
{
    if (neighbors->count == neighbors->capacity)
    {
        int capacity = SDL_max(1024, neighbors->capacity * 2);
        Neighbor* grown = SDL_realloc(neighbors->neighbors, sizeof(Neighbor) * (size_t)capacity);

        if (!grown)
        {
            return 0;
        }

        neighbors->neighbors = grown;
        neighbors->capacity = capacity;
    }

    const float* p = plant->position;
    int bucket = bucket_of(neighbors, cell_of(neighbors, p[0]), cell_of(neighbors, p[1]), cell_of(neighbors, p[2]));
    Neighbor* added = &neighbors->neighbors[neighbors->count];
    SDL_memcpy(added->position, p, sizeof(added->position));
    added->type = plant->type;
    added->next = neighbors->buckets[bucket];
    neighbors->buckets[bucket] = neighbors->count++;
    return 1;
}

static int has_room(const Terrain* terrain, const Neighbors* neighbors, int type, Vec3 p)
{
    float own = terrain_plant_spacing(&terrain->plant_types[type]);

    for (int z = cell_of(neighbors, p.z - own); z <= cell_of(neighbors, p.z + own); z++)
    {
        for (int y = cell_of(neighbors, p.y - own); y <= cell_of(neighbors, p.y + own); y++)
        {
            for (int x = cell_of(neighbors, p.x - own); x <= cell_of(neighbors, p.x + own); x++)
            {
                for (int i = neighbors->buckets[bucket_of(neighbors, x, y, z)]; i >= 0; i = neighbors->neighbors[i].next)
                {
                    const Neighbor* other = &neighbors->neighbors[i];
                    Vec3 away = vec3_sub(p, vec3(other->position[0], other->position[1], other->position[2]));

                    // Others don't take its place, but they don't grow into it : grass goes up to the trees.
                    float spacing = other->type == type ? own : SDL_min(own, terrain_plant_spacing(&terrain->plant_types[other->type])) * 0.5f;

                    if (vec3_dot(away, away) < spacing * spacing)
                    {
                        return 0;
                    }
                }
            }
        }
    }

    return 1;
}

static float weight_at(float distance, float radius, float falloff)
{
    float from = radius * (1.0f - SDL_clamp(falloff, 0.0f, 1.0f));
    float t = distance <= from ? 1.0f : SDL_clamp(1.0f - (distance - from) / SDL_max(radius - from, 1e-6f), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

typedef struct
{
    Terrain* terrain;
    TerrainPatch* patch;
    Neighbors neighbors;
    uint32_t random;
    int total;           // on the whole terrain
    int added;
} Sower;

// One that may grow under or over `p`. `box` : the chunk it has to be in ; -1 : any.
static void try_plant(Sower* sower, int type, Vec3 p, float range, int box)
{
    Terrain* terrain = sower->terrain;
    const TerrainPlantType* t = &terrain->plant_types[type];
    Vec3 ground, normal;

    if (sower->total >= TERRAIN_MAX_PLANTS || !find_ground(terrain, p, range, &ground, &normal))
    {
        return;
    }

    int chunk = chunk_at(terrain, ground);

    if (chunk < 0 || (box >= 0 && chunk != box) || !has_room(terrain, &sower->neighbors, type, ground) || !grows_at(terrain, t, ground, normal))
    {
        return;
    }

    TerrainPlant plant;
    SDL_zero(plant);
    plant.position[0] = ground.x;
    plant.position[1] = ground.y;
    plant.position[2] = ground.z;
    plant.scale = SDL_max(0.01f, t->scale[0] + (t->scale[1] - t->scale[0]) * next_float(&sower->random));
    plant.turn = (uint16_t)next_random(&sower->random);
    plant.type = (uint16_t)type;
    stand_up(t, terrain_up(terrain, ground), normal, &plant);
    terrain_remember_chunk(terrain, sower->patch, chunk, 1);

    if (add_plant(terrain, chunk, &plant))
    {
        add_neighbor(&sower->neighbors, &plant);
        changed_chunk(terrain, chunk);
        sower->total++;
        sower->added++;
    }
}

// The chunks that a ball may touch.
static void chunks_around(const Terrain* terrain, Vec3 center, float radius, int first[3], int last[3])
{
    Vec3 c = terrain_to_voxels(terrain, center);

    for (int axis = 0; axis < 3; axis++)
    {
        float middle = (&c.x)[axis];
        float reach = radius / terrain->voxel_size;
        first[axis] = (int)SDL_clamp(SDL_floorf((middle - reach) / CELLS), 0.0f, (float)(terrain->chunks[axis] - 1));
        last[axis] = (int)SDL_clamp(SDL_floorf((middle + reach) / CELLS), 0.0f, (float)(terrain->chunks[axis] - 1));
    }
}

// For a type of its own spacing : its neighbors are then in the cells around, and few of them in each. `expected` : how many
// will be added.
static int find_neighbors(Sower* sower, int type, int expected, const int first[3], const int last[3])
{
    const Terrain* terrain = sower->terrain;
    int count = expected;
    SDL_free(sower->neighbors.buckets);
    sower->neighbors.buckets = NULL;
    sower->neighbors.count = 0;
    sower->neighbors.cell = terrain_plant_spacing(&terrain->plant_types[type]);

    for (int pass = 0; pass < 2; pass++)
    {
        for (int z = first[2]; z <= last[2]; z++)
        {
            for (int y = first[1]; y <= last[1]; y++)
            {
                for (int x = first[0]; x <= last[0]; x++)
                {
                    const TerrainChunk* chunk = &terrain->data[terrain_chunk_index(terrain, x, y, z)];
                    count += pass == 0 ? chunk->plant_count : 0;

                    for (int i = 0; pass == 1 && i < chunk->plant_count; i++)
                    {
                        if (!add_neighbor(&sower->neighbors, &chunk->plants[i]))
                        {
                            return 0;
                        }
                    }
                }
            }
        }

        if (pass == 0)
        {
            int buckets = 1024;

            while (buckets < count && buckets < 1 << 20)
            {
                buckets *= 2;
            }

            sower->neighbors.buckets = SDL_malloc(sizeof(int) * (size_t)buckets);
            sower->neighbors.bucket_count = buckets;

            if (!sower->neighbors.buckets)
            {
                return 0;
            }

            SDL_memset(sower->neighbors.buckets, 0xFF, sizeof(int) * (size_t)buckets);
        }
    }

    return 1;
}

// How many to try, for an average that may be less than one.
static int tries(Sower* sower, float average)
{
    return (int)(SDL_min(average, 4.0f * TERRAIN_MAX_PLANTS) + next_float(&sower->random));
}

static void sow_ball(Sower* sower, const TerrainSowing* sowing, int type)
{
    float density = sower->terrain->plant_types[type].density / 100.0f;
    float radius = sowing->radius;
    Vec3 normal = vec3_dot(sowing->normal, sowing->normal) > 1e-8f ? vec3_normalize(sowing->normal) : terrain_up(sower->terrain, sowing->center);
    Vec3 side = vec3_normalize(vec3_cross(normal, SDL_fabsf(normal.y) < 0.9f ? vec3(0.0f, 1.0f, 0.0f) : vec3(1.0f, 0.0f, 0.0f)));
    Vec3 other = vec3_cross(normal, side);
    int count = tries(sower, SDL_PI_F * radius * radius * density * TRIES * SDL_clamp(sowing->strength, 0.0f, 1.0f));

    for (int i = 0; i < count; i++)
    {
        float distance = SDL_sqrtf(next_float(&sower->random)) * radius;
        float angle = next_float(&sower->random) * 2.0f * SDL_PI_F;

        if (next_float(&sower->random) < weight_at(distance, radius, sowing->falloff))
        {
            Vec3 offset = vec3_add(vec3_scale(side, SDL_cosf(angle) * distance), vec3_scale(other, SDL_sinf(angle) * distance));
            try_plant(sower, type, vec3_add(sowing->center, offset), radius, -1);
        }
    }
}

static void sow_everywhere(Sower* sower, int type)
{
    const Terrain* terrain = sower->terrain;
    float side = CELLS * terrain->voxel_size;
    float count = side * side * terrain->plant_types[type].density / 100.0f * TRIES;

    for (int c = 0; c < terrain_chunk_count(terrain); c++)
    {
        if (!terrain->data[c].distances)
        {
            continue; // all air, or all ground
        }

        float bounds[6];
        terrain_chunk_bounds(terrain, c, bounds);

        for (int i = tries(sower, count); i > 0; i--)
        {
            float x = next_float(&sower->random) * side;
            float y = next_float(&sower->random) * side;
            float z = next_float(&sower->random) * side;
            try_plant(sower, type, vec3(bounds[0] + x, bounds[1] + y, bounds[2] + z), side * 1.8f, c);
        }
    }
}

int terrain_sow(Terrain* terrain, const TerrainSowing* sowing, TerrainPatch* patch)
{
    Sower sower;
    SDL_zero(sower);
    sower.terrain = terrain;
    sower.patch = patch;
    sower.random = sowing->seed * 0x9E3779B9u;
    sower.total = terrain_count_plants(terrain, -1);
    int order[TERRAIN_MAX_PLANT_TYPES];
    float spacing = 0.0f;
    int count = 0;

    // The sparsest first : trees choose their place, then the grass goes around them.
    for (int t = 0; t < TERRAIN_MAX_PLANT_TYPES; t++)
    {
        const TerrainPlantType* type = &terrain->plant_types[t];

        if (!(sowing->types >> t & 1u) || !type->model[0] || type->density <= 0.0f)
        {
            continue;
        }

        int place = count++;

        for (; place > 0 && terrain->plant_types[order[place - 1]].density > type->density; place--)
        {
            order[place] = order[place - 1];
        }

        order[place] = t;
        spacing = SDL_max(spacing, terrain_plant_spacing(type));
    }

    if (count == 0)
    {
        return 0;
    }

    int first[3] = { 0, 0, 0 };
    int last[3] = { terrain->chunks[0] - 1, terrain->chunks[1] - 1, terrain->chunks[2] - 1 };

    if (!sowing->everywhere)
    {
        chunks_around(terrain, sowing->center, sowing->radius * 1.5f + spacing, first, last);
    }

    for (int i = 0; i < count; i++)
    {
        float side = CELLS * terrain->voxel_size;
        float area = sowing->everywhere ? side * side * (float)terrain->chunks[0] * (float)terrain->chunks[2] : 0.0f;
        float expected = SDL_min(area * terrain->plant_types[order[i]].density / 100.0f, (float)TERRAIN_MAX_PLANTS);

        if (!find_neighbors(&sower, order[i], (int)expected, first, last))
        {
            break;
        }

        if (sowing->everywhere)
        {
            sow_everywhere(&sower, order[i]);
        }
        else
        {
            sow_ball(&sower, sowing, order[i]);
        }
    }

    SDL_free(sower.neighbors.buckets);
    SDL_free(sower.neighbors.neighbors);
    return sower.added;
}

int terrain_erase_plants(Terrain* terrain, const TerrainSowing* sowing, TerrainPatch* patch)
{
    int first[3] = { 0, 0, 0 };
    int last[3] = { terrain->chunks[0] - 1, terrain->chunks[1] - 1, terrain->chunks[2] - 1 };
    uint32_t random = sowing->seed * 0x9E3779B9u;
    int removed = 0;

    if (!sowing->everywhere)
    {
        chunks_around(terrain, sowing->center, sowing->radius, first, last);
    }

    for (int z = first[2]; z <= last[2]; z++)
    {
        for (int y = first[1]; y <= last[1]; y++)
        {
            for (int x = first[0]; x <= last[0]; x++)
            {
                int index = terrain_chunk_index(terrain, x, y, z);
                TerrainChunk* chunk = &terrain->data[index];
                int before = removed;
                int count = chunk->plant_count;
                int kept = 0;

                // The others stay in order : what's baked of them goes by it.
                for (int i = 0; i < count; i++)
                {
                    const TerrainPlant* plant = &chunk->plants[i];
                    int is_erased = (int)(sowing->types >> plant->type & 1u);

                    if (is_erased && !sowing->everywhere)
                    {
                        float distance = vec3_length(vec3_sub(vec3(plant->position[0], plant->position[1], plant->position[2]), sowing->center));

                        is_erased = distance < sowing->radius && next_float(&random) < sowing->strength * weight_at(distance, sowing->radius, sowing->falloff);
                    }

                    if (!is_erased)
                    {
                        chunk->plants[kept++] = *plant;
                    }
                    else if (removed++ == before)
                    {
                        // Nothing has moved yet.
                        terrain_remember_chunk(terrain, patch, index, 1);
                    }
                }

                chunk->plant_count = kept;

                if (removed > before)
                {
                    changed_chunk(terrain, index);
                }
            }
        }
    }

    return removed;
}
