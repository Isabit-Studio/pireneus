// Tests of the vegetation of terrains (terrain/terrain_plants.h) : sown on plains, planets and floating islands, following
// the ground as it's sculpted, undone, and saved.
//
// What's wrong is printed, and the program returns 1.

#include <SDL3/SDL.h>
#include <stdio.h>

#include "terrain/terrain_file.h"
#include "terrain/terrain_generate.h"
#include "terrain/terrain_plants.h"

#define MAX_FAILURES 20 // printed
#define FOREST 20000

static int failures;
static int checks;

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

static const char* const kind_names[TERRAIN_KIND_COUNT] = { "flat", "planet", "island" };

static void add_types(Terrain* terrain)
{
    TerrainPlantType* tree = &terrain->plant_types[0];
    terrain_default_plant_type(tree);
    SDL_strlcpy(tree->name, "Tree", sizeof(tree->name));
    SDL_strlcpy(tree->model, "Assets/Tree.glb", sizeof(tree->model));
    tree->collision = TERRAIN_PLANT_TRUNK;

    TerrainPlantType* rock = &terrain->plant_types[3];
    *rock = *tree;
    SDL_strlcpy(rock->name, "Rock", sizeof(rock->name));
    SDL_strlcpy(rock->model, "Assets/Rock.glb", sizeof(rock->model));
    rock->density = 1.0f;
    rock->align = 1.0f;
    rock->slope[1] = 60.0f;
}

// Of a type in every chunk : what its baked light is found by.
static uint64_t hash_type(const Terrain* terrain, int type)
{
    uint64_t hash = 14695981039346656037ull;

    for (int c = 0; c < terrain_chunk_count(terrain); c++)
    {
        hash = (hash ^ terrain_hash_plants(terrain, c, type)) * 1099511628211ull;
    }

    return hash;
}

static uint64_t hash_plants(const Terrain* terrain)
{
    uint64_t hash = 14695981039346656037ull;

    for (int c = 0; c < terrain_chunk_count(terrain); c++)
    {
        // Their order in a chunk isn't part of it.
        uint64_t sum = 0;

        for (int i = 0; i < terrain->data[c].plant_count; i++)
        {
            const uint8_t* bytes = (const uint8_t*)&terrain->data[c].plants[i];
            uint64_t own = 14695981039346656037ull;

            for (size_t b = 0; b < sizeof(TerrainPlant); b++)
            {
                own = (own ^ bytes[b]) * 1099511628211ull;
            }

            sum += own;
        }

        hash = (hash ^ sum) * 1099511628211ull;
    }

    return hash;
}

// On the ground, upright, in the right chunk, and as far from each other as they should be.
// `close_percent` : how many may not be. On another ground, they only go up or down to it.
static void check_plants(const Terrain* terrain, const char* when, int close_percent)
{
    float cell = terrain_plant_spacing(&terrain->plant_types[0]);
    int off_ground = 0;
    int leaning = 0;
    int lost = 0;
    int close = 0;

    for (int c = 0; c < terrain_chunk_count(terrain); c++)
    {
        const TerrainChunk* chunk = &terrain->data[c];
        int p[3];
        terrain_chunk_position(terrain, c, p);

        for (int i = 0; i < chunk->plant_count; i++)
        {
            const TerrainPlant* plant = &chunk->plants[i];
            Vec3 at = vec3(plant->position[0], plant->position[1], plant->position[2]);
            Vec3 voxels = terrain_to_voxels(terrain, at);
            Mat4 m = terrain_plant_matrix(terrain, plant);
            Vec3 up = vec3_normalize(vec3(m.m[1], m.m[5], m.m[9]));

            off_ground += SDL_fabsf(terrain_distance(terrain, at)) > 0.15f * terrain->voxel_size;
            leaning += plant->type == 0 && vec3_dot(up, terrain_up(terrain, at)) < 0.99f;
            lost += terrain_chunk_index(terrain, (int)SDL_floorf(voxels.x / TERRAIN_CHUNK_CELLS), (int)SDL_floorf(voxels.y / TERRAIN_CHUNK_CELLS),
                (int)SDL_floorf(voxels.z / TERRAIN_CHUNK_CELLS)) != c;

            for (int k = i + 1; k < chunk->plant_count; k++)
            {
                const TerrainPlant* other = &chunk->plants[k];
                Vec3 away = vec3_sub(at, vec3(other->position[0], other->position[1], other->position[2]));
                close += plant->type == 0 && other->type == 0 && vec3_length(away) < cell * 0.95f;
            }
        }

        (void)p;
    }

    int count = terrain_count_plants(terrain, -1);
    CHECK(off_ground == 0, "%s, %s : %d of %d aren't on the ground", kind_names[terrain->kind], when, off_ground, count);
    CHECK(leaning == 0, "%s, %s : %d of %d trees aren't upright", kind_names[terrain->kind], when, leaning, count);
    CHECK(lost == 0, "%s, %s : %d of %d aren't in their chunk", kind_names[terrain->kind], when, lost, count);
    CHECK(close * 100 <= count * close_percent, "%s, %s : %d of %d are too close to each other", kind_names[terrain->kind], when, close, count);
}

static void test_kind(int kind)
{
    TerrainGeneration generation;
    terrain_default_generation(kind, &generation);

    if (kind == TERRAIN_FLAT)
    {
        generation.size = 900.0f;
    }

    Terrain* terrain = terrain_generate(kind, terrain_default_voxel_size(kind), &generation);
    CHECK(terrain != NULL, "%s : it can't be generated", kind_names[kind]);

    if (!terrain)
    {
        return;
    }

    add_types(terrain);
    uint64_t bare = hash_plants(terrain);
    uint32_t revision = terrain->revision;
    TerrainPatch patch;
    SDL_zero(patch);

    // The whole of it.
    TerrainSowing sowing;
    SDL_zero(sowing);
    sowing.types = ~0u;
    sowing.everywhere = 1;
    sowing.strength = 1.0f;
    sowing.seed = 7;
    Uint64 start = SDL_GetTicksNS();
    int sown = terrain_sow(terrain, &sowing, &patch);
    printf("%s : %d plants sown in %.0f ms\n", kind_names[kind], sown, (double)(SDL_GetTicksNS() - start) / 1e6);
    CHECK(sown > (kind == TERRAIN_FLAT ? FOREST : 50), "%s : only %d plants", kind_names[kind], sown);
    CHECK(sown == terrain_count_plants(terrain, -1), "%s : their count isn't right", kind_names[kind]);
    CHECK(terrain_count_plants(terrain, 0) + terrain_count_plants(terrain, 3) == sown, "%s : some have no type", kind_names[kind]);
    CHECK(terrain->revision == revision, "%s : the ground's meshes would be made again", kind_names[kind]);
    check_plants(terrain, "sown", 0);

    sowing.seed = 8;
    int more = terrain_sow(terrain, &sowing, &patch);
    CHECK(more * 8 < sown, "%s : %d more could be sown over %d", kind_names[kind], more, sown);

    // Undone, redone.
    uint64_t full = hash_plants(terrain);
    terrain_swap_patch(terrain, &patch);
    CHECK(hash_plants(terrain) == bare, "%s : undoing leaves some", kind_names[kind]);
    terrain_swap_patch(terrain, &patch);
    CHECK(hash_plants(terrain) == full, "%s : redoing isn't the same", kind_names[kind]);
    CHECK(terrain->revision == revision, "%s : undoing would make the ground's meshes again", kind_names[kind]);
    terrain_free_patch(&patch);

    // Saved, read.
    size_t size = 0;
    void* file = terrain_serialize(terrain, &size);
    Terrain* read = file ? terrain_deserialize(file, size) : NULL;
    CHECK(read != NULL, "%s : it can't be read again", kind_names[kind]);

    if (read)
    {
        CHECK(hash_plants(read) == full, "%s : the plants read aren't those saved", kind_names[kind]);
        CHECK(SDL_memcmp(read->plant_types, terrain->plant_types, sizeof(read->plant_types)) == 0, "%s : nor are their types", kind_names[kind]);
        terrain_destroy(read);
    }

    for (size_t cut = 1; file && cut < 12; cut++)
    {
        terrain_destroy(terrain_deserialize(file, size * cut / 12)); // whatever it finds, it doesn't crash
    }

    SDL_free(file);

    // Sculpted under them.
    const TerrainPlant* plant = NULL;

    for (int c = 0; c < terrain_chunk_count(terrain); c++)
    {
        plant = terrain->data[c].plant_count > (plant ? 1 << 30 : 0) ? &terrain->data[c].plants[0] : plant;
    }

    if (plant)
    {
        TerrainBrush brush;
        SDL_zero(brush);
        brush.mode = TERRAIN_BRUSH_RAISE;
        brush.center = vec3(plant->position[0], plant->position[1], plant->position[2]);
        brush.radius = terrain->voxel_size * 12.0f;
        brush.falloff = 1.0f;
        brush.strength = terrain->voxel_size * 0.5f;

        for (int i = 0; i < 12; i++)
        {
            brush.strength = terrain->voxel_size * (i < 8 ? 0.5f : -0.5f);
            terrain_apply_brush(terrain, &brush, &patch);
        }

        CHECK(hash_plants(terrain) != full, "%s : sculpting moved nothing", kind_names[kind]);
        check_plants(terrain, "sculpted", 1);
        terrain_swap_patch(terrain, &patch);
        CHECK(hash_plants(terrain) == full, "%s : undoing the sculpting doesn't put them back", kind_names[kind]);
        terrain_free_patch(&patch);

        // Erased with the brush : only the chosen type, only there.
        sowing.everywhere = 0;
        sowing.types = 1;
        sowing.center = brush.center;
        sowing.normal = terrain_up(terrain, brush.center);
        sowing.radius = 20.0f;
        sowing.strength = 1.0f;
        int rocks = terrain_count_plants(terrain, 3);
        uint64_t trees_hash = hash_type(terrain, 0);
        uint64_t rocks_hash = hash_type(terrain, 3);
        int erased = terrain_erase_plants(terrain, &sowing, &patch);
        CHECK(hash_type(terrain, 0) != trees_hash, "%s : erased trees keep their baked light", kind_names[kind]);
        CHECK(hash_type(terrain, 3) == rocks_hash, "%s : erasing trees takes the rocks' baked light", kind_names[kind]);
        terrain_swap_patch(terrain, &patch);
        CHECK(hash_type(terrain, 0) == trees_hash, "%s : undoing doesn't give their baked light back", kind_names[kind]);
        terrain_swap_patch(terrain, &patch);
        CHECK(hash_type(terrain, 0) != trees_hash, "%s : redoing doesn't erase them again", kind_names[kind]);
        terrain_free_patch(&patch);
        CHECK(erased > 0 && terrain_count_plants(terrain, 3) == rocks, "%s : erasing isn't right", kind_names[kind]);
        sowing.radius = 20.0f;
        sowing.seed = 9;
        CHECK(terrain_sow(terrain, &sowing, NULL) > 0, "%s : the brush sows nothing", kind_names[kind]);
        check_plants(terrain, "sown with the brush", 1);
    }

    // Generated again.
    generation.seed += 5;
    Terrain* other = terrain_regenerate(terrain, &generation);
    CHECK(other != NULL, "%s : it can't be generated again", kind_names[kind]);

    if (other)
    {
        CHECK(terrain_count_plants(other, -1) > 0, "%s : another ground loses the vegetation", kind_names[kind]);
        check_plants(other, "generated again", 10);
        terrain_destroy(other);
    }

    terrain_destroy(terrain);
}

int main(void)
{
    for (int kind = 0; kind < TERRAIN_KIND_COUNT; kind++)
    {
        test_kind(kind);
    }

    printf("%d checks, %d failed\n", checks, failures);
    return failures > 0;
}
