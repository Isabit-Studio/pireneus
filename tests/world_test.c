// Tests of partitioned worlds : the grid (world/world_partition.h), worlds made of scenes placed in each other
// (editor/authoring/world/world_build.h), and what's in the scene as players move (scene/scene_streaming.h).
//
// The world is made here, in a folder of the current one. What's wrong is printed, and the program returns 1.

#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>

#include "assets/asset_database.h"
#include "project/project.h"
#include "scene/scene_file.h"
#include "scene/scene_runtime.h"
#include "scene/scene_streaming.h"
#include "script/script_registry.h"
#include "physics/physics.h"
#include "world/world_build.h"
#include "world/world_partition.h"

#define BLOCKS 20           // per side
#define BLOCK_SIZE 128.0
#define PLAYERS 3
#define STEP (1.0f / 60.0f)
#define MAX_FAILURES 20     // printed

static int failures;
static int checks;
static Uint64 random_state;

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

static double random_between(double low, double high)
{
    return low + (high - low) * (double)SDL_randf_r(&random_state);
}

// --- A script whose object refers to another ----------------------------------------------------------

typedef struct
{
    ObjectId target;
} Link;

static int links_started;
static int links_broken;

static void link_start(ObjectId self, void* data)
{
    const Link* link = data;
    links_started++;

    // Its own target, rather than the one of another block : they all have the same name.
    links_broken += !link->target || fabs(world_distance(engine->object.position(link->target), engine->object.position(self)) - 30.0) > 0.01;
}

static const ScriptProperty link_properties[] = { SCRIPT_OBJECT(Link, target, "Another object of the same block"), SCRIPT_END };
static const ScriptClass link_class = { .name = "Link", .data_size = sizeof(Link), .properties = link_properties, .start = link_start };
static const ScriptClass* const classes[] = { &link_class, NULL };
static const ScriptBuildHooks* const no_hooks[] = { NULL };
static const ScriptCommand* const no_commands[] = { NULL };

static const ScriptLibrary* library_main(const ScriptEngine* its_engine)
{
    static const ScriptLibrary library = { PIRENEUS_SCRIPT_VERSION, PIRENEUS_SCRIPT_LAYOUT, classes, no_hooks, no_commands };
    (void)its_engine;
    return &library;
}

// --- The world ----------------------------------------------------------------------------------------

static SceneObject* add(Scene* scene, const char* name, double x, double y, double z)
{
    SceneObject* object = &scene->objects[scene->count++];
    scene_object_init(object, name);
    object->position[0] = x;
    object->position[1] = y;
    object->position[2] = z;
    return object;
}

static SceneObject* add_box(Scene* scene, const char* name, double x, double y, double z, float width, float height, int body)
{
    SceneObject* object = add(scene, name, x, y, z);
    object->scale[0] = object->scale[2] = width;
    object->scale[1] = height;
    object->body_type = body;
    return object;
}

static int save(const Scene* scene, const char* path)
{
    char absolute[1024];
    asset_absolute_path(path, absolute, sizeof(absolute));
    return scene_save(scene, absolute);
}

static int make_files(Scene* scene)
{
    random_state = 11;
    scene_init(scene);
    add_box(scene, "Ground", 0.0, -0.5, 0.0, (float)BLOCK_SIZE, 1.0f, SCENE_BODY_STATIC);

    for (int i = 0; i < 8; i++)
    {
        float height = (float)random_between(2.0, 20.0);
        char name[32];
        SDL_snprintf(name, sizeof(name), "Building %d", i);
        add_box(scene, name, random_between(-55.0, 55.0), height * 0.5, random_between(-55.0, 55.0), (float)random_between(2.0, 15.0), height, SCENE_BODY_STATIC);
    }

    add_box(scene, "Target", 60.0, 1.0, 0.0, 1.0f, 2.0f, SCENE_BODY_STATIC);
    SceneScript* script = scene_object_add_script(add(scene, "Linked", 30.0, 1.0, 0.0), "Link");
    SDL_strlcpy(script->values, "target=Target\n", sizeof(script->values));

    // Another one, placed in all of those : it has what moves.
    SceneObject* inner = add(scene, "Crates", 0.0, 0.0, 61.0);
    SDL_strlcpy(inner->scene, "Assets/Crates.scene", sizeof(inner->scene));
    inner->rotation[1] = 45.0f;

    if (!save(scene, "Assets/Block.scene"))
    {
        return 0;
    }

    scene_init(scene);

    for (int i = 0; i < 3; i++)
    {
        add_box(scene, "Crate", i * 1.5, 0.6, 0.0, 1.0f, 1.0f, SCENE_BODY_DYNAMIC);
    }

    return save(scene, "Assets/Crates.scene");
}

// Blocks side by side, each turned its own way, all of it moved by `offset`.
static void make_world(Scene* scene, const double offset[3])
{
    random_state = 5;
    scene_init(scene);

    for (int i = 0; i < PLAYERS; i++)
    {
        add(scene, "Player", offset[0] + i * 40.0, offset[1] + 30.0, offset[2])->always_loaded = 1;
    }

    add_box(scene, "Template", offset[0], offset[1] + 500.0, offset[2], 1.0f, 1.0f, SCENE_BODY_DYNAMIC)->state = SCENE_OBJECT_INACTIVE;
    add_box(scene, "Mountain", offset[0] + 2000.0, offset[1], offset[2], 900.0f, 300.0f, SCENE_BODY_STATIC);

    for (int i = 0; i < BLOCKS * BLOCKS; i++)
    {
        SceneObject* block = add(scene, "Block", offset[0] + (i % BLOCKS - BLOCKS / 2) * BLOCK_SIZE, offset[1], offset[2] + (i / BLOCKS - BLOCKS / 2) * BLOCK_SIZE);
        block->rotation[1] = 90.0f * (float)(i % 4);
        SDL_strlcpy(block->scene, "Assets/Block.scene", sizeof(block->scene));
    }

    scene->partition.grid = SCENE_GRID_XZ;
    scene->partition.cell_size = 64.0f;
    scene->partition.load_distance = 192.0f;
}

static void extent(void* context, const SceneObject* object, float out_half[3], float out_center[3])
{
    (void)context;
    physics_extent_of_bounds(object, NULL, out_half, out_center);
}

static WorldBuild* build(const Scene* scene)
{
    const WorldBuildOptions options = { extent, NULL, NULL };
    WorldBuild* world = world_build_create(scene, "Assets/World.scene", &options);
    world_build_partition(world);
    return world;
}

// --- The grid -----------------------------------------------------------------------------------------

static void test_cells(void)
{
    static const int divided[4][3] = { { 0, 0, 0 }, { 1, 0, 1 }, { 1, 1, 0 }, { 1, 1, 1 } };

    for (int grid = SCENE_GRID_XZ; grid <= SCENE_GRID_XYZ; grid++)
    {
        const ScenePartition settings = { grid, 50.0f, 200.0f, 500.0f };

        for (int i = 0; i < 20000; i++)
        {
            double reach = i % 2 ? 300.0 : 2e7;
            double position[3] = { random_between(-reach, reach), random_between(-reach, reach), random_between(-reach, reach) };
            int level = i % WORLD_MAX_LEVELS;
            double size = world_cell_size(&settings, level);

            if (i % 5 == 0) // right on a boundary
            {
                position[i % 3] = floor(position[i % 3] / size) * size;
            }

            WorldCellCoord coord = world_cell_at(&settings, world_from_array(position), level);
            double corner[3];
            world_to_array(world_cell_corner(&settings, coord), corner);
            const int indices[3] = { coord.x, coord.y, coord.z };

            for (int axis = 0; axis < 3; axis++)
            {
                if (divided[grid][axis])
                {
                    CHECK(position[axis] >= corner[axis] && position[axis] < corner[axis] + size, "%f isn't in its cell, from %f", position[axis], corner[axis]);
                }
                else
                {
                    CHECK(indices[axis] == 0, "the grid %d isn't divided along %d", grid, axis);
                }
            }
        }
    }
}

// Against looking at every cell.
static void test_wanted(const WorldBuild* world, const double offset[3])
{
    static WorldWantedCell wanted[1 << 16];
    const WorldGrid* grid = world_build_grid(world);
    unsigned char* is_wanted = SDL_malloc((size_t)grid->cell_count);

    for (int cell = 0; cell < grid->cell_count; cell++)
    {
        CHECK(world_find_cell(grid, grid->cells[cell].coord) == cell, "the cell %d isn't found", cell);
    }

    for (int test = 0; test < 150; test++)
    {
        WorldSource sources[8];
        int source_count = 1 + test % 8;

        for (int s = 0; s < source_count; s++)
        {
            double reach = test % 3 == 0 ? 6000.0 : 1300.0;
            sources[s].position = world_pos(offset[0] + random_between(-reach, reach), offset[1] + random_between(-50.0, 400.0), offset[2] + random_between(-reach, reach));
            sources[s].distance = test % 4 == 0 ? (float)random_between(10.0, 900.0) : 0.0f;
        }

        int count = world_wanted_cells(grid, sources, source_count, wanted, (int)SDL_arraysize(wanted));
        SDL_memset(is_wanted, 0, (size_t)grid->cell_count);

        for (int i = 0; i < count; i++)
        {
            CHECK(!is_wanted[wanted[i].cell], "the cell %d is wanted twice", wanted[i].cell);
            CHECK(i == 0 || wanted[i].distance >= wanted[i - 1].distance, "the nearest cells don't come first");
            is_wanted[wanted[i].cell] = 1;
        }

        for (int cell = 0; cell < grid->cell_count; cell++)
        {
            float distance = world_cell_distance(grid, cell, sources, source_count);
            CHECK(is_wanted[cell] == (distance < 1.0f) || fabsf(distance - 1.0f) < 1e-5f, "the cell %d, at %f, is%s wanted", cell, distance, is_wanted[cell] ? "" : "n't");
        }
    }

    SDL_free(is_wanted);
}

// --- Building -----------------------------------------------------------------------------------------

static void test_build(const Scene* scene, const WorldBuild* world)
{
    const WorldGrid* grid = world_build_grid(world);
    int count = world_build_count(world);
    int per_block = 1 + 8 + 2 + 3;
    unsigned char* seen = SDL_calloc((size_t)count, 1);
    CHECK(count == PLAYERS + 2 + BLOCKS * BLOCKS * per_block, "%d objects", count);

    for (int cell = WORLD_ALWAYS_LOADED; cell < grid->cell_count; cell++)
    {
        const int* objects;
        int cell_count = world_build_cell(world, cell, &objects);
        CHECK(cell < 0 || cell_count == grid->cells[cell].object_count, "the cell %d has %d objects", cell, cell_count);
        CHECK(cell >= 0 || cell_count == PLAYERS + 1, "%d objects are always loaded", cell_count);

        for (int i = 0; i < cell_count; i++)
        {
            SceneObject object;
            world_build_object(world, objects[i], &object);
            CHECK(!seen[objects[i]], "'%s' is in two cells", object.name);
            CHECK(object.world_id == (uint32_t)objects[i] + 1, "'%s' has the wrong number", object.name);
            seen[objects[i]] = 1;

            for (int axis = 0; axis < 3 && cell >= 0; axis++)
            {
                const double* bounds = grid->cells[cell].bounds;
                CHECK(object.position[axis] >= bounds[axis] && object.position[axis] <= bounds[axis + 3], "'%s' is out of its cell", object.name);
            }
        }
    }

    for (int i = 0; i < count; i++)
    {
        CHECK(seen[i], "the object %d is nowhere", i);
    }

    // The same world again, for a server and its clients.
    WorldBuild* other = build(scene);
    CHECK(world_build_count(other) == count && world_build_grid(other)->cell_count == grid->cell_count, "it isn't built twice the same");

    for (int i = 0; i < count && world_build_count(other) == count; i++)
    {
        static SceneObject a;
        static SceneObject b;
        world_build_object(world, i, &a);
        world_build_object(other, i, &b);
        CHECK(SDL_memcmp(&a, &b, sizeof(a)) == 0, "'%s' isn't built twice the same", a.name);
    }

    world_build_free(other);
    SDL_free(seen);
}

// --- Playing it ---------------------------------------------------------------------------------------

static const WorldBuild* played;
static Scene* played_scene;
static ObjectId players[PLAYERS];
static int present[1 << 16]; // per world_id : its index in the scene + 1

static int find_present(void)
{
    int count = 0;
    SDL_memset(present, 0, sizeof(present));

    for (int i = 0; i < played_scene->count; i++)
    {
        const SceneObject* object = &played_scene->objects[i];

        if (object->state != SCENE_OBJECT_DESTROYED && object->world_id)
        {
            CHECK(!present[object->world_id], "'%s' is twice in the scene", object->name);
            present[object->world_id] = i + 1;
            count++;
        }
    }

    return count;
}

static void update(void)
{
    static const RuntimeInput no_input;
    scene_runtime_update(&no_input, STEP);
}

// Until nothing comes or goes anymore.
static void settle(void)
{
    for (int quiet = 0, i = 0; quiet < 3 && i < 2000; i++)
    {
        uint32_t revision = scene_streaming_revision();
        SceneStreamingStats before;
        SceneStreamingStats after;
        scene_streaming_stats(&before);
        update();
        scene_streaming_stats(&after);

        if (revision != scene_streaming_revision() || after.cells_loading > 0 || before.objects != after.objects || before.remembered != after.remembered)
        {
            quiet = 0;
        }
        else
        {
            SDL_Delay(quiet < 2 ? 130 : 0); // it looks again at what moved a few times a second
            quiet++;
        }
    }
}

static void move_player(int player, double x, double y, double z)
{
    engine->object.set_position(players[player], world_pos(x, y, z));
}

// What's in the scene, once it's settled, against what the grid says.
static void check_scene(void)
{
    const WorldGrid* grid = scene_streaming_grid();
    WorldSource sources[PLAYERS];
    find_present();

    for (int i = 0; i < PLAYERS; i++)
    {
        sources[i].position = engine->object.position(players[i]);
        sources[i].distance = 0.0f;
        CHECK(scene_streaming_is_loaded(sources[i].position), "the player %d is nowhere", i);
    }

    for (int cell = 0; cell < grid->cell_count; cell++)
    {
        const int* objects;
        int count = world_build_cell(played, cell, &objects);
        float distance = world_cell_distance(grid, cell, sources, PLAYERS);
        SceneCellState state = scene_streaming_cell(cell);
        CHECK(distance >= 1.0f || state == SCENE_CELL_IN, "a cell at %f isn't there", distance);
        CHECK(distance <= 1.11f || state == SCENE_CELL_OUT, "a cell at %f is still there", distance);

        for (int i = 0; i < count; i++)
        {
            SceneObject object;
            world_build_object(played, objects[i], &object);
            int there = present[object.world_id];

            if (scene_object_is_static(&object))
            {
                CHECK((there != 0) == (state == SCENE_CELL_IN), "'%s' is%s there, its cell is%s", object.name, there ? "" : "n't", state == SCENE_CELL_IN ? "" : "n't");
            }
            else
            {
                const double* p = there ? played_scene->objects[there - 1].position : object.position;
                const double box[6] = { p[0], p[1], p[2], p[0], p[1], p[2] };
                float own = world_box_distance(grid, box, grid->cells[cell].coord.level, sources, PLAYERS);
                CHECK(there || own > 0.97f, "'%s' isn't there, at %f", object.name, own); // crates may have rolled a little
                CHECK(!there || own < 1.13f, "'%s' is still there, at %f", object.name, own);
            }
        }
    }
}

static void start(Scene* scene, WorldBuild* world, const ProjectSettings* settings)
{
    static const char* const path = "Assets/World.scene";
    int started = 0;
    played = world;
    played_scene = scene;
    links_started = links_broken = 0;
    CHECK(world_build_fill(world, scene), "too many objects are always loaded");
    CHECK(scene_runtime_start(scene, path, settings, world_build_scene_world(world)), "it can't be played");

    for (int i = 0; i < scene->count; i++)
    {
        if (scene->objects[i].state == SCENE_OBJECT_ACTIVE && SDL_strcmp(scene->objects[i].name, "Player") == 0 && started < PLAYERS)
        {
            players[started] = engine->world.find(scene->objects[i].world_id);
            engine->world.set_source(players[started++], 0.0f);
        }
    }

    CHECK(started == PLAYERS, "%d players", started);
    settle();
}

// Players going their own ways, some of them faster than what the disk would follow, and jumping from place to place.
static void test_travel(const double offset[3])
{
    double speeds[PLAYERS] = { 0.5, 6.0, 40.0 }; // meters per step
    double angles[PLAYERS] = { 0.3, 2.0, 4.0 };

    for (int step = 0; step < 900; step++)
    {
        for (int i = 0; i < PLAYERS; i++)
        {
            WorldPos p = engine->object.position(players[i]);
            angles[i] += random_between(-0.1, 0.1);
            p.x += cos(angles[i]) * speeds[i];
            p.z += sin(angles[i]) * speeds[i];

            if (fabs(p.x - offset[0]) > 1500.0 || fabs(p.z - offset[2]) > 1500.0 || (i == 2 && step % 200 == 199))
            {
                p = world_pos(offset[0] + random_between(-1200.0, 1200.0), offset[1] + 30.0, offset[2] + random_between(-1200.0, 1200.0));
            }

            move_player(i, p.x, p.y, p.z);
        }

        update();

        if (step % 10 == 0)
        {
            find_present();
        }

        for (int i = 0; i < PLAYERS; i++)
        {
            CHECK(scene_streaming_is_loaded(engine->object.position(players[i])), "the player %d is faster than the world, at the step %d", i, step);
        }

        if (step % 300 == 299)
        {
            settle();
            check_scene();
        }
    }

    CHECK(links_started > 100 && links_broken == 0, "%d objects of %d don't have their target", links_broken, links_started);
}

static int find_near(const char* name, WorldPos position)
{
    int best = -1;
    double best_distance = 1e30;

    for (int i = 0; i < played_scene->count; i++)
    {
        const SceneObject* object = &played_scene->objects[i];
        double distance = world_distance(world_from_array(object->position), position);

        if (object->state != SCENE_OBJECT_DESTROYED && SDL_strcmp(object->name, name) == 0 && distance < best_distance)
        {
            best_distance = distance;
            best = i;
        }
    }

    return best;
}

static void gather_players(double x, double y, double z)
{
    for (int i = 0; i < PLAYERS; i++)
    {
        move_player(i, x + i * 3.0, y, z);
    }

    settle();
}

// What was done to objects is still so when the players come back.
static void test_memory(const double offset[3])
{
    WorldPos here = world_pos(offset[0], offset[1] + 30.0, offset[2]);
    gather_players(here.x, here.y, here.z);

    ObjectId crate = engine->world.find(played_scene->objects[find_near("Crate", here)].world_id);
    ObjectId doomed = engine->world.find(played_scene->objects[find_near("Building 3", here)].world_id);
    ObjectId moved = engine->world.find(played_scene->objects[find_near("Building 4", here)].world_id);
    ObjectId asleep = engine->world.find(played_scene->objects[find_near("Building 5", here)].world_id);
    uint32_t ids[4] = { engine->world.id(crate), engine->world.id(doomed), engine->world.id(moved), engine->world.id(asleep) };
    WorldPos crate_goal = world_pos(here.x + 20.0, offset[1] + 40.0, here.z + 20.0);
    WorldPos moved_goal = world_pos(here.x - 10.0, offset[1] + 60.0, here.z + 10.0);

    engine->object.set_position(crate, crate_goal);
    engine->object.destroy(doomed);
    engine->object.set_position(moved, moved_goal);
    engine->object.set_active(asleep, 0);
    ObjectId made = engine->object.spawn(engine->object.get(engine->object.find("Template")), "Made", world_pos(here.x, offset[1] + 80.0, here.z));
    CHECK(made != 0, "nothing was made");

    for (int i = 0; i < 400; i++) // everything falls, and rests
    {
        update();
    }

    WorldPos crate_rest = engine->object.position(crate);
    WorldPos made_rest = engine->object.position(made);
    gather_players(offset[0] + 1100.0, here.y, offset[2] + 1100.0);
    find_present();
    CHECK(!present[ids[0]] && !present[ids[1]] && !present[ids[2]] && !present[ids[3]], "objects stayed while nobody's near");
    CHECK(find_near("Made", here) < 0, "what a script made stayed while nobody's near");
    CHECK(!engine->object.exists(crate), "the handle of an object that left is still valid");

    gather_players(here.x, here.y, here.z);
    find_present();
    CHECK(present[ids[0]] && !present[ids[1]] && present[ids[2]] && present[ids[3]], "after coming back : %d %d %d %d", present[ids[0]], present[ids[1]],
        present[ids[2]], present[ids[3]]);
    int made_index = find_near("Made", here);
    CHECK(made_index >= 0, "what a script made didn't come back");

    if (present[ids[0]] && present[ids[2]] && present[ids[3]] && made_index >= 0)
    {
        const SceneObject* objects = played_scene->objects;
        CHECK(world_distance(world_from_array(objects[present[ids[0]] - 1].position), crate_rest) < 0.05, "the crate isn't where it was left");
        CHECK(world_distance(world_from_array(objects[made_index].position), made_rest) < 0.05, "what a script made isn't where it was left");
        CHECK(world_distance(world_from_array(objects[present[ids[2]] - 1].position), moved_goal) < 1e-6, "what was moved isn't where it was left");
        CHECK(objects[present[ids[3]] - 1].state == SCENE_OBJECT_INACTIVE, "what was inactive no longer is");
    }
}

// The same thing near the world's origin and very far from it : what's there, and how it rests.
typedef struct
{
    int count;
    int ids[4096];
    float positions[4096][3]; // from the offset
} Snapshot;

static void take_snapshot(Snapshot* snapshot, const double offset[3])
{
    find_present();
    snapshot->count = 0;

    for (int id = 1; id < (int)SDL_arraysize(present) && snapshot->count < (int)SDL_arraysize(snapshot->ids); id++)
    {
        if (present[id])
        {
            const double* position = played_scene->objects[present[id] - 1].position;
            snapshot->ids[snapshot->count] = id;

            for (int axis = 0; axis < 3; axis++)
            {
                snapshot->positions[snapshot->count][axis] = (float)(position[axis] - offset[axis]);
            }

            snapshot->count++;
        }
    }
}

int main(void)
{
    // Cells at the same places around it.
    static const double offsets[2][3] = { { 0.0, 0.0, 0.0 }, { 8192.0 * 1000.0, 0.0, -8192.0 * 700.0 } };
    static Snapshot snapshots[2];
    static Project project;
    Scene* scene = SDL_calloc(1, sizeof(Scene));
    char* folder = SDL_GetCurrentDirectory();
    Uint64 begin = SDL_GetTicks();
    project_default_settings(&project, PROJECT_TEMPLATE_3D);
    SDL_snprintf(project.root, sizeof(project.root), "%sworld-test/", folder ? folder : "");
    SDL_free(folder);

    char assets[1100];
    SDL_snprintf(assets, sizeof(assets), "%sAssets", project.root);
    SDL_CreateDirectory(assets);
    asset_database_open(&project);

    if (!make_files(scene) || !scripts_open_linked(library_main))
    {
        printf("The world can't be written in '%s', or its script isn't accepted.\n", assets);
        return 1;
    }

    random_state = 1;
    test_cells();

    for (int i = 0; i < 2; i++)
    {
        for (int grid = SCENE_GRID_XZ; grid <= SCENE_GRID_XYZ; grid++)
        {
            make_world(scene, offsets[i]);
            scene->partition.grid = grid;
            WorldBuild* world = build(scene);
            test_wanted(world, offsets[i]);
            world_build_free(world);
        }

        make_world(scene, offsets[i]);
        WorldBuild* world = build(scene);
        test_build(scene, world);
        start(scene, world, &project.settings);
        check_scene();

        for (int step = 0; step < 120; step++) // the last crates to come fall too
        {
            update();
        }

        take_snapshot(&snapshots[i], offsets[i]);
        test_travel(offsets[i]);
        test_memory(offsets[i]);
        scene_runtime_stop();
        world_build_free(world);
    }

    CHECK(snapshots[0].count > 100 && snapshots[0].count == snapshots[1].count, "%d objects near the origin, %d far from it", snapshots[0].count, snapshots[1].count);

    for (int i = 0; i < snapshots[0].count && snapshots[0].count == snapshots[1].count; i++)
    {
        const float* a = snapshots[0].positions[i];
        const float* b = snapshots[1].positions[i];
        float gap = SDL_max(fabsf(a[0] - b[0]), SDL_max(fabsf(a[1] - b[1]), fabsf(a[2] - b[2])));
        CHECK(snapshots[0].ids[i] == snapshots[1].ids[i] && gap < 0.005f, "the object %d isn't the same far from the origin : %f m", snapshots[0].ids[i], gap);
    }

    scripts_close();
    asset_database_close();
    SDL_free(scene);
    printf("%s : %d checks, %d failed, in %.1f s.\n", failures ? "FAILED" : "Passed", checks, failures, (double)(SDL_GetTicks() - begin) / 1000.0);
    return failures != 0;
}
