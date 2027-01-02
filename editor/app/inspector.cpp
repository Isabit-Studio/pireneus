// The "Inspector" panel : the selected object, component after component.

#include "editor.h"

// A component of objects : some of SceneObject's fields. To add one : write these functions, and give it a line in the
// table below.
typedef struct
{
    const char* name;                       // its section's, and in "Add Component"
    bool (*has)(const SceneObject* object); // whether this object has one
    bool (*draw)(SceneObject* object);      // its fields. Returns whether a drag or a text edit started : one undo step
    void (*add)(SceneObject* object);       // NULL : not from "Add Component"
    void (*remove)(SceneObject* object);    // NULL : its section has no such button
} Component;

#define CHARACTER_SCRIPT "Character Controller"

// An asset slot of the selected object's, whose changes can be undone.
static bool asset_slot(const char* label, char* path, size_t path_size, int type)
{
    bool changed = editor_asset_slot(label, path, path_size, type);

    if (changed)
    {
        editor_begin_edit();
    }

    return changed;
}

// Under the slot of a material or physics material : a button to edit it, or what's wrong with it.
static void asset_edit_button(const char* path, bool found)
{
    if (!found)
    {
        ImGui::TextDisabled("Missing : '%s'", path);
        return;
    }

    ImGui::PushID(path);

    if (ImGui::Button("Edit"))
    {
        editor_open_asset_editor(path);
    }

    ImGui::SetItemTooltip("Changes it everywhere it's used");
    ImGui::PopID();
}

// The probes' densities, by their spacing : each is three times coarser than the one before.
void editor_name_spacings(float spacing, char out_texts[BAKE_MAX_PROBE_LEVELS][32], const char* out_names[BAKE_MAX_PROBE_LEVELS])
{
    for (int l = 0; l < BAKE_MAX_PROBE_LEVELS; l++)
    {
        SDL_snprintf(out_texts[l], 32, "%.2f m", spacing);
        out_names[l] = out_texts[l];
        spacing *= 3.0f;
    }
}

// --- What's drawn -----------------------------------------------------------------------------

static bool has_transform(const SceneObject* object)
{
    (void)object;
    return true;
}

static bool draw_transform(SceneObject* object)
{
    bool edit_started = false;

    ImGui::DragScalarN("Position", ImGuiDataType_Double, object->position, 3, 0.05f, NULL, NULL, "%.2f");
    edit_started |= ImGui::IsItemActivated();
    ImGui::DragFloat3("Rotation", object->rotation, 0.5f, 0.0f, 0.0f, "%.1f");
    edit_started |= ImGui::IsItemActivated();
    ImGui::DragFloat3("Scale", object->scale, 0.01f, 0.01f, 1000.0f, "%.2f");
    edit_started |= ImGui::IsItemActivated();

    return edit_started;
}

static bool has_mesh(const SceneObject* object)
{
    return object->mesh && edit_mesh_store_get(object->mesh);
}

static bool draw_mesh(SceneObject* object)
{
    const EditMesh* mesh = edit_mesh_store_get(object->mesh);
    ImGui::Text("%d vertices, %d edges, %d faces", mesh->vertex_count, mesh->edge_count, mesh->face_count);

    // The materials its faces use.
    for (int m = 0; m < mesh->material_count; m++)
    {
        int faces = 0;

        for (int f = 0; f < mesh->face_count; f++)
        {
            faces += mesh->faces[f].style.material == m;
        }

        if (faces > 0)
        {
            const char* name = SDL_strrchr(mesh->materials[m], '/');
            ImGui::BulletText("%s : %d face%s", name ? name + 1 : mesh->materials[m], faces, faces == 1 ? "" : "s");
        }
    }

    ImGui::TextDisabled("Edit it with the Level panel : 1 2 3 = vertices, edges, faces.");

    return false;
}

// An object that's nothing yet can become one.
static bool has_model(const SceneObject* object)
{
    return !object->mesh && (object->model[0] || (!object->sprite[0] && !object->tilemap[0] && !object->terrain[0] && !object->is_2d &&
        object->light_type == SCENE_LIGHT_NONE && !object->reflection_probe && !object->probe_volume && !object->scene[0]));
}

static bool draw_model(SceneObject* object)
{
    asset_slot("Model", object->model, sizeof(object->model), ASSET_MODEL);

    return false;
}

static bool has_animation(const SceneObject* object)
{
    const LoadedModel* model = object->model[0] && !object->mesh ? asset_get_model(object->model) : NULL;
    return model && model->data.rig && model->data.rig->clip_count > 0;
}

static bool draw_animation(SceneObject* object)
{
    const AnimRig* rig = asset_get_model(object->model)->data.rig;
    bool edit_started = false;

    if (ImGui::BeginCombo("Clip", object->animation[0] ? object->animation : "None"))
    {
        for (int i = -1; i < rig->clip_count; i++)
        {
            const char* name = i < 0 ? "" : rig->clips[i].name;
            ImGui::PushID(i);

            if (ImGui::Selectable(i < 0 ? "None" : name, SDL_strcmp(object->animation, name) == 0))
            {
                editor_begin_edit();
                SDL_snprintf(object->animation, sizeof(object->animation), "%s", name);
            }

            ImGui::PopID();
        }

        ImGui::EndCombo();
    }

    if (object->animation[0])
    {
        int clip = anim_rig_find_clip(rig, object->animation);

        if (clip < 0)
        {
            ImGui::TextDisabled("The model has no such clip.");
            return false;
        }

        ImGui::DragFloat("Speed", &object->animation_speed, 0.01f, -10.0f, 10.0f, "%.2f");
        edit_started |= ImGui::IsItemActivated();
        ImGui::SliderFloat("Start at", &object->animation_start, 0.0f, rig->clips[clip].duration, "%.2f s");
        edit_started |= ImGui::IsItemActivated();

        if (ImGui::IsItemEdited())
        {
            scene_animation_clear(); // shown from there
        }

        bool loop = object->animation_loop != 0;

        if (ImGui::Checkbox("Loop", &loop))
        {
            editor_begin_edit();
            object->animation_loop = loop;
        }

        if (ImGui::Checkbox("Preview in the editor", &editor_preview_animations))
        {
            scene_animation_clear();
        }

        ImGui::SetItemTooltip("Plays every animation of the scene outside play mode too");
    }

    return edit_started;
}

static bool has_sprite(const SceneObject* object)
{
    return (object->sprite[0] || object->is_2d) && !object->tilemap[0] && !object->model[0] && !object->mesh;
}

static bool draw_sprite(SceneObject* object)
{
    bool edit_started = false;

    asset_slot("Image", object->sprite, sizeof(object->sprite), ASSET_SPRITE);
    ImGui::DragFloat2("Size", object->sprite_size, 0.01f, 0.01f, 1000.0f, "%.2f m");
    edit_started |= ImGui::IsItemActivated();
    ImGui::DragFloat4("Region", object->sprite_region, 1.0f, 0.0f, 65536.0f, "%.0f");
    edit_started |= ImGui::IsItemActivated();

    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("x, y, width, height in pixels ; width 0 = the whole image");
    }

    ImGui::ColorEdit4("Tint", object->base_color);
    edit_started |= ImGui::IsItemActivated();

    return edit_started;
}

static bool has_tilemap(const SceneObject* object)
{
    return object->tilemap[0] != '\0';
}

static bool has_terrain(const SceneObject* object)
{
    return object->terrain[0] != '\0';
}

static bool has_material(const SceneObject* object)
{
    return object->override_material && !has_sprite(object) && !has_tilemap(object) && !has_terrain(object);
}

static void add_material(SceneObject* object)
{
    object->override_material = 1;
}

static void remove_material(SceneObject* object)
{
    object->override_material = 0;
}

static bool draw_material(SceneObject* object)
{
    bool edit_started = false;

    asset_slot("Asset", object->material, sizeof(object->material), ASSET_MATERIAL);
    ImGui::SetItemTooltip("A material from the Assets panel ; without one, the values below");

    if (object->material[0])
    {
        asset_edit_button(object->material, asset_get_material(object->material) != NULL);
        return false;
    }

    ImGui::ColorEdit4("Base color", object->base_color);
    edit_started |= ImGui::IsItemActivated();
    ImGui::SliderFloat("Metallic", &object->metallic, 0.0f, 1.0f);
    edit_started |= ImGui::IsItemActivated();
    ImGui::SliderFloat("Roughness", &object->roughness, 0.0f, 1.0f);
    edit_started |= ImGui::IsItemActivated();
    ImGui::DragFloat3("Emissive", object->emissive, 0.05f, 0.0f, 1000.0f, "%.2f");
    edit_started |= ImGui::IsItemActivated();
    ImGui::DragFloat2("UV scale", object->uv_scale, 0.05f, 0.01f, 1000.0f, "%.2f");
    edit_started |= ImGui::IsItemActivated();
    asset_slot("Albedo", object->albedo_texture, sizeof(object->albedo_texture), ASSET_TEXTURE);
    asset_slot("Normal", object->normal_texture, sizeof(object->normal_texture), ASSET_TEXTURE);
    asset_slot("Metal/Rough", object->metallic_roughness_texture, sizeof(object->metallic_roughness_texture), ASSET_TEXTURE);

    return edit_started;
}

// --- Physics ----------------------------------------------------------------------------------

static bool has_body(const SceneObject* object)
{
    return object->body_type != SCENE_BODY_NONE || editor_script_makes_body(object);
}

static bool has_own_body(const SceneObject* object)
{
    return object->body_type != SCENE_BODY_NONE && !editor_script_makes_body(object);
}

static void add_body(SceneObject* object)
{
    object->body_type = SCENE_BODY_DYNAMIC;
}

static void add_static_collider(SceneObject* object)
{
    object->body_type = SCENE_BODY_STATIC;
}

static void remove_body(SceneObject* object)
{
    object->body_type = SCENE_BODY_NONE;
}

// A script of the engine's own (src/script/builtin) : shown with the others.
static bool has_character(const SceneObject* object)
{
    return scene_object_find_script((SceneObject*)object, CHARACTER_SCRIPT) != NULL;
}

static void add_character(SceneObject* object)
{
    if (editor_add_script(object, CHARACTER_SCRIPT))
    {
        object->layer = 1;
    }
}

// What it collides with, and which physics engine it's in.
void editor_draw_collision(SceneObject* object)
{
    const ProjectSettings* settings = &editor_project.settings;

    if (ImGui::BeginCombo("Layer", settings->layer_names[SDL_clamp(object->layer, 0, PROJECT_MAX_LAYERS - 1)]))
    {
        for (int i = 0; i < PROJECT_MAX_LAYERS; i++)
        {
            if (settings->layer_names[i][0] && ImGui::Selectable(settings->layer_names[i], object->layer == i))
            {
                editor_begin_edit();
                object->layer = i;
            }
        }

        ImGui::EndCombo();
    }

    bool is_2d = object->is_2d != 0;

    if (ImGui::Checkbox("2D physics", &is_2d))
    {
        editor_begin_edit();
        object->is_2d = is_2d;
    }

    ImGui::SetItemTooltip("Box2D, in the XY plane, rather than Box3D : the two never meet");
}

static bool draw_body(SceneObject* object)
{
    bool edit_started = false;

    static const char* const body_types[] = { "None", "Static", "Kinematic", "Dynamic" };
    static const char* const colliders[] = { "Auto", "Box", "Sphere", "Capsule", "Convex hull", "Triangle mesh" };

    int body_type = object->body_type;
    int collider = object->collider;

    if (ImGui::Combo("Type", &body_type, body_types, 4))
    {
        editor_begin_edit();
        object->body_type = body_type;
    }

    if (ImGui::Combo("Collider", &collider, colliders, object->is_2d ? 4 : 6))
    {
        editor_begin_edit();
        object->collider = collider;
    }

    asset_slot("Material", object->physics_material, sizeof(object->physics_material), ASSET_PHYSICS_MATERIAL);
    ImGui::SetItemTooltip("A physics material from the Assets panel ; without one, the values below");

    if (object->physics_material[0])
    {
        const PhysicsMaterial* material = asset_get_physics_material(object->physics_material);

        if (material)
        {
            ImGui::TextDisabled("Density %.2f, friction %.2f, restitution %.2f", material->density, material->friction, material->restitution);
        }

        asset_edit_button(object->physics_material, material != NULL);
    }
    else
    {
        ImGui::DragFloat("Density", &object->density, 0.05f, 0.001f, 1000.0f, "%.2f");
        edit_started |= ImGui::IsItemActivated();
        ImGui::SliderFloat("Friction", &object->friction, 0.0f, 2.0f);
        edit_started |= ImGui::IsItemActivated();
        ImGui::SliderFloat("Restitution", &object->restitution, 0.0f, 1.0f);
        edit_started |= ImGui::IsItemActivated();
    }

    bool is_trigger = object->is_trigger != 0;

    if (ImGui::Checkbox("Trigger", &is_trigger))
    {
        editor_begin_edit();
        object->is_trigger = is_trigger;
    }

    ImGui::SetItemTooltip("It stops nothing : scripts are told of what goes in and out of it");
    editor_draw_collision(object);

    return edit_started;
}

// --- Light ------------------------------------------------------------------------------------

static bool has_light(const SceneObject* object)
{
    return object->light_type != SCENE_LIGHT_NONE;
}

static void add_light(SceneObject* object)
{
    object->light_type = SCENE_LIGHT_POINT;
}

static void remove_light(SceneObject* object)
{
    object->light_type = SCENE_LIGHT_NONE;
}

static bool draw_light(SceneObject* object)
{
    bool edit_started = false;

    static const char* const types[] = { "Point", "Spot" };
    int type = object->light_type - SCENE_LIGHT_POINT;

    if (ImGui::Combo("Type", &type, types, 2))
    {
        editor_begin_edit();
        object->light_type = SCENE_LIGHT_POINT + type;
    }

    ImGui::ColorEdit3("Color", object->light_color);
    edit_started |= ImGui::IsItemActivated();
    ImGui::DragFloat("Intensity", &object->light_intensity, 0.1f, 0.0f, 100000.0f, "%.2f");
    edit_started |= ImGui::IsItemActivated();
    ImGui::SetItemTooltip("The irradiance at 1 m, in the sun's units");
    ImGui::DragFloat("Range", &object->light_range, 0.05f, 0.1f, 1000.0f, "%.2f m");
    edit_started |= ImGui::IsItemActivated();

    if (object->light_type == SCENE_LIGHT_SPOT)
    {
        ImGui::SliderFloat("Angle", &object->light_spot_angle, 1.0f, 170.0f, "%.0f deg");
        edit_started |= ImGui::IsItemActivated();
        ImGui::SliderFloat("Softness", &object->light_spot_softness, 0.0f, 1.0f);
        edit_started |= ImGui::IsItemActivated();
        ImGui::TextDisabled("Points along the object's -Y.");
    }

    bool shadows = object->light_shadows != 0;

    if (ImGui::Checkbox("Cast shadows", &shadows))
    {
        editor_begin_edit();
        object->light_shadows = shadows;
    }

    static const char* const modes[] = { "Realtime", "Mixed", "Baked" };

    if (ImGui::Combo("Mode", &object->light_mode, modes, 3))
    {
        editor_begin_edit();
    }

    ImGui::SetItemTooltip("Realtime : nothing baked. Mixed : direct light live, bounces baked.\n"
        "Baked : all in the lightmaps and probes (Lighting > Bake), free at runtime.");

    return edit_started;
}

static bool has_reflection_probe(const SceneObject* object)
{
    return object->reflection_probe != 0;
}

static void add_reflection_probe(SceneObject* object)
{
    object->reflection_probe = 1;
}

static void remove_reflection_probe(SceneObject* object)
{
    object->reflection_probe = 0;
}

static bool draw_reflection_probe(SceneObject* object)
{
    bool edit_started = false;

    ImGui::DragFloat3("Box size", object->probe_box, 0.05f, 0.1f, 1000.0f, "%.2f m");
    edit_started |= ImGui::IsItemActivated();
    ImGui::SetItemTooltip("What reflects it, and the walls its reflections are projected on (centered, not rotated)");
    ImGui::DragFloat("Blend", &object->probe_blend, 0.02f, 0.01f, 50.0f, "%.2f m");
    edit_started |= ImGui::IsItemActivated();
    static const char* const resolutions[] = { "64", "128", "256", "512" };
    int resolution = object->probe_resolution <= 64 ? 0 : object->probe_resolution <= 128 ? 1 : object->probe_resolution <= 256 ? 2 : 3;

    if (ImGui::Combo("Resolution", &resolution, resolutions, 4))
    {
        editor_begin_edit();
        object->probe_resolution = 64 << resolution;
    }

    ImGui::TextDisabled("Captured by Lighting > Bake lighting.");

    return edit_started;
}

static bool has_probe_volume(const SceneObject* object)
{
    return object->probe_volume != SCENE_PROBE_VOLUME_NONE;
}

static void add_probe_volume(SceneObject* object)
{
    object->probe_volume = SCENE_PROBE_VOLUME_LOCAL;
}

static void remove_probe_volume(SceneObject* object)
{
    object->probe_volume = SCENE_PROBE_VOLUME_NONE;
}

static bool draw_probe_volume(SceneObject* object)
{
    bool edit_started = false;
    const BakeSettings* bake = &editor_project.bake;
    int type = object->probe_volume - SCENE_PROBE_VOLUME_LOCAL;

    if (ImGui::Combo("Mode", &type, probe_volume_names + SCENE_PROBE_VOLUME_LOCAL, 3))
    {
        editor_begin_edit();
        object->probe_volume = SCENE_PROBE_VOLUME_LOCAL + type;
    }

    ImGui::SetItemTooltip("Local : %s\nScene : %s\nWorld : %s\nWhere several overlap, Local wins over Scene, Scene over World, then the smallest.",
        probe_volume_help[SCENE_PROBE_VOLUME_LOCAL], probe_volume_help[SCENE_PROBE_VOLUME_SCENE], probe_volume_help[SCENE_PROBE_VOLUME_WORLD]);

    if (object->probe_volume == SCENE_PROBE_VOLUME_LOCAL)
    {
        ImGui::DragFloat3("Size", object->probe_volume_size, 0.05f, 0.1f, 10000.0f, "%.2f m");
        edit_started |= ImGui::IsItemActivated();
        ImGui::SetItemTooltip("Times the object's scale ; it moves and turns with it");

        if (ImGui::Button("Fit to scene"))
        {
            editor_begin_edit();
            lighting_fit_probe_volume(object, false);
        }

        ImGui::SetItemTooltip("Around the static geometry as it is now");
        ImGui::SameLine();
        ImGui::BeginDisabled(editor_selection_count() < 2);

        if (ImGui::Button("Fit to selection"))
        {
            editor_begin_edit();
            lighting_fit_probe_volume(object, true);
        }

        ImGui::EndDisabled();

        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
        {
            ImGui::SetTooltip("Around the other selected objects : select them, then this volume last");
        }
    }

    bool override_spacing = object->probe_volume_override != 0;

    if (ImGui::Checkbox("Override spacing", &override_spacing))
    {
        editor_begin_edit();
        object->probe_volume_override = override_spacing;
    }

    ImGui::SetItemTooltip("Off : the project's densities (Project Settings > Lighting). On : some of them");

    if (override_spacing)
    {
        char texts[BAKE_MAX_PROBE_LEVELS][32];
        const char* names[BAKE_MAX_PROBE_LEVELS];
        editor_name_spacings(bake->probe_spacing, texts, names);
        int* levels = object->probe_volume_levels;
        int finest = SDL_min(levels[0], bake->probe_levels - 1);
        int coarsest = SDL_min(levels[1], bake->probe_levels - 1);

        if (ImGui::Combo("Min spacing", &finest, names, bake->probe_levels))
        {
            editor_begin_edit();
            levels[0] = finest;
            levels[1] = SDL_max(levels[1], finest);
        }

        ImGui::SetItemTooltip("Between probes, where there's geometry");

        if (ImGui::Combo("Max spacing", &coarsest, names, bake->probe_levels))
        {
            editor_begin_edit();
            levels[1] = coarsest;
            levels[0] = SDL_min(levels[0], coarsest);
        }

        ImGui::SetItemTooltip("Between probes, in empty space. The same as the minimum : as dense everywhere");
    }

    ImGui::TextDisabled(bake->probe_spacing > 0.0f ? "Placed by Lighting > Bake lighting." : "No probes : the project's min spacing is 0.");

    return edit_started;
}

// --- Another scene, placed here ---------------------------------------------------------------

// As with sounds : one added from the menu has no scene yet.
static const SceneObject* placement_without_scene;

static bool has_placed_scene(const SceneObject* object)
{
    return object->scene[0] || object == placement_without_scene;
}

static void add_placed_scene(SceneObject* object)
{
    placement_without_scene = object;
}

static void remove_placed_scene(SceneObject* object)
{
    object->scene[0] = '\0';
    placement_without_scene = NULL;
}

static bool draw_placed_scene(SceneObject* object)
{
    asset_slot("Scene", object->scene, sizeof(object->scene), ASSET_SCENE);

    if (!object->scene[0])
    {
        return false;
    }

    const char* problem = editor_placed_scene_problem(object);

    if (problem)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.6f, 0.3f, 1.0f));
        ImGui::TextWrapped("%s", problem);
        ImGui::PopStyleColor();
        return false;
    }

    ImGui::TextDisabled("%d objects", editor_placed_scene_size(object));
    ImGui::SetItemTooltip("Moved and turned with this one, not scaled");
    ImGui::BeginDisabled(editor_dirty || editor_is_playing());

    if (ImGui::Button(ICON_FOLDER_OPEN " Open it"))
    {
        editor_load_scene(object->scene);
    }

    ImGui::EndDisabled();

    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    {
        ImGui::SetTooltip(editor_dirty ? "Save this scene first" : "To edit it, wherever it's placed");
    }

    return false;
}

// --- Sound ------------------------------------------------------------------------------------

// One added from the menu has no clip yet : it stays visible to receive one.
static const SceneObject* audio_without_clip;

static bool has_audio(const SceneObject* object)
{
    return object->audio[0] || object == audio_without_clip;
}

static void add_audio(SceneObject* object)
{
    audio_without_clip = object;
}

static void remove_audio(SceneObject* object)
{
    object->audio[0] = '\0';
    audio_without_clip = NULL;
}

static bool draw_audio(SceneObject* object)
{
    bool edit_started = false;

    asset_slot("Clip", object->audio, sizeof(object->audio), ASSET_AUDIO);
    ImGui::SliderFloat("Volume", &object->audio_volume, 0.0f, 1.0f);
    edit_started |= ImGui::IsItemActivated();

    bool loop = object->audio_loop != 0;
    bool autoplay = object->audio_autoplay != 0;
    bool music = object->audio_is_music != 0;
    bool spatial = object->audio_3d != 0;

    if (ImGui::Checkbox("Loop", &loop)) { editor_begin_edit(); object->audio_loop = loop; }
    ImGui::SameLine();
    if (ImGui::Checkbox("Play on start", &autoplay)) { editor_begin_edit(); object->audio_autoplay = autoplay; }
    if (ImGui::Checkbox("Music", &music)) { editor_begin_edit(); object->audio_is_music = music; }
    ImGui::SameLine();
    if (ImGui::Checkbox("3D", &spatial)) { editor_begin_edit(); object->audio_3d = spatial; }

    return edit_started;
}

// --- Static -----------------------------------------------------------------------------------

static const char* const static_modes[] = { "Automatic", "Always", "Never" }; // SceneStaticMode

static const struct { const char* name; int use; const char* tooltip; } static_uses[] = {
    { "Lightmaps", SCENE_STATIC_FOR_LIGHTING, "Lit by the lightmaps, and in the baked light and shadows of what's around it.\n"
        "Without : it's lit by the light probes, as what moves" },
    { "HLOD", SCENE_STATIC_FOR_HLOD, "From afar, drawn as a part of a proxy : a single mesh made of all that's around it.\n"
        "Without : always drawn itself, whatever the distance" },
    { "World cells", SCENE_STATIC_FOR_WORLD, "In a partitioned scene, comes and goes with the cell it's in.\n"
        "Without : followed on its own, as what moves" }
};

// Why an object isn't static though it may be meant to be. NULL : it is, or it's what was asked for.
static const char* why_moving(const SceneObject* object)
{
    if (scene_object_is_static(object) || object->static_mode == SCENE_STATIC_NEVER)
    {
        return NULL;
    }

    return object->animation[0] ? "it's animated" :
        object->body_type != SCENE_BODY_NONE && object->body_type != SCENE_BODY_STATIC ? "its body moves" : "it has a script";
}

// For all of the selection : a level has hundreds of them.
static void draw_static(SceneObject* object)
{
    int mode = object->static_mode;
    bool is_static = scene_object_is_static(object);
    const char* why = why_moving(object);
    char preview[64];
    SDL_snprintf(preview, sizeof(preview), "%s%s", static_modes[mode], mode != SCENE_STATIC_AUTOMATIC ? "" : is_static ? " : yes" : " : no");

    if (ImGui::BeginCombo("Static", preview))
    {
        for (int i = 0; i < (int)SDL_arraysize(static_modes); i++)
        {
            if (ImGui::Selectable(static_modes[i], i == mode) && i != mode)
            {
                editor_begin_edit();

                for (int o = 0; o < editor_scene.count; o++)
                {
                    if (editor_scene.objects[o].selected || &editor_scene.objects[o] == object)
                    {
                        editor_scene.objects[o].static_mode = i;
                    }
                }
            }
        }

        ImGui::EndCombo();
    }

    ImGui::SetItemTooltip("Static objects never move while the scene is played : they can be baked.\n"
        "Automatic : those that have no moving body, no animation and no script.\n"
        "Always : even with scripts, that never move them.\n"
        "Never : something else moves it, such as another object's script.");

    if (why && mode == SCENE_STATIC_ALWAYS)
    {
        ImGui::TextDisabled("It can't be : %s.", why);
    }

    if (!is_static)
    {
        return;
    }

    for (int u = 0; u < (int)SDL_arraysize(static_uses); u++)
    {
        bool used = !(object->static_exclude & static_uses[u].use);

        if (u > 0)
        {
            ImGui::SameLine();
        }

        if (ImGui::Checkbox(static_uses[u].name, &used))
        {
            editor_begin_edit();

            for (int o = 0; o < editor_scene.count; o++)
            {
                SceneObject* changed = &editor_scene.objects[o];

                if (changed->selected || changed == object)
                {
                    changed->static_exclude = used ? changed->static_exclude & ~static_uses[u].use : changed->static_exclude | static_uses[u].use;
                }
            }
        }

        ImGui::SetItemTooltip("%s", static_uses[u].tooltip);
    }
}

// --- The panel --------------------------------------------------------------------------------

static const Component components[] = {
    { "Transform", has_transform, draw_transform, NULL, NULL },
    { "Mesh", has_mesh, draw_mesh, NULL, NULL },
    { "Model", has_model, draw_model, NULL, NULL },
    { "Animation", has_animation, draw_animation, NULL, NULL },
    { "Sprite", has_sprite, draw_sprite, NULL, NULL },
    { "Tilemap", has_tilemap, tilemap_component, NULL, NULL },
    { "Terrain", has_terrain, terrain_component, NULL, NULL },
    { "Impostor", impostor_has_component, impostor_component, NULL, impostor_remove_component },
    { "Material", has_material, draw_material, add_material, remove_material },
    { "Rigid Body", has_own_body, draw_body, NULL, remove_body },
    { "Rigid Body", has_body, NULL, add_body, NULL }, // not with a script that makes one
    { "Static Collider", has_body, NULL, add_static_collider, NULL }, // a rigid body : only another way to add one
    { "Character Controller", has_character, NULL, add_character, NULL },
    { "Light", has_light, draw_light, add_light, remove_light },
    { "Reflection Probe", has_reflection_probe, draw_reflection_probe, add_reflection_probe, remove_reflection_probe },
    { "Adaptive Probe Volume", has_probe_volume, draw_probe_volume, add_probe_volume, remove_probe_volume },
    { "Audio Source", has_audio, draw_audio, add_audio, remove_audio },
    { "Placed Scene", has_placed_scene, draw_placed_scene, add_placed_scene, remove_placed_scene },
    { "Impostor", impostor_cannot_add, NULL, impostor_add_component, NULL } // only to what can have one
};

#define COMPONENT_COUNT ((int)(sizeof(components) / sizeof(components[0])))

// A component's section. Returns whether an edit started.
static bool draw_component(const Component* component, SceneObject* object)
{
    float right_edge = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    bool open = ImGui::CollapsingHeader(component->name, ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_AllowOverlap);
    bool edit_started = false;
    bool removed = false;
    ImGui::PushID(component->name); // several have fields of the same name

    if (component->remove)
    {
        ImGui::SameLine(right_edge - 22.0f);
        removed = ImGui::SmallButton(ICON_TRASH);
    }

    if (open)
    {
        edit_started = component->draw(object);
    }

    if (removed)
    {
        editor_begin_edit();
        component->remove(object);
    }

    ImGui::PopID();
    return edit_started;
}

void editor_draw_inspector(bool* open)
{
    ImGuiIO& io = ImGui::GetIO();

    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 312, 350), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(300, 500), ImGuiCond_FirstUseEver);

    if (!ImGui::Begin("Inspector", open))
    {
        ImGui::End();
        return;
    }

    if (editor_scene.selected < 0)
    {
        ImGui::TextDisabled("Nothing selected.");
        ImGui::End();
        return;
    }

    int selection = editor_selection_count();

    if (selection > 1)
    {
        ImGui::TextDisabled("%d objects selected : this is the last one clicked.", selection);
    }

    SceneObject* object = &editor_scene.objects[editor_scene.selected];
    bool edit_started = false;

    ImGui::PushItemWidth(170);

    bool active = object->state == SCENE_OBJECT_ACTIVE;
    ImGui::BeginDisabled(editor_is_playing()); // the scripts' then

    if (ImGui::Checkbox("##active", &active))
    {
        editor_begin_edit();
        object->state = active ? SCENE_OBJECT_ACTIVE : SCENE_OBJECT_INACTIVE;
    }

    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Active : else it isn't in the game, until a script makes it so, or makes copies of it");
    ImGui::SameLine();
    ImGui::PushItemWidth(140);
    ImGui::InputText("Name", object->name, sizeof(object->name));
    edit_started |= ImGui::IsItemActivated();
    ImGui::PopItemWidth();
    draw_static(object);

    if (editor_scene.partition.grid != SCENE_GRID_NONE)
    {
        bool always_loaded = object->always_loaded != 0;

        if (ImGui::Checkbox("Always loaded", &always_loaded))
        {
            editor_begin_edit();
            object->always_loaded = always_loaded;
        }

        ImGui::SetItemTooltip("There wherever players are, rather than only near it. With what its scripts refer to");
    }

    for (int i = 0; i < COMPONENT_COUNT; i++)
    {
        if (components[i].draw && components[i].has(object))
        {
            edit_started |= draw_component(&components[i], object);
        }
    }

    edit_started |= editor_draw_script_components(object);

    ImGui::Separator();

    if (ImGui::Button(ICON_PLUS " Add Component", ImVec2(-1.0f, 0.0f)))
    {
        ImGui::OpenPopup("add_component");
    }

    if (ImGui::BeginPopup("add_component"))
    {
        for (int i = 0; i < COMPONENT_COUNT; i++)
        {
            if (components[i].add && ImGui::MenuItem(components[i].name, NULL, false, !components[i].has(object)))
            {
                editor_begin_edit();
                components[i].add(object);
            }
        }

        ImGui::Separator();
        editor_draw_add_script_items(object);
        ImGui::EndPopup();
    }

    // Dropping an asset on the inspector's button area assigns it by type.
    const char* audio = editor_accept_asset(ASSET_AUDIO);

    if (audio)
    {
        editor_begin_edit();
        SDL_snprintf(object->audio, sizeof(object->audio), "%s", audio);
    }

    ImGui::PopItemWidth();

    if (edit_started)
    {
        editor_begin_edit();
    }

    ImGui::End();
}
