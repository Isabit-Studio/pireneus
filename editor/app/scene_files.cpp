// Scenes, new, opened and saved ; and the project's settings.

#include "editor.h"

#include "assets/builtin_materials.h"
#include "scene/scene_file.h"
#include "scene/scene_render.h"

char editor_scene_path[ASSET_PATH_SIZE];

static void create_default_scene(Scene* scene, int template_kind)
{
    scene_init(scene);

    if (template_kind == PROJECT_TEMPLATE_2D)
    {
        SceneObject* ground = &scene->objects[scene->count++];
        scene_object_init(ground, "Ground");
        ground->is_2d = 1;
        ground->body_type = SCENE_BODY_STATIC;
        ground->sprite_size[0] = 24.0f;
        ground->sprite_size[1] = 1.0f;
        ground->position[1] = -3.0f;
        ground->base_color[0] = 0.35f;
        ground->base_color[1] = 0.45f;
        ground->base_color[2] = 0.35f;

        SceneObject* player = &scene->objects[scene->count++];
        scene_object_init(player, "Player");
        player->is_2d = 1;
        scene_object_add_script(player, "Character Controller");
        player->layer = 1;
        player->sprite_size[0] = 0.7f;
        player->sprite_size[1] = 1.4f;
        player->base_color[0] = 0.9f;
        player->base_color[1] = 0.6f;
        player->base_color[2] = 0.2f;

        for (int i = 0; i < 5; i++)
        {
            SceneObject* box = &scene->objects[scene->count++];
            char name[32];
            SDL_snprintf(name, sizeof(name), "Crate %d", i + 1);
            scene_object_init(box, name);
            box->is_2d = 1;
            box->body_type = SCENE_BODY_DYNAMIC;
            box->position[0] = 2.0f + (float)(i % 2) * 0.1f;
            box->position[1] = -2.0f + (float)i * 1.05f;
            box->base_color[0] = 0.55f;
            box->base_color[1] = 0.4f;
            box->base_color[2] = 0.25f;
        }

        return;
    }

    // The ground : a slab of level geometry, its top at y = 0.
    EditShapeParams slab;
    edit_mesh_default_shape(&slab, EDIT_SHAPE_BOX);
    const float slab_size[3] = { 30.0f, 0.5f, 30.0f };

    SceneObject* ground = &scene->objects[scene->count++];
    scene_object_init(ground, "Ground");
    ground->mesh = edit_mesh_store_add(edit_mesh_make_shape(&slab, slab_size, ASSET_DEFAULT_MATERIAL));
    ground->position[1] = -0.25f;
    ground->body_type = SCENE_BODY_STATIC;

    SceneObject* player = &scene->objects[scene->count++];
    scene_object_init(player, "Player");
    SDL_snprintf(player->model, sizeof(player->model), SCENE_BUILTIN_PREFIX "cylinder");
    player->position[1] = 1.2f;
    player->position[2] = 4.0f;
    player->scale[0] = player->scale[2] = 0.4f;
    player->scale[1] = 0.9f;
    scene_object_add_script(player, "Character Controller");
    player->layer = 1;
    player->override_material = 1;
    player->base_color[0] = 0.9f;
    player->base_color[1] = 0.55f;
    player->base_color[2] = 0.15f;
    player->roughness = 0.35f;

    static const struct { float x, y, z, r, g, b, metallic, roughness; const char* model; } props[] = {
        { 0.0f, 1.0f, 0.0f, 0.7f, 0.1f, 0.1f, 0.0f, 0.4f, "cube" },
        { 0.1f, 3.05f, 0.0f, 0.1f, 0.3f, 0.75f, 0.0f, 0.25f, "cube" },
        { 3.5f, 1.0f, -1.0f, 0.95f, 0.8f, 0.45f, 1.0f, 0.2f, "sphere" },
        { -3.5f, 1.0f, -1.5f, 0.75f, 0.75f, 0.78f, 1.0f, 0.08f, "sphere" }
    };

    for (size_t i = 0; i < sizeof(props) / sizeof(props[0]); i++)
    {
        SceneObject* object = &scene->objects[scene->count++];
        char name[32];
        SDL_snprintf(name, sizeof(name), "Prop %d", (int)i + 1);
        scene_object_init(object, name);
        SDL_snprintf(object->model, sizeof(object->model), SCENE_BUILTIN_PREFIX "%s", props[i].model);
        object->position[0] = props[i].x;
        object->position[1] = props[i].y;
        object->position[2] = props[i].z;
        object->body_type = SCENE_BODY_DYNAMIC;
        object->override_material = 1;
        object->base_color[0] = props[i].r;
        object->base_color[1] = props[i].g;
        object->base_color[2] = props[i].b;
        object->metallic = props[i].metallic;
        object->roughness = props[i].roughness;
        object->layer = 3;
    }
}

int editor_create_scene_file(const char* relative_path)
{
    char path[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    asset_absolute_path(relative_path, path, sizeof(path));

    // Its meshes stay in the store until the next collection : nothing else refers to them.
    Scene* scene = (Scene*)SDL_malloc(sizeof(Scene));
    create_default_scene(scene, editor_project.template_kind);
    int saved = scene_save(scene, path);
    SDL_free(scene);

    return saved;
}

void editor_new_scene(void)
{
    if (editor_is_playing())
    {
        return;
    }

    create_default_scene(&editor_scene, editor_project.template_kind);
    SDL_snprintf(editor_scene_path, sizeof(editor_scene_path), "Assets/Scenes/Untitled.scene");
    editor_clear_history();
    level_editor_reset();
    tilemap_editor_reset();
    terrain_editor_reset();
    impostors_reset();
    lighting_scene_loaded();
    hlod_scene_loaded();
    scene_render_clear();
    editor_dirty = 1;
    editor_set_status("New scene.");
}

bool editor_save_scene(void)
{
    if (editor_is_playing())
    {
        editor_set_status("Stop playing before saving.");
        return false;
    }

    editor_store_view(&editor_scene);

    char path[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    asset_absolute_path(editor_scene_path, path, sizeof(path));

    if (!scene_save(&editor_scene, path))
    {
        editor_set_status("Could not save '%s'.", editor_scene_path);
        return false;
    }

    if (!tilemap_save_all() || !terrain_save_all())
    {
        return false; // it said which one
    }

    editor_dirty = 0;
    editor_set_status("Saved '%s' (%d objects).", editor_scene_path, editor_scene.count);
    asset_database_refresh();
    hlod_scene_changed();

    return true;
}

bool editor_load_scene(const char* relative_path)
{
    if (editor_is_playing())
    {
        return false;
    }

    char copy[ASSET_PATH_SIZE];
    SDL_snprintf(copy, sizeof(copy), "%s", relative_path);

    char path[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    asset_absolute_path(copy, path, sizeof(path));

    scene_animation_clear();

    if (!scene_load(&editor_scene, path))
    {
        editor_set_status("Could not read '%s'.", copy);
        return false;
    }

    SDL_snprintf(editor_scene_path, sizeof(editor_scene_path), "%s", copy);
    editor_apply_view(&editor_scene);
    editor_clear_history();
    level_editor_reset();
    tilemap_editor_reset();
    terrain_editor_reset();
    impostors_reset();
    lighting_scene_loaded();
    hlod_scene_loaded();
    scene_render_clear();
    editor_dirty = 0;
    editor_set_status("Loaded '%s' (%d objects).", copy, editor_scene.count);

    return true;
}

void editor_save_project(void)
{
    if (project_save(&editor_project))
    {
        editor_set_status("Project settings saved.");
    }
    else
    {
        editor_set_status("Could not save the project's settings.");
    }
}
