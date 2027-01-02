// Tests of what "static" means (scene/scene.h), and of the HLODs made of it (editor/authoring/hlod/hlod_scene.h) : which
// objects go into them, that the proxies stay where these are, and that only what changed is built again. Then of objects
// baked into a model (editor/authoring/proxy/proxy_object.h).
//
// The scenes are made here, in a folder of the current one. What's wrong is printed, and the program returns 1.

#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>

#include "assets/asset_database.h"
#include "hlod/hlod_file.h"
#include "hlod/hlod_scene.h"
#include "model/model.h"
#include "physics/physics.h"
#include "project/project.h"
#include "proxy/proxy_bvh.h"
#include "proxy/proxy_object.h"
#include "scene/scene_file.h"
#include "world/world_build.h"

#define SCENE_PATH "Assets/Town.scene"
#define SIDE 12             // objects, per side
#define SPACING 20.0        // meters between them
#define MAX_FAILURES 20     // printed

static int failures;
static int checks;
static Scene* scene;        // the one being tested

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

// --- The scenes ---------------------------------------------------------------------------------------

static SceneObject* add(Scene* to, const char* name, const char* model, double x, double y, double z)
{
    SceneObject* object = &to->objects[to->count++];
    scene_object_init(object, name);
    SDL_strlcpy(object->model, model, sizeof(object->model));
    object->position[0] = x;
    object->position[1] = y;
    object->position[2] = z;
    return object;
}

static void make_town(void)
{
    static const char* const shapes[] = { SCENE_BUILTIN_PREFIX "cube", SCENE_BUILTIN_PREFIX "cylinder", SCENE_BUILTIN_PREFIX "sphere" };
    scene_init(scene);

    for (int i = 0; i < SIDE * SIDE; i++)
    {
        char name[32];
        SDL_snprintf(name, sizeof(name), "House %d", i);
        SceneObject* house = add(scene, name, shapes[i % 3], (i % SIDE - SIDE / 2 + 0.5) * SPACING, 3.0, (i / SIDE - SIDE / 2 + 0.5) * SPACING);
        house->scale[0] = house->scale[2] = 4.0f + (float)(i % 5);
        house->scale[1] = 6.0f;
        house->rotation[1] = 13.0f * (float)i;
        house->override_material = 1;
        house->base_color[0] = (float)(i % 7) / 7.0f;
    }

    scene->hlod.enabled = 1;
    scene->hlod.cell_size = 32.0f;
}

static void extent(void* context, const SceneObject* object, float out_half[3], float out_center[3])
{
    (void)context;
    physics_extent_of_bounds(object, NULL, out_half, out_center);
}

static WorldBuild* make_world(void)
{
    const WorldBuildOptions options = { extent, NULL, NULL };
    WorldBuild* world = world_build_create(scene, SCENE_PATH, &options);
    world_build_partition(world);
    return world;
}

static HlodBuildResult build(HlodProgress* progress)
{
    char path[1100];
    WorldBuild* world = make_world();
    HlodScene* hlod = hlod_scene_create(world, scene, SCENE_PATH);
    HlodBuildResult result = hlod_scene_build(hlod, progress);
    hlod_scene_free(hlod);
    world_build_free(world);
    hlod_scene_path(SCENE_PATH, path, sizeof(path));
    CHECK(result != HLOD_BUILD_DONE || hlod_build_commit(path), "what was built can't take its place");
    return result;
}

static HlodFile* open_file(void)
{
    char path[1100];
    hlod_scene_path(SCENE_PATH, path, sizeof(path));
    HlodFile* file = hlod_file_open(path);
    CHECK(file, "'%s' can't be read", path);
    return file;
}

// --- Static -------------------------------------------------------------------------------------------

static void test_static(void)
{
    static const int uses[] = { SCENE_STATIC_FOR_LIGHTING, SCENE_STATIC_FOR_HLOD, SCENE_STATIC_FOR_WORLD };
    SceneObject* object = &scene->objects[0];

    for (int i = 0; i < 3 * 2 * 2 * 3; i++)
    {
        int mode = i % 3;
        int has_script = i / 3 % 2;
        int is_animated = i / 6 % 2;
        static const int bodies[] = { SCENE_BODY_NONE, SCENE_BODY_STATIC, SCENE_BODY_DYNAMIC };
        int body = bodies[i / 12];
        scene_object_init(object, "Object");
        object->static_mode = mode;
        object->body_type = body;
        SDL_strlcpy(object->animation, is_animated ? "Walk" : "", sizeof(object->animation));

        if (has_script)
        {
            scene_object_add_script(object, "Mover");
        }

        int can_move = is_animated || body == SCENE_BODY_DYNAMIC;
        int expected = mode != SCENE_STATIC_NEVER && !can_move && (mode == SCENE_STATIC_ALWAYS || !has_script);
        CHECK(scene_object_is_static(object) == expected, "mode %d, script %d, animation %d, body %d : %d", mode, has_script, is_animated, body, !expected);

        for (int exclude = 0; exclude < 8; exclude++)
        {
            object->static_exclude = exclude;

            for (int u = 0; u < 3; u++)
            {
                CHECK(scene_object_is_static_for(object, uses[u]) == (expected && !(exclude & uses[u])), "left out of %d, asked for %d", exclude, uses[u]);
            }
        }
    }
}

static void test_file(void)
{
    char path[1100];
    Scene* read = SDL_calloc(1, sizeof(Scene));
    asset_absolute_path("Assets/Settings.scene", path, sizeof(path));
    scene_init(scene);

    for (int i = 0; i < 24; i++)
    {
        SceneObject* object = add(scene, "Object", "", i, 0.0, 0.0);
        object->static_mode = i % 3;
        object->static_exclude = i / 3;
    }

    scene->hlod.enabled = 1;
    scene->hlod.cell_size = 48.0f;
    scene->hlod.distance = 77.0f;
    scene->hlod.pixel_error = 1.5f;
    scene->hlod.max_texture_size = 512;
    scene->hlod.foliage = 0;
    CHECK(scene_save(scene, path) && scene_load(read, path) && read->count == scene->count, "the scene can't be written, or read back");

    for (int i = 0; i < read->count; i++)
    {
        CHECK(read->objects[i].static_mode == i % 3 && read->objects[i].static_exclude == i / 3, "the object %d is read back as %d, %d", i,
            read->objects[i].static_mode, read->objects[i].static_exclude);
    }

    CHECK(SDL_memcmp(&read->hlod, &scene->hlod, sizeof(HlodSettings)) == 0, "the HLODs' settings aren't read back");
    SDL_free(read);
}

// --- What's in a file ---------------------------------------------------------------------------------

static int members_of(const HlodHeader* header, const SceneObject* object)
{
    uint64_t key = hlod_object_key(object, 0, NULL);
    int count = 0;

    for (int i = 0; i < header->member_count; i++)
    {
        count += hlod_members(header)[i].object == key;
    }

    return count;
}

static void check_proxy(HlodFile* file, int index)
{
    const HlodNode* node = &hlod_nodes(hlod_file_header(file))[index];
    HlodMesh* mesh = hlod_file_read(file, index);
    CHECK(mesh, "the proxy %d can't be read", index);

    if (!mesh)
    {
        return;
    }

    const MeshVertex* vertices = (const MeshVertex*)((const uint8_t*)mesh + mesh->vertices);
    const uint32_t* indices = (const uint32_t*)((const uint8_t*)mesh + mesh->indices);
    int outside = 0;
    int wrong = 0;

    for (int i = 0; i < mesh->vertex_count; i++)
    {
        const float position[3] = { vertices[i].x, vertices[i].y, vertices[i].z };

        for (int axis = 0; axis < 3; axis++)
        {
            outside += !(position[axis] >= node->bounds[axis] - node->error && position[axis] <= node->bounds[axis + 3] + node->error);
        }
    }

    for (int i = 0; i < mesh->index_count; i++)
    {
        wrong += indices[i] >= (uint32_t)mesh->vertex_count;
    }

    CHECK(!outside, "%d coordinates of the proxy %d are out of what it stands for", outside, index);
    CHECK(!wrong && mesh->index_count > 0 && mesh->index_count % 3 == 0 && mesh->index_count / 3 == node->triangle_count, "the triangles of the proxy %d", index);
    SDL_free(mesh);
}

// Returns how many levels there are.
static int check_tree(HlodFile* file)
{
    const HlodHeader* header = hlod_file_header(file);
    const HlodNode* nodes = hlod_nodes(header);
    int levels = 0;
    int members = 0;

    for (int n = 0; n < header->node_count; n++)
    {
        const HlodNode* node = &nodes[n];
        levels = SDL_max(levels, node->level + 1);
        members += node->member_count;
        CHECK((node->parent < 0) == (n < header->root_count), "the node %d, and the roots", n);

        if (node->parent >= 0)
        {
            const HlodNode* parent = &nodes[node->parent];
            CHECK(n >= parent->first_child && n < parent->first_child + parent->child_count, "the node %d isn't among its parent's", n);
            CHECK(parent->level > node->level, "the node %d is as coarse as its parent", n);

            for (int axis = 0; axis < 3; axis++)
            {
                double low = node->corner[axis] + node->bounds[axis] - parent->corner[axis] - parent->bounds[axis];
                double high = parent->corner[axis] + parent->bounds[axis + 3] - node->corner[axis] - node->bounds[axis + 3];
                CHECK(low > -0.01 && high > -0.01, "the node %d goes out of its parent", n);
            }
        }

        if (node->kind == HLOD_NODE_PROXY)
        {
            check_proxy(file, n);
        }
    }

    CHECK(members == header->member_count, "%d parts in nodes, %d in all", members, header->member_count);
    return levels;
}

// --- Builds -------------------------------------------------------------------------------------------

static void test_build(void)
{
    HlodProgress progress;
    SDL_zero(progress);
    make_town();

    SceneObject* crate = &scene->objects[5];
    SceneObject* door = &scene->objects[17];
    SceneObject* landmark = &scene->objects[40];
    SceneObject* clock = &scene->objects[41];
    crate->body_type = SCENE_BODY_DYNAMIC;
    door->static_mode = SCENE_STATIC_NEVER;
    landmark->static_exclude = SCENE_STATIC_FOR_HLOD;
    clock->static_mode = SCENE_STATIC_ALWAYS;
    scene_object_add_script(clock, "Clock");
    CHECK(build(&progress) == HLOD_BUILD_DONE, "the first build");

    HlodFile* file = open_file();

    if (!file)
    {
        return;
    }

    const HlodHeader* header = hlod_file_header(file);
    int levels = check_tree(file);
    CHECK(levels >= 3, "%d levels only", levels);

    for (int i = 0; i < scene->count; i++)
    {
        const SceneObject* object = &scene->objects[i];
        int expected = object != crate && object != door && object != landmark;
        int count = members_of(header, object);
        CHECK(count == expected, "'%s' is %d times in them, rather than %d", object->name, count, expected);
    }

    int node_count = header->node_count;
    uint64_t* contents = SDL_malloc(sizeof(uint64_t) * (size_t)node_count);

    for (int n = 0; n < node_count; n++)
    {
        contents[n] = hlod_nodes(header)[n].content;
    }

    hlod_file_close(file);

    // Nothing changed ; given up ; an object moved a little, within its cell.
    SDL_zero(progress);
    CHECK(build(&progress) == HLOD_BUILD_UNCHANGED, "it's built again, though nothing changed");

    SceneObject* moved = &scene->objects[100];
    moved->position[1] += 0.5;
    SDL_zero(progress);
    SDL_SetAtomicInt(&progress.cancelled, 1);
    CHECK(build(&progress) == HLOD_BUILD_FAILED, "a build given up isn't told as such");
    file = open_file();
    CHECK(file && hlod_file_header(file)->node_count == node_count && !members_of(hlod_file_header(file), moved), "a build given up changed the file");
    hlod_file_close(file);

    SDL_zero(progress);
    CHECK(build(&progress) == HLOD_BUILD_DONE, "it isn't built again, though an object moved");
    file = open_file();
    header = hlod_file_header(file);
    int changed = 0;

    for (int n = 0; n < node_count && header->node_count == node_count; n++)
    {
        changed += hlod_nodes(header)[n].content != contents[n];
    }

    check_tree(file);
    CHECK(header->node_count == node_count && changed >= 1 && changed <= levels, "%d nodes changed for an object in one of them", changed);
    CHECK(members_of(header, moved) == 1, "the object that moved isn't in them where it is now");
    CHECK(SDL_GetAtomicInt(&progress.total) == changed && SDL_GetAtomicInt(&progress.reused) == node_count - changed,
        "%d proxies baked and %d taken from the previous file, when %d changed", SDL_GetAtomicInt(&progress.total), SDL_GetAtomicInt(&progress.reused), changed);
    hlod_file_close(file);

    // One that isn't static anymore leaves them.
    moved->static_mode = SCENE_STATIC_NEVER;
    SDL_zero(progress);
    CHECK(build(&progress) == HLOD_BUILD_DONE, "it isn't built again, though an object isn't static anymore");
    file = open_file();
    CHECK(!members_of(hlod_file_header(file), moved), "an object that isn't static anymore is still in them");
    hlod_file_close(file);
    SDL_free(contents);
}

// The cells are the world's, and the scenes placed in it are in them.
static void test_partition(void)
{
    char path[1100];
    HlodProgress progress;
    SDL_zero(progress);
    scene_init(scene);
    add(scene, "Inside", SCENE_BUILTIN_PREFIX "cube", 3.0, 2.0, 0.0)->scale[1] = 4.0f;
    asset_absolute_path("Assets/Hut.scene", path, sizeof(path));
    CHECK(scene_save(scene, path), "the scene to place can't be written");

    make_town();
    SceneObject* hut = add(scene, "Hut", "", 10.0, 0.0, 10.0);
    SDL_strlcpy(hut->scene, "Assets/Hut.scene", sizeof(hut->scene));
    scene->partition.grid = SCENE_GRID_XZ;
    scene->partition.cell_size = 64.0f;
    scene->partition.load_distance = 100.0f;
    CHECK(build(&progress) == HLOD_BUILD_DONE, "a partitioned scene's");

    HlodFile* file = open_file();
    WorldBuild* world = make_world();
    const HlodHeader* header = file ? hlod_file_header(file) : NULL;
    SceneObject* object = SDL_malloc(sizeof(SceneObject));

    for (int i = 0; header && i < world_build_count(world); i++)
    {
        world_build_object(world, i, object);
        CHECK(members_of(header, object) == (object->model[0] != '\0'), "'%s' of the world", object->name);
    }

    const WorldGrid* grid = world_build_grid(world);

    for (int c = 0; header && c < grid->cell_count; c++)
    {
        const int* objects;
        int count = world_build_cell(world, c, &objects);
        WorldCellCoord coord = grid->cells[c].coord;
        int found = 0;

        for (int n = 0; n < header->node_count; n++)
        {
            const HlodNode* node = &hlod_nodes(header)[n];
            found += node->x == coord.x && node->y == coord.y && node->z == coord.z && node->level == coord.level && node->kind != HLOD_NODE_OPEN;
        }

        CHECK(count == 0 || found == 1, "the cell (%d, %d, %d), level %d : nothing stands for it while it isn't there", coord.x, coord.y, coord.z, coord.level);
    }

    if (file)
    {
        check_tree(file);
    }

    SDL_free(object);
    world_build_free(world);
    hlod_file_close(file);
}

// --- The surface --------------------------------------------------------------------------------------

#define WALLS 40
#define RAYS 20000

// Blocks that go through each other, most of each of them out of sight.
static void make_crossing(void)
{
    Uint64 random = 3;
    scene_init(scene);

    for (int i = 0; i < WALLS; i++)
    {
        SceneObject* wall = add(scene, "Wall", SCENE_BUILTIN_PREFIX "cube", SDL_randf_r(&random) * 20.0 - 10.0, 2.0 + SDL_randf_r(&random) * 2.0,
            SDL_randf_r(&random) * 20.0 - 10.0);
        wall->scale[0] = 1.5f + SDL_randf_r(&random) * 3.0f;
        wall->scale[1] = 2.0f + SDL_randf_r(&random) * 2.0f;
        wall->scale[2] = 1.5f + SDL_randf_r(&random) * 3.0f;
        wall->rotation[1] = SDL_randf_r(&random) * 360.0f;
    }
}

// Where a ray enters a block turned around Y, 1e9 if it doesn't.
static float block_distance(const SceneObject* block, const float from[3], const float direction[3])
{
    float angle = block->rotation[1] * SDL_PI_F / 180.0f;
    float c = SDL_cosf(angle);
    float s = SDL_sinf(angle);
    const float p[3] = { from[0] - (float)block->position[0], from[1] - (float)block->position[1], from[2] - (float)block->position[2] };
    const float local[3] = { c * p[0] - s * p[2], p[1], s * p[0] + c * p[2] };
    const float along[3] = { c * direction[0] - s * direction[2], direction[1], s * direction[0] + c * direction[2] };
    float enter = 0.0f;
    float leave = 1e9f;

    for (int axis = 0; axis < 3; axis++)
    {
        float half = block->scale[axis]; // the cube is 2 m wide
        float near = (-half - local[axis]) / along[axis];
        float far = (half - local[axis]) / along[axis];
        enter = SDL_max(enter, SDL_min(near, far));
        leave = SDL_min(leave, SDL_max(near, far));
    }

    return enter < leave ? enter : 1e9f;
}

// Seen from all around, a baked model is where its blocks are, without holes : walls that only show in a corner are in it.
static void test_object(void)
{
    char path[1100];
    double position[3];
    ProxySettings settings;
    ModelData model;
    make_crossing();
    ProxyScene* proxies = proxy_scene_create(NULL);

    for (int i = 0; i < scene->count; i++)
    {
        proxy_scene_add(proxies, &scene->objects[i], i);
    }

    proxy_object_settings(&settings, 0.02f, 512);
    asset_absolute_path("Assets/Crossing.glb", path, sizeof(path));
    int baked = proxy_object_bake(proxies, &settings, "Crossing \"walls\"", path, position);
    proxy_scene_free(proxies);
    CHECK(baked, "the blocks can't be baked");

    if (!baked || !model_load(path, &model))
    {
        CHECK(!baked, "the baked model can't be read back");
        return;
    }

    CHECK(model.submesh_count == 1 && model.texture_count == 3, "%d submeshes, %d textures", model.submesh_count, model.texture_count);

    float* positions = SDL_malloc(sizeof(float) * 3 * (size_t)model.vertex_count);

    for (int v = 0; v < model.vertex_count; v++)
    {
        positions[v * 3] = model.vertices[v].x + (float)position[0];
        positions[v * 3 + 1] = model.vertices[v].y + (float)position[1];
        positions[v * 3 + 2] = model.vertices[v].z + (float)position[2];
    }

    ProxyBvh* bvh = proxy_bvh_create(positions, model.indices, model.index_count / 3);
    Uint64 random = 9;
    int hits = 0;
    int wrong = 0;

    for (int i = 0; i < RAYS; i++)
    {
        // From a ring around them, above the ground, to one of their points.
        const SceneObject* target = &scene->objects[i % WALLS];
        float angle = SDL_randf_r(&random) * 2.0f * SDL_PI_F;
        const float from[3] = { SDL_cosf(angle) * 60.0f, 1.0f + SDL_randf_r(&random) * 40.0f, SDL_sinf(angle) * 60.0f };
        float direction[3];
        float length = 0.0f;
        float expected = 1e9f;
        ProxyHit hit;

        for (int axis = 0; axis < 3; axis++)
        {
            direction[axis] = (float)target->position[axis] + (SDL_randf_r(&random) - 0.5f) * 3.0f - from[axis];
            length += direction[axis] * direction[axis];
        }

        for (int axis = 0; axis < 3; axis++)
        {
            direction[axis] /= SDL_sqrtf(length);
        }

        for (int w = 0; w < WALLS; w++)
        {
            expected = SDL_min(expected, block_distance(&scene->objects[w], from, direction));
        }

        hits++;
        wrong += !proxy_bvh_raycast(bvh, from, direction, 1000.0f, &hit) || SDL_fabsf(hit.distance - expected) > 0.3f;
    }

    // Some graze an edge, and go past it when it moved by a hair.
    CHECK(wrong < hits / 200, "%d rays out of %d don't meet the baked model where the blocks are", wrong, hits);
    proxy_bvh_free(bvh);
    SDL_free(positions);
    model_free(&model);
}

int main(void)
{
    static Project project;
    char* folder = SDL_GetCurrentDirectory();
    Uint64 begin = SDL_GetTicks();
    scene = SDL_calloc(1, sizeof(Scene));
    project_default_settings(&project, PROJECT_TEMPLATE_3D);
    SDL_snprintf(project.root, sizeof(project.root), "%shlod-test/", folder ? folder : "");
    SDL_free(folder);

    char path[1100];
    SDL_snprintf(path, sizeof(path), "%sAssets", project.root);

    if (!SDL_CreateDirectory(path))
    {
        printf("'%s' can't be made : %s\n", path, SDL_GetError());
        return 1;
    }

    asset_database_open(&project);
    hlod_scene_path(SCENE_PATH, path, sizeof(path));
    SDL_RemovePath(path); // the previous run's

    test_static();
    test_file();
    test_build();
    test_partition();
    test_object();

    asset_database_close();
    SDL_free(scene);
    printf("%s : %d checks, %d failed, in %.1f s.\n", failures ? "FAILED" : "Passed", checks, failures, (double)(SDL_GetTicks() - begin) / 1000.0);
    return failures != 0;
}
