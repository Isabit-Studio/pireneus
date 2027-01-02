// Changing the scene : undo and redo, objects, selection.

#include "editor.h"

#include <stddef.h>

#define MAX_UNDO_STEPS 64

const PrimitiveInfo primitive_infos[PRIMITIVE_COUNT] = {
    { "cube", "Cube", ICON_BOX },
    { "plane", "Plane", ICON_SQUARE },
    { "cylinder", "Cylinder", ICON_CYLINDER },
    { "cone", "Cone", ICON_CONE },
    { "sphere", "Sphere", ICON_CIRCLE },
    { "ico-sphere", "Ico Sphere", ICON_GLOBE },
    { "torus", "Torus", ICON_TORUS }
};

const char* const probe_volume_names[4] = { "", "Local", "Scene", "World" };
const char* const probe_volume_help[4] = { "",
    "Probes in a box : a building, a room that needs more of them...",
    "Probes around all of the static geometry, whatever its size",
    "Probes around everything in the scene : where objects move beyond the static geometry too" };

Scene editor_scene;
int editor_dirty;

// --- Undo / redo ------------------------------------------------------------------------------

// A scene : its objects, and all that follows them in the struct.
#define SCENE_REST_SIZE (sizeof(Scene) - offsetof(Scene, count))

typedef struct
{
    SceneObject* objects;
    int count;
    unsigned char rest[SCENE_REST_SIZE];
} SceneSnapshot;

typedef struct
{
    SceneSnapshot steps[MAX_UNDO_STEPS];
    int count;
} SnapshotStack;

static SnapshotStack undo_stack;
static SnapshotStack redo_stack;
static Scene frame_start_scene;   // the scene as it was when this frame started, pushed onto the undo stack when an edit begins
static Scene kept_scene;          // as it was before the play mode
static int frame_number;
static int last_edit_frame = -1;  // when editor_begin_edit() last recorded a step

static void copy_scene(Scene* to, const Scene* from)
{
    SDL_memcpy(to->objects, from->objects, sizeof(SceneObject) * (size_t)from->count);
    SDL_memcpy(&to->count, &from->count, SCENE_REST_SIZE);
}

static void snapshot_free(SceneSnapshot* snapshot)
{
    SDL_free(snapshot->objects);
    snapshot->objects = NULL;
}

static void stack_clear(SnapshotStack* stack)
{
    for (int i = 0; i < stack->count; i++)
    {
        snapshot_free(&stack->steps[i]);
    }

    stack->count = 0;
}

static void stack_push(SnapshotStack* stack, const Scene* state)
{
    if (stack->count == MAX_UNDO_STEPS)
    {
        snapshot_free(&stack->steps[0]);
        SDL_memmove(&stack->steps[0], &stack->steps[1], sizeof(SceneSnapshot) * (MAX_UNDO_STEPS - 1));
        stack->count--;
    }

    SceneSnapshot* snapshot = &stack->steps[stack->count++];
    snapshot->objects = (SceneObject*)SDL_malloc(sizeof(SceneObject) * (size_t)SDL_max(1, state->count));
    snapshot->count = state->count;
    SDL_memcpy(snapshot->objects, state->objects, sizeof(SceneObject) * (size_t)state->count);
    SDL_memcpy(snapshot->rest, &state->count, SCENE_REST_SIZE);
}

static void restore_snapshot(const SceneSnapshot* snapshot)
{
    SDL_memcpy(editor_scene.objects, snapshot->objects, sizeof(SceneObject) * (size_t)snapshot->count);
    SDL_memcpy(&editor_scene.count, snapshot->rest, SCENE_REST_SIZE);
}

void editor_begin_frame(void)
{
    frame_number++;
    editor_fix_selection();
    copy_scene(&frame_start_scene, &editor_scene);
}

void editor_begin_edit(void)
{
    if (editor_is_playing() || last_edit_frame == frame_number)
    {
        return; // what's changed in play mode is thrown away when it stops ; one step per frame at most
    }

    last_edit_frame = frame_number;
    stack_push(&undo_stack, &frame_start_scene);
    stack_clear(&redo_stack);

    // The step shares the meshes from now on : they're copied before being changed (copy on write).
    edit_mesh_store_freeze_all();
    editor_dirty = 1;
}

void editor_cancel_edit(void)
{
    if (editor_is_playing() || undo_stack.count == 0)
    {
        return;
    }

    undo_stack.count--;
    restore_snapshot(&undo_stack.steps[undo_stack.count]);
    snapshot_free(&undo_stack.steps[undo_stack.count]);
}

static void travel(SnapshotStack* from, SnapshotStack* to)
{
    if (from->count == 0 || editor_is_playing())
    {
        return;
    }

    stack_push(to, &editor_scene);
    edit_mesh_store_freeze_all();
    from->count--;
    restore_snapshot(&from->steps[from->count]);
    snapshot_free(&from->steps[from->count]);
    editor_dirty = 1;
    level_editor_reset();
}

bool editor_can_undo(void) { return undo_stack.count > 0 && !editor_is_playing(); }
bool editor_can_redo(void) { return redo_stack.count > 0 && !editor_is_playing(); }
void editor_undo(void) { travel(&undo_stack, &redo_stack); }
void editor_redo(void) { travel(&redo_stack, &undo_stack); }

void editor_clear_history(void)
{
    stack_clear(&undo_stack);
    stack_clear(&redo_stack);
    frame_start_scene.count = 0;
}

void editor_keep_scene(void)
{
    copy_scene(&kept_scene, &editor_scene);
    edit_mesh_store_freeze_all(); // shared from now on
}

void editor_restart_scene(void)
{
    copy_scene(&editor_scene, &kept_scene);
}

void editor_restore_scene(void)
{
    editor_restart_scene();
    kept_scene.count = 0;
}

static void add_meshes(uint32_t* meshes, int* count, const SceneObject* objects, int object_count)
{
    for (int i = 0; i < object_count; i++)
    {
        if (objects[i].mesh)
        {
            meshes[(*count)++] = objects[i].mesh;
        }
    }
}

// Frees the meshes no copy of the scene refers to any more, only once the store has grown enough to be worth it.
void editor_end_frame(void)
{
    static int collected_count;

    if (edit_mesh_store_count() < collected_count * 2 + 32)
    {
        return;
    }

    const SnapshotStack* stacks[2] = { &undo_stack, &redo_stack };
    int capacity = editor_scene.count + frame_start_scene.count + kept_scene.count + editor_played_meshes(NULL) + editor_placed_meshes(NULL);

    for (int k = 0; k < 2; k++)
    {
        for (int step = 0; step < stacks[k]->count; step++)
        {
            capacity += stacks[k]->steps[step].count;
        }
    }

    uint32_t* live = (uint32_t*)SDL_malloc(sizeof(uint32_t) * (size_t)SDL_max(1, capacity));
    int count = 0;
    add_meshes(live, &count, editor_scene.objects, editor_scene.count);
    add_meshes(live, &count, frame_start_scene.objects, frame_start_scene.count);
    add_meshes(live, &count, kept_scene.objects, kept_scene.count);
    count += editor_played_meshes(live + count);
    count += editor_placed_meshes(live + count);

    for (int k = 0; k < 2; k++)
    {
        for (int step = 0; step < stacks[k]->count; step++)
        {
            add_meshes(live, &count, stacks[k]->steps[step].objects, stacks[k]->steps[step].count);
        }
    }

    edit_mesh_store_collect(live, count);
    SDL_free(live);
    collected_count = edit_mesh_store_count();
}

// --- Objects ----------------------------------------------------------------------------------

static void unique_name(const char* base, char* out, size_t out_size)
{
    for (int number = 1; ; number++)
    {
        if (number == 1)
        {
            SDL_snprintf(out, out_size, "%s", base);
        }
        else
        {
            SDL_snprintf(out, out_size, "%s %d", base, number);
        }

        bool taken = false;

        for (int i = 0; i < editor_scene.count && !taken; i++)
        {
            taken = SDL_strcmp(editor_scene.objects[i].name, out) == 0;
        }

        if (!taken)
        {
            return;
        }
    }
}

SceneObject* editor_add_object(const char* name)
{
    if (editor_scene.count == SCENE_MAX_OBJECTS)
    {
        editor_set_status("The scene is full (%d objects).", SCENE_MAX_OBJECTS);
        return NULL;
    }

    editor_begin_edit();

    char unique[64];
    unique_name(name, unique, sizeof(unique));

    SceneObject* object = &editor_scene.objects[editor_scene.count];
    scene_object_init(object, unique);
    object->is_2d = editor_view_2d;

    for (int i = 0; i < editor_scene.count; i++)
    {
        editor_scene.objects[i].selected = 0;
    }

    object->selected = 1;
    editor_scene.selected = editor_scene.count;
    editor_scene.count++;

    return object;
}

SceneObject* editor_add_light(int light_type)
{
    SceneObject* object = editor_add_object(light_type == SCENE_LIGHT_SPOT ? "Spot Light" : "Point Light");

    if (!object)
    {
        return NULL;
    }

    editor_drop_point(object->position);
    object->position[1] += 2.0f;
    object->is_2d = 0;
    object->light_type = light_type;
    object->light_shadows = 1;
    editor_set_status("Added '%s'.", object->name);

    return object;
}

SceneObject* editor_add_reflection_probe(void)
{
    SceneObject* object = editor_add_object("Reflection Probe");

    if (object)
    {
        editor_drop_point(object->position);
        object->position[1] += 1.5f;
        object->is_2d = 0;
        object->reflection_probe = 1;
        editor_set_status("Added '%s' : Lighting > Bake (or Capture reflection probes) to see it.", object->name);
    }

    return object;
}

SceneObject* editor_add_probe_volume(int type)
{
    static const char* const names[] = { "", "Local Probe Volume", "Scene Probe Volume", "World Probe Volume" };
    SceneObject* object = editor_add_object(names[type]);

    if (object)
    {
        editor_drop_point(object->position);
        object->position[1] += type == SCENE_PROBE_VOLUME_LOCAL ? object->probe_volume_size[1] * 0.5f : 1.5f;
        object->is_2d = 0;
        object->probe_volume = type;
        editor_set_status("Added '%s' : Lighting > Bake lighting to place its probes.", object->name);
    }

    return object;
}

SceneObject* editor_add_mesh(EditMesh* mesh, const char* name)
{
    SceneObject* object = editor_add_object(name);

    if (!object)
    {
        edit_mesh_destroy(mesh);
        return NULL;
    }

    object->mesh = edit_mesh_store_add(mesh);
    object->is_2d = 0;
    object->body_type = SCENE_BODY_STATIC; // level geometry : what the player walks on and bumps into

    return object;
}

EditMesh* editor_writable_mesh(SceneObject* object)
{
    if (!object->mesh)
    {
        return NULL;
    }

    if (edit_mesh_store_frozen(object->mesh))
    {
        object->mesh = edit_mesh_store_copy(object->mesh);
    }

    return edit_mesh_store_get(object->mesh);
}

// --- Selection --------------------------------------------------------------------------------

void editor_select_object(int index, int how)
{
    if (how == SELECT_REPLACE)
    {
        for (int i = 0; i < editor_scene.count; i++)
        {
            editor_scene.objects[i].selected = 0;
        }
    }

    if (index < 0 || index >= editor_scene.count)
    {
        if (how == SELECT_REPLACE)
        {
            editor_scene.selected = -1;
        }

        return;
    }

    SceneObject* object = &editor_scene.objects[index];

    if (how == SELECT_TOGGLE && object->selected)
    {
        object->selected = 0;

        if (editor_scene.selected == index)
        {
            // Another selected object becomes the primary one.
            editor_scene.selected = -1;

            for (int i = 0; i < editor_scene.count && editor_scene.selected < 0; i++)
            {
                if (editor_scene.objects[i].selected)
                {
                    editor_scene.selected = i;
                }
            }
        }

        return;
    }

    object->selected = 1;
    editor_scene.selected = index;
}

void editor_select_none(void)
{
    editor_select_object(-1, SELECT_REPLACE);
}

int editor_selection_count(void)
{
    int count = 0;

    for (int i = 0; i < editor_scene.count; i++)
    {
        count += editor_scene.objects[i].selected != 0;
    }

    return count;
}

void editor_fix_selection(void)
{
    if (editor_scene.selected >= editor_scene.count ||
        (editor_scene.selected >= 0 && editor_scene.objects[editor_scene.selected].state == SCENE_OBJECT_DESTROYED))
    {
        editor_scene.selected = -1;
    }

    // Code that sets the primary object directly (Scene::selected) means it alone ; -1 means nothing.
    if (editor_scene.selected < 0 || !editor_scene.objects[editor_scene.selected].selected)
    {
        for (int i = 0; i < editor_scene.count; i++)
        {
            editor_scene.objects[i].selected = i == editor_scene.selected;
        }
    }
}

SceneObject* editor_add_model(const char* model_path, const char* name)
{
    const LoadedModel* model = asset_get_model(model_path);

    if (!model)
    {
        editor_set_status("Could not load '%s'.", model_path);
        return NULL;
    }

    SceneObject* object = editor_add_object(name);

    if (object)
    {
        SDL_snprintf(object->model, sizeof(object->model), "%s", model_path);
        object->is_2d = 0;
        editor_drop_point(object->position);
        object->position[1] = -model->asset.bounds[1]; // resting on the ground
    }

    return object;
}

SceneObject* editor_add_sprite(const char* sprite_path)
{
    int width = 0;
    int height = 0;

    if (!asset_get_sprite(sprite_path, &width, &height))
    {
        editor_set_status("Could not load '%s'.", sprite_path);
        return NULL;
    }

    const char* name = SDL_strrchr(sprite_path, '/');
    SceneObject* object = editor_add_object(name ? name + 1 : sprite_path);

    if (object)
    {
        SDL_snprintf(object->sprite, sizeof(object->sprite), "%s", sprite_path);
        object->is_2d = 1;
        object->sprite_size[0] = (float)width / (float)SDL_max(1, SDL_max(width, height));
        object->sprite_size[1] = (float)height / (float)SDL_max(1, SDL_max(width, height));
        editor_drop_point(object->position);
    }

    return object;
}

SceneObject* editor_add_tilemap(const char* map_path)
{
    if (!asset_get_tilemap(map_path))
    {
        editor_set_status("Could not load '%s'.", map_path);
        return NULL;
    }

    const char* file = SDL_strrchr(map_path, '/');
    char name[64];
    SDL_snprintf(name, sizeof(name), "%s", file ? file + 1 : map_path);
    char* dot = SDL_strrchr(name, '.');

    if (dot)
    {
        *dot = '\0';
    }

    SceneObject* object = editor_add_object(name);

    if (object)
    {
        SDL_snprintf(object->tilemap, sizeof(object->tilemap), "%s", map_path);
        object->is_2d = 1;
        editor_drop_point(object->position);
    }

    return object;
}

SceneObject* editor_add_terrain(const char* terrain_path)
{
    const Terrain* terrain = asset_get_terrain(terrain_path);

    if (!terrain)
    {
        editor_set_status("Could not load '%s'.", terrain_path);
        return NULL;
    }

    const char* file = SDL_strrchr(terrain_path, '/');
    char name[64];
    SDL_snprintf(name, sizeof(name), "%s", file ? file + 1 : terrain_path);
    char* dot = SDL_strrchr(name, '.');

    if (dot)
    {
        *dot = '\0';
    }

    SceneObject* object = editor_add_object(name);

    if (!object)
    {
        return NULL;
    }

    SDL_snprintf(object->terrain, sizeof(object->terrain), "%s", terrain_path);
    object->body_type = SCENE_BODY_STATIC;
    editor_drop_point(object->position);

    // What floats is under what's already there, which stands on its top.
    if (terrain->kind != TERRAIN_FLAT)
    {
        float bounds[6];
        float distance = 0.0f;
        terrain_bounds(terrain, bounds);

        if (terrain_raycast(terrain, vec3(0.0f, bounds[4], 0.0f), vec3(0.0f, -1.0f, 0.0f), bounds[4] - bounds[1], &distance, NULL))
        {
            object->position[1] = distance - bounds[4];
        }
    }
    else
    {
        object->position[0] = object->position[2] = 0.0f;
    }

    return object;
}

void editor_delete_selected(void)
{
    editor_fix_selection();

    if (editor_selection_count() == 0 || editor_is_playing())
    {
        return;
    }

    editor_begin_edit();

    int kept = 0;

    for (int i = 0; i < editor_scene.count; i++)
    {
        if (!editor_scene.objects[i].selected)
        {
            editor_scene.objects[kept++] = editor_scene.objects[i];
        }
    }

    editor_scene.count = kept;
    editor_scene.selected = -1;
}

// Copies of the selected objects (and of their meshes : no two objects share one), which become the
// selection, moved by `offset` in X and Z.
static void duplicate_selection(float offset)
{
    editor_fix_selection();

    if (editor_selection_count() == 0 || editor_is_playing())
    {
        return;
    }

    editor_begin_edit();

    int count = editor_scene.count;
    int primary = editor_scene.selected;
    int new_primary = -1;

    for (int i = 0; i < count && editor_scene.count < SCENE_MAX_OBJECTS; i++)
    {
        SceneObject* original = &editor_scene.objects[i];

        if (!original->selected)
        {
            continue;
        }

        SceneObject copy = *original;
        unique_name(original->name, copy.name, sizeof(copy.name));
        copy.mesh = copy.mesh ? edit_mesh_store_copy(copy.mesh) : 0;
        copy.position[0] += offset;
        copy.position[2] += editor_view_2d ? 0.0f : offset;
        original->selected = 0;

        if (i == primary)
        {
            new_primary = editor_scene.count;
        }

        editor_scene.objects[editor_scene.count++] = copy;
    }

    editor_scene.selected = new_primary >= 0 ? new_primary : editor_scene.count - 1;
}

void editor_duplicate_selected(void)
{
    duplicate_selection(1.0f);
}

void editor_clone_selected(void)
{
    duplicate_selection(0.0f);
}
