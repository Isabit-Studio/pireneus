#include "world/world_build.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#include "assets/asset_database.h"
#include "scene/scene_file.h"
#include "script/script_registry.h"
#include "debug.h"

#define MAX_DEPTH 16 // of scenes placed in each other

// A scene that others place, read once.
typedef struct
{
    char path[SCENE_PATH_SIZE];
    SceneObject* objects;
    int count;
} PlacedScene;

typedef struct
{
    const SceneObject* source;
    double position[3];
    float rotation[3];
    uint32_t instance;
    uint32_t group;
    int cell;              // WORLD_ALWAYS_LOADED, before being in one of the grid's
    int is_always_loaded;
    WorldCellCoord coord;
    double bounds[6];
} PlacedObject;

// Where a scene is placed.
typedef struct
{
    double position[3];
    float matrix[9];
    int is_turned;
    uint32_t instance;
    int is_always_loaded;
    int depth;
    const char* paths[MAX_DEPTH]; // the scenes it's in, and its own : none of them can be in it again
} Placement;

struct WorldBuild
{
    WorldBuildOptions options;
    PlacedScene** scenes;  // the one that's built, and those it places. Pointers : reading one may add others
    int scene_count;
    int scene_capacity;
    PlacedObject* objects;
    int count;
    int capacity;
    uint32_t instance_count;

    WorldGrid grid;
    WorldCell* cells;
    int* order;            // the objects, cell by cell : the always loaded first
    int* begins;           // per cell + 1 : its first in `order`

    SceneWorld world;
    SceneObject** loaded;  // per cell
};

// --- Placed scenes ------------------------------------------------------------------------------------

static PlacedScene* add_scene(WorldBuild* build, const char* path)
{
    if (build->scene_count == build->scene_capacity)
    {
        build->scene_capacity = SDL_max(16, build->scene_capacity * 2);
        build->scenes = SDL_realloc(build->scenes, sizeof(PlacedScene*) * (size_t)build->scene_capacity);
    }

    PlacedScene* placed = SDL_calloc(1, sizeof(PlacedScene));
    SDL_snprintf(placed->path, sizeof(placed->path), "%s", path);
    build->scenes[build->scene_count++] = placed;
    return placed;
}

static void copy_objects(PlacedScene* placed, const Scene* scene)
{
    placed->count = scene->count;
    placed->objects = SDL_malloc(sizeof(SceneObject) * (size_t)SDL_max(1, scene->count));
    SDL_memcpy(placed->objects, scene->objects, sizeof(SceneObject) * (size_t)scene->count);
}

static const PlacedScene* read_scene(WorldBuild* build, const char* path)
{
    for (int i = 0; i < build->scene_count; i++)
    {
        if (SDL_strcmp(build->scenes[i]->path, path) == 0)
        {
            return build->scenes[i];
        }
    }

    PlacedScene* placed = add_scene(build, path);
    Scene* scene = SDL_calloc(1, sizeof(Scene));
    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    asset_absolute_path(path, absolute, sizeof(absolute));

    if (scene_load(scene, absolute))
    {
        if (build->options.loaded)
        {
            build->options.loaded(build->options.context, path, scene);
        }

        copy_objects(placed, scene);
    }
    else
    {
        printf("Warning: the scene '%s', placed in another, can't be read.\n", path);
    }

    SDL_free(scene);
    return placed;
}

int world_places_only(const SceneObject* object)
{
    return object->scene[0] && !object->mesh && !object->model[0] && !object->sprite[0] && !object->tilemap[0] && object->light_type == SCENE_LIGHT_NONE &&
        !object->reflection_probe && object->probe_volume == SCENE_PROBE_VOLUME_NONE && object->body_type == SCENE_BODY_NONE && !object->scripts[0].name[0] &&
        !object->audio[0];
}

static void turn(const Placement* at, const double local[3], double out[3])
{
    for (int row = 0; row < 3; row++)
    {
        out[row] = (double)at->matrix[row * 3] * local[0] + (double)at->matrix[row * 3 + 1] * local[1] + (double)at->matrix[row * 3 + 2] * local[2];
    }
}

static void transform(const Placement* at, const SceneObject* object, double out_position[3], float out_rotation[3])
{
    // Left exactly as they are, rather than to the last bit, when there's nothing to do.
    if (!at->is_turned)
    {
        for (int axis = 0; axis < 3; axis++)
        {
            out_position[axis] = at->position[axis] + object->position[axis];
        }

        SDL_memcpy(out_rotation, object->rotation, sizeof(object->rotation));
        return;
    }

    float local[9];
    float world[9];
    double turned[3];
    turn(at, object->position, turned);
    scene_rotation_from_euler(object->rotation, local);

    for (int row = 0; row < 3; row++)
    {
        out_position[row] = at->position[row] + turned[row];

        for (int column = 0; column < 3; column++)
        {
            world[row * 3 + column] = at->matrix[row * 3] * local[column] + at->matrix[row * 3 + 1] * local[3 + column] + at->matrix[row * 3 + 2] * local[6 + column];
        }
    }

    scene_euler_from_rotation(world, out_rotation);
}

static void place_at(Placement* at, const double position[3], const float rotation[3])
{
    SDL_memcpy(at->position, position, sizeof(at->position));
    at->is_turned = rotation[0] != 0.0f || rotation[1] != 0.0f || rotation[2] != 0.0f;
    scene_rotation_from_euler(rotation, at->matrix);
}

void world_place_object(const SceneObject* placing, SceneObject* object)
{
    Placement at;
    double position[3];
    float rotation[3];
    SDL_zero(at);
    place_at(&at, placing->position, placing->rotation);
    transform(&at, object, position, rotation);
    SDL_memcpy(object->position, position, sizeof(position));
    SDL_memcpy(object->rotation, rotation, sizeof(rotation));
}

static void place_objects(WorldBuild* build, const SceneObject* objects, int count, const Placement* at)
{
    for (int i = 0; i < count; i++)
    {
        const SceneObject* source = &objects[i];
        PlacedObject object;
        SDL_zero(object);
        object.source = source;
        object.instance = at->instance;
        object.is_always_loaded = at->is_always_loaded || source->always_loaded;
        transform(at, source, object.position, object.rotation);

        if (!world_places_only(source))
        {
            if (build->count == build->capacity)
            {
                build->capacity = SDL_max(1024, build->capacity * 2);
                build->objects = SDL_realloc(build->objects, sizeof(PlacedObject) * (size_t)build->capacity);
            }

            build->objects[build->count++] = object;
        }

        if (!source->scene[0] || source->state != SCENE_OBJECT_ACTIVE)
        {
            continue;
        }

        int is_in_itself = 0;

        for (int d = 0; d < at->depth; d++)
        {
            is_in_itself |= SDL_strcmp(at->paths[d], source->scene) == 0;
        }

        if (is_in_itself || at->depth == MAX_DEPTH)
        {
            printf("Warning: '%s' places the scene '%s', which %s : it's left out.\n", source->name, source->scene,
                is_in_itself ? "it's a part of" : "is too deep in others");
            continue;
        }

        const PlacedScene* placed = read_scene(build, source->scene);
        Placement inner = *at;
        inner.instance = ++build->instance_count;
        inner.is_always_loaded = object.is_always_loaded;
        inner.paths[inner.depth++] = source->scene;
        place_at(&inner, object.position, object.rotation);
        place_objects(build, placed->objects, placed->count, &inner);
    }
}

WorldBuild* world_build_create(const Scene* scene, const char* path, const WorldBuildOptions* options)
{
    WorldBuild* build = SDL_calloc(1, sizeof(WorldBuild));
    Placement root;
    SDL_zero(root);
    root.paths[root.depth++] = path;
    build->options = *options;
    PlacedScene* own = add_scene(build, path);
    copy_objects(own, scene);
    place_objects(build, own->objects, own->count, &root);
    build->grid.settings = scene->partition;
    build->grid.object_count = (uint32_t)build->count;
    return build;
}

void world_build_free(WorldBuild* build)
{
    if (!build)
    {
        return;
    }

    for (int i = 0; i < build->scene_count; i++)
    {
        SDL_free(build->scenes[i]->objects);
        SDL_free(build->scenes[i]);
    }

    for (int i = 0; build->loaded && i < build->grid.cell_count; i++)
    {
        SDL_free(build->loaded[i]);
    }

    SDL_free(build->scenes);
    SDL_free(build->objects);
    SDL_free(build->cells);
    SDL_free(build->order);
    SDL_free(build->begins);
    SDL_free(build->loaded);
    SDL_free(build);
}

int world_build_scene_count(const WorldBuild* build)
{
    return build->scene_count;
}

const char* world_build_scene(const WorldBuild* build, int index, const SceneObject** out_objects, int* out_count)
{
    *out_objects = build->scenes[index]->objects;
    *out_count = build->scenes[index]->count;
    return build->scenes[index]->path;
}

int world_build_count(const WorldBuild* build)
{
    return build->count;
}

void world_build_object(const WorldBuild* build, int index, SceneObject* out_object)
{
    const PlacedObject* object = &build->objects[index];
    *out_object = *object->source;
    SDL_memcpy(out_object->position, object->position, sizeof(out_object->position));
    SDL_memcpy(out_object->rotation, object->rotation, sizeof(out_object->rotation));
    out_object->instance = object->instance;
    out_object->world_id = (uint32_t)index + 1;
    out_object->group = object->group;
}

// --- What refers to what ------------------------------------------------------------------------------

typedef struct
{
    WorldBuild* build;
    int* names;      // objects, by the hash of their name and instance ; -1 : none
    int name_capacity;
    int* parents;    // union-find : groups
} References;

static uint32_t name_hash(const char* name, uint32_t instance)
{
    uint32_t hash = 2166136261u ^ instance * 0x9E3779B9u;

    for (const char* c = name; *c; c++)
    {
        hash = (hash ^ (uint8_t)*c) * 16777619u;
    }

    return hash;
}

static int find_named(const References* references, const char* name, uint32_t instance)
{
    for (uint32_t slot = name_hash(name, instance);; slot++)
    {
        int index = references->names[slot & (uint32_t)(references->name_capacity - 1)];

        if (index < 0 || (references->build->objects[index].instance == instance && SDL_strcmp(references->build->objects[index].source->name, name) == 0))
        {
            return index;
        }
    }
}

static void find_names(References* references)
{
    WorldBuild* build = references->build;
    references->name_capacity = 1024;

    while (references->name_capacity < build->count * 2)
    {
        references->name_capacity *= 2;
    }

    references->names = SDL_malloc(sizeof(int) * (size_t)references->name_capacity);
    SDL_memset(references->names, 0xFF, sizeof(int) * (size_t)references->name_capacity);

    for (int i = 0; i < build->count; i++)
    {
        const PlacedObject* object = &build->objects[i];

        if (find_named(references, object->source->name, object->instance) < 0)
        {
            uint32_t slot = name_hash(object->source->name, object->instance);

            while (references->names[slot & (uint32_t)(references->name_capacity - 1)] >= 0)
            {
                slot++;
            }

            references->names[slot & (uint32_t)(references->name_capacity - 1)] = i;
        }
    }
}

// The objects that the scripts of one refer to, one at a time. -1 : no more.
static int next_reference(const References* references, int index, int* script, const ScriptProperty** property)
{
    const PlacedObject* object = &references->build->objects[index];
    int count = scene_object_script_count(object->source);

    for (; *script < count; (*script)++, *property = NULL)
    {
        const SceneScript* values = &object->source->scripts[*script];
        const ScriptClass* type = script_find_class(values->name);

        if (!*property)
        {
            *property = type ? type->properties : NULL;
        }

        while (*property && (*property)->type != SCRIPT_PROPERTY_END)
        {
            const ScriptProperty* tested = (*property)++;
            ScriptValue value;

            if (tested->type == SCRIPT_PROPERTY_OBJECT && script_get_value(values, tested, &value) && value.text[0])
            {
                // As the runtime looks for it : in the same placed scene, then in the one it's in.
                int found = find_named(references, value.text, object->instance);
                found = found < 0 && object->instance != 0 ? find_named(references, value.text, 0) : found;

                if (found >= 0 && found != index)
                {
                    return found;
                }
            }
        }
    }

    return -1;
}

static int is_always_loaded(const PlacedObject* object)
{
    const SceneObject* source = object->source;
    int count = scene_object_script_count(source);

    if (object->is_always_loaded || source->state != SCENE_OBJECT_ACTIVE || source->reflection_probe || source->probe_volume != SCENE_PROBE_VOLUME_NONE ||
        (source->audio[0] && source->audio_is_music && source->audio_autoplay))
    {
        return 1;
    }

    for (int s = 0; s < count; s++)
    {
        const ScriptClass* type = script_find_class(source->scripts[s].name);

        for (const ScriptProperty* property = type && type->always_loaded ? type->properties : NULL;
            property && property->type != SCRIPT_PROPERTY_END; property++)
        {
            ScriptValue value;

            if (SDL_strcmp(property->name, type->always_loaded) != 0)
            {
                continue;
            }

            if (!script_get_value(&source->scripts[s], property, &value))
            {
                value.number[0] = property->value[0];
            }

            if (value.number[0] != 0.0f)
            {
                return 1;
            }
        }
    }

    return 0;
}

static int root_of(int* parents, int index)
{
    while (parents[index] != index)
    {
        parents[index] = parents[parents[index]];
        index = parents[index];
    }

    return index;
}

// --- Cells --------------------------------------------------------------------------------------------

static void find_bounds(const WorldBuild* build, PlacedObject* object)
{
    const SceneObject* source = object->source;
    float half[3] = { 0.0f, 0.0f, 0.0f };
    float center[3] = { 0.0f, 0.0f, 0.0f };
    float rotation[9];

    if (source->mesh || source->model[0] || source->sprite[0] || source->tilemap[0] || source->body_type != SCENE_BODY_NONE)
    {
        build->options.extent(build->options.context, source, half, center);
    }

    scene_rotation_from_euler(object->rotation, rotation);

    for (int row = 0; row < 3; row++)
    {
        double middle = object->position[row];
        double reach = 0.0;

        for (int column = 0; column < 3; column++)
        {
            middle += (double)rotation[row * 3 + column] * center[column];
            reach += SDL_fabs((double)rotation[row * 3 + column]) * half[column];
        }

        object->bounds[row] = middle - reach;
        object->bounds[row + 3] = middle + reach;

        if (source->light_type != SCENE_LIGHT_NONE)
        {
            object->bounds[row] = SDL_min(object->bounds[row], object->position[row] - source->light_range);
            object->bounds[row + 3] = SDL_max(object->bounds[row + 3], object->position[row] + source->light_range);
        }
    }
}

static void join_bounds(double bounds[6], const double other[6])
{
    for (int axis = 0; axis < 3; axis++)
    {
        bounds[axis] = SDL_min(bounds[axis], other[axis]);
        bounds[axis + 3] = SDL_max(bounds[axis + 3], other[axis + 3]);
    }
}

static const WorldBuild* sorted_build; // what compare_objects() is about

// The always loaded ones first, then cell by cell ; as they are in the scene otherwise.
static int SDLCALL compare_objects(const void* a, const void* b)
{
    int i = *(const int*)a;
    int j = *(const int*)b;
    const PlacedObject* x = &sorted_build->objects[i];
    const PlacedObject* y = &sorted_build->objects[j];

    if (x->is_always_loaded != y->is_always_loaded)
    {
        return x->is_always_loaded ? -1 : 1;
    }

    int order = x->is_always_loaded ? 0 : world_cell_compare(&x->coord, &y->coord);
    return order ? order : i - j;
}

// What's always loaded, then which cell each of the others goes to.
static void sort_out(WorldBuild* build)
{
    References references;
    SDL_zero(references);
    references.build = build;
    find_names(&references);
    references.parents = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, build->count));
    int* waiting = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, build->count));
    int waiting_count = 0;

    for (int i = 0; i < build->count; i++)
    {
        references.parents[i] = i;
        build->objects[i].is_always_loaded = is_always_loaded(&build->objects[i]);

        if (build->objects[i].is_always_loaded)
        {
            waiting[waiting_count++] = i;
        }
    }

    // What they refer to is as well.
    while (waiting_count > 0)
    {
        int index = waiting[--waiting_count];
        int script = 0;
        const ScriptProperty* property = NULL;

        for (int other; (other = next_reference(&references, index, &script, &property)) >= 0; )
        {
            if (!build->objects[other].is_always_loaded)
            {
                build->objects[other].is_always_loaded = 1;
                waiting[waiting_count++] = other;
            }
        }
    }

    for (int i = 0; i < build->count; i++)
    {
        int script = 0;
        const ScriptProperty* property = NULL;
        find_bounds(build, &build->objects[i]);

        for (int other; !build->objects[i].is_always_loaded && (other = next_reference(&references, i, &script, &property)) >= 0; )
        {
            if (!build->objects[other].is_always_loaded)
            {
                int root = root_of(references.parents, i);
                references.parents[root_of(references.parents, other)] = root;
                build->objects[i].group = build->objects[other].group = 1; // it's in one
            }
        }
    }

    // The bounds of a group are those of all its objects : its root gathers them.
    double (*bounds)[6] = SDL_malloc(sizeof(double[6]) * (size_t)SDL_max(1, build->count));

    for (int i = 0; i < build->count; i++)
    {
        SDL_memcpy(bounds[i], build->objects[i].bounds, sizeof(bounds[i]));
    }

    for (int i = 0; i < build->count; i++)
    {
        int root = root_of(references.parents, i);

        if (root != i)
        {
            join_bounds(bounds[root], build->objects[i].bounds);
        }
    }

    for (int i = 0; i < build->count; i++)
    {
        PlacedObject* object = &build->objects[i];
        int root = root_of(references.parents, i);
        const double* box = bounds[root];
        float size = (float)SDL_max(box[3] - box[0], SDL_max(box[4] - box[1], box[5] - box[2]));
        int level = world_cell_level(&build->grid.settings, size);
        object->group = object->group ? (uint32_t)root + 1 : 0;

        if (level == WORLD_MAX_LEVELS)
        {
            object->is_always_loaded = 1;
        }
        else
        {
            WorldPos center = world_pos((box[0] + box[3]) * 0.5, (box[1] + box[4]) * 0.5, (box[2] + box[5]) * 0.5);
            object->coord = world_cell_at(&build->grid.settings, center, level);
        }
    }

    SDL_free(bounds);
    SDL_free(waiting);
    SDL_free(references.names);
    SDL_free(references.parents);
}

void world_build_partition(WorldBuild* build)
{
    int count = build->count;
    int is_partitioned = build->grid.settings.grid != SCENE_GRID_NONE;
    build->order = SDL_malloc(sizeof(int) * (size_t)SDL_max(1, count));
    build->cells = SDL_calloc((size_t)SDL_max(1, count), sizeof(WorldCell));
    build->begins = SDL_calloc((size_t)count + 2, sizeof(int));

    for (int i = 0; i < count; i++)
    {
        build->order[i] = i;
        build->objects[i].cell = WORLD_ALWAYS_LOADED;
    }

    if (is_partitioned)
    {
        sort_out(build);
        sorted_build = build;
        SDL_qsort(build->order, (size_t)count, sizeof(int), compare_objects);
    }

    int cell_count = 0;
    int i = 0;

    while (i < count && (!is_partitioned || build->objects[build->order[i]].is_always_loaded))
    {
        i++;
    }

    build->begins[0] = i;

    for (; i < count; i++)
    {
        PlacedObject* object = &build->objects[build->order[i]];
        WorldCell* cell = &build->cells[SDL_max(0, cell_count - 1)];

        if (cell_count == 0 || world_cell_compare(&cell->coord, &object->coord) != 0)
        {
            cell = &build->cells[cell_count++];
            cell->coord = object->coord;
            SDL_memcpy(cell->bounds, object->bounds, sizeof(cell->bounds));
        }

        object->cell = cell_count - 1;
        cell->object_count++;
        join_bounds(cell->bounds, object->bounds);
        build->begins[cell_count] = i + 1;
    }

    build->grid.cells = build->cells;
    build->grid.cell_count = cell_count;
    DEBUG_LOG("[world] '%s' : %d objects, %d always loaded, %d cells\n", build->scenes[0]->path, count, build->begins[0], cell_count);
}

const WorldGrid* world_build_grid(const WorldBuild* build)
{
    return &build->grid;
}

int world_build_cell(const WorldBuild* build, int cell, const int** out_objects)
{
    if (cell == WORLD_ALWAYS_LOADED)
    {
        *out_objects = build->order;
        return build->begins[0];
    }

    *out_objects = &build->order[build->begins[cell]];
    return build->begins[cell + 1] - build->begins[cell];
}

// --- Playing it from memory ---------------------------------------------------------------------------

int world_build_fill(const WorldBuild* build, Scene* scene)
{
    const int* objects;
    int count = world_build_cell(build, WORLD_ALWAYS_LOADED, &objects);

    if (count > SCENE_MAX_OBJECTS)
    {
        printf("The scene has %d objects that are always there : no more than %d can be. Partition it, or have fewer.\n", count, SCENE_MAX_OBJECTS);
        return 0;
    }

    const SceneObject* selected = scene->selected >= 0 && scene->selected < build->scenes[0]->count ? &build->scenes[0]->objects[scene->selected] : NULL;
    scene->selected = -1;

    for (int i = 0; i < count; i++)
    {
        world_build_object(build, objects[i], &scene->objects[i]);

        if (selected && build->objects[objects[i]].source == selected)
        {
            scene->selected = i;
        }
    }

    scene->count = count;
    return 1;
}

static int load_cell(void* context, int cell, uint64_t deadline)
{
    WorldBuild* build = context;
    const int* objects;
    int count = world_build_cell(build, cell, &objects);
    (void)deadline; // it's all in memory

    if (!build->loaded[cell])
    {
        build->loaded[cell] = SDL_malloc(sizeof(SceneObject) * (size_t)count);

        for (int i = 0; build->loaded[cell] && i < count; i++)
        {
            world_build_object(build, objects[i], &build->loaded[cell][i]);
        }
    }

    return build->loaded[cell] ? 1 : -1;
}

static const SceneObject* cell_objects(void* context, int cell)
{
    return ((WorldBuild*)context)->loaded[cell];
}

static void release_cell(void* context, int cell)
{
    WorldBuild* build = context;
    SDL_free(build->loaded[cell]);
    build->loaded[cell] = NULL;
}

const SceneWorld* world_build_scene_world(WorldBuild* build)
{
    if (build->grid.settings.grid == SCENE_GRID_NONE)
    {
        return NULL;
    }

    build->loaded = build->loaded ? build->loaded : SDL_calloc((size_t)build->grid.cell_count + 1, sizeof(SceneObject*));
    build->world.grid = &build->grid;
    build->world.context = build;
    build->world.load = load_cell;
    build->world.objects = cell_objects;
    build->world.release = release_cell;
    return &build->world;
}
