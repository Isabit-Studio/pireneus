// Impostors, in the editor : baked from the objects of the scene (authoring/impostor/impostor_bake.h), a few views in each
// frame so that the editor goes on, and kept in the project as assets.

#include "editor.h"

#include "impostor/impostor_bake.h"
#include "meshedit/edit_mesh_gpu.h"
#include "scene/scene_impostor.h"
#include "scene/scene_render.h"
#include "scene/scene_vegetation.h"

typedef struct
{
    char object[sizeof(((SceneObject*)0)->name)]; // the scene may change before its turn comes
    char terrain[ASSET_PATH_SIZE]; // for its vegetation, rather than for an object ; "" : for `object`
    int plant_type;
    ImpostorSettings settings;
    char path[ASSET_PATH_SIZE]; // "" : a new one
    bool shared;                // others will use it : without its own light
} Request;

static Request* requests;
static int request_count;
static int request_capacity;

static bool capturing;          // the first request
static bool captured;           // all of its views
static ImpostorSource source;
static int baked_count;         // since the queue was last empty
static int failed_count;
static int lighting_countdown;  // frames before the light that was just baked is in use

static const SceneObject* without_impostor; // one added from the menu has none yet : its component shows anyway

// The settings being chosen for the selected object's next bake.
static char chosen_for[sizeof(((SceneObject*)0)->name)];
static char chosen_asset[ASSET_PATH_SIZE];
static ImpostorSettings chosen;

// --- What can be done --------------------------------------------------------------------------------

static bool is_terrain(const SceneObject* object)
{
    return object->terrain[0] && !object->mesh && !object->model[0];
}

static void default_settings(const SceneObject* object, ImpostorSettings* out)
{
    const Impostor* impostor = object->impostor[0] ? asset_get_impostor(object->impostor) : NULL;

    if (impostor)
    {
        out->frames = impostor->header.frames;
        out->frame_size = impostor->header.frame_size;
        out->from_above = impostor->header.from_above;
        return;
    }

    // What floats is seen from below too.
    const Terrain* terrain = is_terrain(object) ? asset_get_terrain(object->terrain) : NULL;
    impostor_default_settings(out, !terrain || terrain->kind == TERRAIN_FLAT);
}

static int find_object(const char* name)
{
    for (int i = 0; i < editor_scene.count; i++)
    {
        if (SDL_strcmp(editor_scene.objects[i].name, name) == 0)
        {
            return i;
        }
    }

    return -1;
}

static const TerrainPlantType* find_plant_type(const Request* request)
{
    const Terrain* terrain = request->terrain[0] ? asset_get_terrain(request->terrain) : NULL;
    return terrain && terrain->plant_types[request->plant_type].model[0] ? &terrain->plant_types[request->plant_type] : NULL;
}

// What it's for, as an object ; NULL : it's gone. `plant` : where one is made, for what isn't of the scene.
static const SceneObject* find_requested(const Request* request, SceneObject* plant)
{
    if (request->terrain[0])
    {
        const TerrainPlantType* type = find_plant_type(request);

        if (type)
        {
            scene_vegetation_object(type, plant);
        }

        return type ? plant : NULL;
    }

    int index = find_object(request->object);
    return index >= 0 ? &editor_scene.objects[index] : NULL;
}

static void give_impostor(const Request* request, const char* path, bool begin_edit)
{
    int index = request->terrain[0] ? -1 : find_object(request->object);

    if (request->terrain[0])
    {
        terrain_set_plant_impostor(request->terrain, request->plant_type, path);
    }
    else if (index >= 0 && SDL_strcmp(editor_scene.objects[index].impostor, path) != 0)
    {
        if (begin_edit)
        {
            editor_begin_edit();
        }

        SDL_snprintf(editor_scene.objects[index].impostor, sizeof(editor_scene.objects[index].impostor), "%s", path);
    }
}

static bool is_queued(const char* name)
{
    for (int i = 0; i < request_count; i++)
    {
        if (!requests[i].terrain[0] && SDL_strcmp(requests[i].object, name) == 0)
        {
            return true;
        }
    }

    return false;
}

static Request* push_request(const ImpostorSettings* settings)
{
    if (request_count == request_capacity)
    {
        request_capacity = SDL_max(16, request_capacity * 2);
        requests = (Request*)SDL_realloc(requests, sizeof(Request) * (size_t)request_capacity);
    }

    Request* request = &requests[request_count++];
    SDL_zerop(request);
    request->settings = *settings;
    return request;
}

static void add_request(const SceneObject* object, const ImpostorSettings* settings)
{
    if (is_queued(object->name) || !scene_impostor_possible(object))
    {
        return;
    }

    Request* request = push_request(settings);
    SDL_snprintf(request->object, sizeof(request->object), "%s", object->name);
    SDL_snprintf(request->path, sizeof(request->path), "%s", object->impostor);

    // Its file may be that of others, which don't look like it any more : it then gets its own.
    uint64_t look = scene_impostor_look(object);

    for (int i = 0; i < editor_scene.count; i++)
    {
        const SceneObject* other = &editor_scene.objects[i];

        if (other == object || !object->impostor[0] || SDL_strcmp(other->impostor, object->impostor) != 0)
        {
            continue;
        }

        if (scene_impostor_look(other) == look)
        {
            request->shared = true;
        }
        else
        {
            request->path[0] = '\0';
        }
    }
}

bool impostors_plant_queued(const char* terrain, int type)
{
    for (int i = 0; i < request_count; i++)
    {
        if (requests[i].plant_type == type && SDL_strcmp(requests[i].terrain, terrain) == 0)
        {
            return true;
        }
    }

    return false;
}

void impostors_request_plant(const char* path, int index)
{
    const Terrain* terrain = asset_get_terrain(path);
    SceneObject object;

    if (!terrain || !terrain->plant_types[index].model[0] || impostors_plant_queued(path, index))
    {
        return;
    }

    const TerrainPlantType* type = &terrain->plant_types[index];
    ImpostorSettings settings;
    scene_vegetation_object(type, &object);
    default_settings(&object, &settings);

    // On a planet, or an island, some of them are seen from below.
    settings.from_above = type->impostor[0] ? settings.from_above : terrain->kind == TERRAIN_FLAT;

    Request* request = push_request(&settings);
    SDL_snprintf(request->object, sizeof(request->object), "%s", type->name[0] ? type->name : "Plant");
    SDL_snprintf(request->terrain, sizeof(request->terrain), "%s", path);
    SDL_snprintf(request->path, sizeof(request->path), "%s", type->impostor);
    request->plant_type = index;
    request->shared = true;

    // As for objects : a file that something else uses, and that looks otherwise, is left to it.
    uint64_t look = scene_impostor_look(&object);

    for (int i = 0; i < editor_scene.count && request->path[0]; i++)
    {
        if (SDL_strcmp(editor_scene.objects[i].impostor, request->path) == 0 && scene_impostor_look(&editor_scene.objects[i]) != look)
        {
            request->path[0] = '\0';
        }
    }

    for (int t = 0; t < TERRAIN_MAX_PLANT_TYPES && request->path[0]; t++)
    {
        const TerrainPlantType* other = &terrain->plant_types[t];

        if (t != index && other->model[0] && SDL_strcmp(other->impostor, request->path) == 0)
        {
            scene_vegetation_object(other, &object);
            request->path[0] = scene_impostor_look(&object) == look ? request->path[0] : '\0';
        }
    }
}

static void remove_request(void)
{
    SDL_memmove(requests, requests + 1, sizeof(Request) * (size_t)(request_count - 1));
    request_count--;
    capturing = captured = false;
}

// --- Baking ---------------------------------------------------------------------------------------------

// The smallest sphere around an object's vertices, from the middle of their box. A terrain's : found while it's captured.
static void find_sphere(const SceneObject* object)
{
    const MeshVertex* vertices = NULL;
    const uint32_t* indices = NULL;
    const LevelMeshPart* parts = NULL;
    int count = 0;
    int part_count = 1;
    source.radius = 0.0f;

    if (object->mesh)
    {
        const EditMeshGpu* mesh = edit_mesh_gpu_get(object->mesh);
        vertices = mesh ? mesh->geometry.vertices : NULL;
        indices = mesh ? mesh->geometry.indices : NULL;
        parts = mesh ? mesh->geometry.parts : NULL;
        part_count = mesh ? mesh->geometry.part_count : 0;
    }
    else if (object->model[0])
    {
        const LoadedModel* model = asset_get_model(object->model);
        vertices = model ? model->data.vertices : NULL;
        indices = model ? model->data.indices : NULL;
        count = model ? model->data.index_count : 0;
    }

    Vec3 low = vec3(1e30f, 1e30f, 1e30f);
    Vec3 high = vec3(-1e30f, -1e30f, -1e30f);
    Vec3 center = vec3(0.0f, 0.0f, 0.0f);

    for (int pass = 0; pass < 2 && vertices; pass++)
    {
        for (int p = 0; p < part_count; p++)
        {
            if (parts && parts[p].tool)
            {
                continue;
            }

            int first = parts ? parts[p].first_index : 0;
            int end = parts ? first + parts[p].index_count : count;

            for (int i = first; i < end; i++)
            {
                const MeshVertex* v = &vertices[indices[i]];
                Vec3 position = vec3(v->x, v->y, v->z);

                if (pass == 0)
                {
                    low = vec3(SDL_min(low.x, v->x), SDL_min(low.y, v->y), SDL_min(low.z, v->z));
                    high = vec3(SDL_max(high.x, v->x), SDL_max(high.y, v->y), SDL_max(high.z, v->z));
                }
                else
                {
                    source.radius = SDL_max(source.radius, vec3_length(vec3_sub(position, center)));
                }
            }
        }

        center = vec3_scale(vec3_add(low, high), 0.5f);
    }

    source.radius *= 1.01f; // not right at the images' edges
    source.center[0] = center.x;
    source.center[1] = center.y;
    source.center[2] = center.z;
}

// One that another object of the same look already has. Not if it holds that object's light.
static const char* find_existing(const SceneObject* object, const ImpostorSettings* settings)
{
    uint64_t look = scene_impostor_look(object);

    for (int i = 0; i < editor_scene.count; i++)
    {
        const SceneObject* other = &editor_scene.objects[i];

        if (other == object || !other->impostor[0] || scene_impostor_look(other) != look)
        {
            continue;
        }

        const Impostor* impostor = asset_get_impostor(other->impostor);

        if (impostor && impostor->header.look == look && impostor->header.light == 0 && impostor->header.frames == settings->frames &&
            impostor->header.frame_size == settings->frame_size && (impostor->header.from_above != 0) == (settings->from_above != 0))
        {
            return other->impostor;
        }
    }

    return NULL;
}

static void fail(const char* reason)
{
    editor_set_status("No impostor for '%s' : %s", requests[0].object, reason);
    impostor_capture_cancel();
    remove_request();
    failed_count++;
}

static void start_capture(void)
{
    SceneObject plant;
    const SceneObject* object = find_requested(&requests[0], &plant);

    if (!object)
    {
        remove_request(); // it's gone, or it's of another scene
        return;
    }

    if (object->hidden)
    {
        fail("it's hidden.");
        return;
    }

    const char* existing = requests[0].path[0] ? NULL : find_existing(object, &requests[0].settings);

    if (existing)
    {
        give_impostor(&requests[0], existing, true);
        baked_count++;
        remove_request();
        return;
    }

    SDL_zero(source);
    source.settings = requests[0].settings;
    source.look = scene_impostor_look(object);
    source.light = requests[0].shared ? 0 : scene_impostor_light(object);
    find_sphere(object);

    if (source.look == 0 || !impostor_capture_start(&source))
    {
        fail(source.look == 0 ? "there's nothing to see." : "the GPU doesn't have enough memory for it.");
        return;
    }

    capturing = true;
}

// Every object of the same look that was waiting for its own gets this one.
static void finish_capture(void)
{
    size_t size = 0;
    SceneObject plant;
    const SceneObject* object = find_requested(&requests[0], &plant);

    // It was changed meanwhile : what was seen is of no use. It's done again.
    if (object && scene_impostor_look(object) != source.look)
    {
        impostor_capture_cancel();
        capturing = captured = false;
        return;
    }

    void* file = impostor_capture_finish(&size);
    char path[ASSET_PATH_SIZE];
    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    SDL_snprintf(path, sizeof(path), "%s", requests[0].path);

    if (!file || !object || (!path[0] && !asset_new_path(asset_default_folder(ASSET_IMPOSTOR), requests[0].object, IMPOSTOR_EXTENSION, path, sizeof(path))))
    {
        SDL_free(file);
        fail("it couldn't be captured.");
        return;
    }

    asset_absolute_path(path, absolute, sizeof(absolute));

    if (!SDL_SaveFile(absolute, file, size))
    {
        SDL_free(file);
        fail(SDL_GetError());
        return;
    }

    SDL_free(file);
    wait_renderer_idle();
    asset_forget(path);
    asset_database_refresh();

    give_impostor(&requests[0], path, true);

    for (int r = 1; r < request_count; r++)
    {
        const SceneObject* other = find_requested(&requests[r], &plant);

        if (other && scene_impostor_look(other) == source.look &&
            SDL_memcmp(&requests[r].settings, &source.settings, sizeof(source.settings)) == 0)
        {
            give_impostor(&requests[r], path, false);
            SDL_memmove(&requests[r], &requests[r + 1], sizeof(Request) * (size_t)(request_count - r - 1));
            request_count--;
            r--;
            baked_count++;
        }
    }

    chosen_for[0] = '\0';
    baked_count++;
    remove_request();
}

// Several of the same look : they share one, without the light of any of them.
static void find_shared(void)
{
    for (int a = 0; a < request_count; a++)
    {
        SceneObject plants[2];
        const SceneObject* first = find_requested(&requests[a], &plants[0]);

        for (int b = a + 1; b < request_count && first; b++)
        {
            const SceneObject* second = find_requested(&requests[b], &plants[1]);

            if (second && scene_impostor_look(first) == scene_impostor_look(second))
            {
                requests[a].shared = requests[b].shared = true;
            }
        }
    }
}

static void request_selection(void)
{
    for (int i = 0; i < editor_scene.count; i++)
    {
        const SceneObject* object = &editor_scene.objects[i];

        if (object->selected || i == editor_scene.selected)
        {
            ImpostorSettings settings;
            default_settings(object, &settings);
            add_request(object, &settings);
        }
    }

    find_shared();
}

static bool is_outdated(const SceneObject* object)
{
    const Impostor* impostor = object->impostor[0] && scene_impostor_possible(object) ? asset_get_impostor(object->impostor) : NULL;
    uint64_t look = object->impostor[0] ? scene_impostor_look(object) : 0;
    return object->impostor[0] && look != 0 && (!impostor || impostor->header.look != look);
}

// Baked with a light that the object no longer has.
static bool has_old_light(const SceneObject* object)
{
    const Impostor* impostor = object->impostor[0] ? asset_get_impostor(object->impostor) : NULL;
    uint64_t light = impostor && impostor->header.light != 0 ? scene_impostor_light(object) : 0;
    return light != 0 && light != impostor->header.light;
}

static void request_outdated(bool light_only)
{
    for (int i = 0; i < editor_scene.count; i++)
    {
        const SceneObject* object = &editor_scene.objects[i];

        if (has_old_light(object) || (!light_only && is_outdated(object)))
        {
            ImpostorSettings settings;
            default_settings(object, &settings);
            add_request(object, &settings);
        }
    }

    find_shared();
}

void impostors_lighting_baked(void)
{
    lighting_countdown = 3;
}

bool impostors_baking(void)
{
    return request_count > 0;
}

void impostors_update(void)
{
    if (scene_impostor_previewed() >= 0 && (scene_impostor_previewed() != editor_scene.selected || editor_is_playing()))
    {
        scene_impostor_preview(-1);
    }

    // Those that hold a light follow it.
    if (lighting_countdown > 0 && !lighting_is_baking() && --lighting_countdown == 0)
    {
        request_outdated(true);
    }

    if (request_count == 0 || editor_is_playing() || lighting_is_baking())
    {
        return;
    }

    if (!capturing)
    {
        start_capture();
    }
    else if (captured)
    {
        finish_capture();
    }

    if (request_count > 0)
    {
        editor_set_status("Baking impostors : '%s', %d %%%s", requests[0].object, (int)(impostor_capture_progress() * 100.0f),
            request_count > 1 ? " ..." : "");
        return;
    }

    if (failed_count == 0 && baked_count > 0)
    {
        editor_set_status("Baked %d impostor%s.", baked_count, baked_count == 1 ? "" : "s");
    }

    baked_count = failed_count = 0;
}

void impostors_render(void)
{
    if (lighting_is_baking())
    {
        return; // the reflection probes may be using the frame : it goes on after them
    }

    bool is_due = capturing && !captured;
    const TerrainPlantType* type = is_due ? find_plant_type(&requests[0]) : NULL;
    int index = is_due && !requests[0].terrain[0] ? find_object(requests[0].object) : -1;

    if (index < 0 && !type)
    {
        captured = captured || capturing;
        return;
    }

    Render3DCamera camera;
    SDL_zero(camera);
    camera.view = camera.projection = mat4_identity();
    render3d_begin(&camera);

    if (type)
    {
        scene_vegetation_add_model(type);
    }
    else
    {
        scene_render_add_object(index);
    }

    captured = impostor_capture_render() != 0;
}

void impostors_reset(void)
{
    impostor_capture_cancel();
    request_count = baked_count = failed_count = lighting_countdown = 0;
    capturing = captured = false;
    without_impostor = NULL;
    chosen_for[0] = '\0';
    scene_impostor_preview(-1);
}

void impostors_shutdown(void)
{
    impostors_reset();
    impostor_capture_shutdown();
    SDL_free(requests);
    requests = NULL;
    request_capacity = 0;
}

// --- The interface ------------------------------------------------------------------------------------------

void impostors_draw_menu(void)
{
    int possible = 0;
    int outdated = 0;

    for (int i = 0; i < editor_scene.count; i++)
    {
        const SceneObject* object = &editor_scene.objects[i];
        possible += (object->selected || i == editor_scene.selected) && scene_impostor_possible(object);
        outdated += is_outdated(object) || has_old_light(object);
    }

    if (ImGui::MenuItem("Bake for the selection", NULL, false, possible > 0))
    {
        request_selection();
    }

    ImGui::SetItemTooltip("An image of each from all around, drawn in its place from afar. Those that look the same share one");

    char label[64];
    SDL_snprintf(label, sizeof(label), "Bake those out of date (%d)###outdated", outdated);

    if (ImGui::MenuItem(label, NULL, false, outdated > 0))
    {
        request_outdated(false);
    }

    ImGui::SetItemTooltip("The objects that changed since, which are drawn as they are until then");
    ImGui::Separator();

    if (ImGui::MenuItem("Cancel", NULL, false, request_count > 0))
    {
        impostors_reset();
        editor_set_status("Baking cancelled.");
    }
}

bool impostor_has_component(const SceneObject* object)
{
    return object->impostor[0] || (object == without_impostor && scene_impostor_possible(object));
}

bool impostor_cannot_add(const SceneObject* object)
{
    return !scene_impostor_possible(object) || impostor_has_component(object);
}

void impostor_add_component(SceneObject* object)
{
    without_impostor = object;
}

void impostor_remove_component(SceneObject* object)
{
    object->impostor[0] = '\0';
    without_impostor = NULL;
}

static bool choose_number(const char* label, int* value, const int* choices, int count, const char* format)
{
    char text[32];
    bool changed = false;
    SDL_snprintf(text, sizeof(text), format, *value, *value);

    if (ImGui::BeginCombo(label, text))
    {
        for (int i = 0; i < count; i++)
        {
            SDL_snprintf(text, sizeof(text), format, choices[i], choices[i]);

            if (ImGui::Selectable(text, choices[i] == *value))
            {
                *value = choices[i];
                changed = true;
            }
        }

        ImGui::EndCombo();
    }

    return changed;
}

bool impostor_component(SceneObject* object)
{
    static const int frame_choices[] = { 8, 12, 16 };
    static const int size_choices[] = { 64, 128, 256 };
    bool edit_started = false;

    if (editor_asset_slot("Asset", object->impostor, sizeof(object->impostor), ASSET_IMPOSTOR))
    {
        editor_begin_edit();
    }

    const Impostor* impostor = object->impostor[0] ? asset_get_impostor(object->impostor) : NULL;

    // Another object, or another asset : what it was made with.
    if (SDL_strcmp(chosen_for, object->name) != 0 || SDL_strcmp(chosen_asset, object->impostor) != 0)
    {
        SDL_snprintf(chosen_for, sizeof(chosen_for), "%s", object->name);
        SDL_snprintf(chosen_asset, sizeof(chosen_asset), "%s", object->impostor);
        default_settings(object, &chosen);
    }

    if (!scene_impostor_possible(object))
    {
        ImGui::TextDisabled("Not used : it's animated.");
        return false;
    }

    if (object->impostor[0])
    {
        Mat4 matrix = scene_object_matrix(object, editor_view_origin());
        ImGui::DragFloat("Distance", &object->impostor_distance, 0.5f, 0.0f, 100000.0f, object->impostor_distance > 0.0f ? "%.1f m" : "Automatic");
        edit_started |= ImGui::IsItemActivated();
        ImGui::SetItemTooltip("From where it's drawn instead of the object. 0 : as soon as its images are as sharp as the view");

        bool outdated = is_outdated(object);

        if (!impostor)
        {
            ImGui::TextDisabled("It can't be read : bake it again.");
        }
        else if (outdated)
        {
            ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1.0f), "Out of date : the object is drawn as it is.");
        }
        else
        {
            const SceneView* view = editor_camera();
            float fade = scene_impostor_fade(object, &impostor->header, &matrix, view);
            ImGui::TextDisabled("%s ; from %.0f m", fade >= 1.0f ? "In use" : fade > 0.0f ? "Fading in" : "Too close",
                scene_impostor_distance(object, &impostor->header, &matrix, view));

            if (has_old_light(object))
            {
                ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1.0f), "The lighting was baked again since.");
            }

            bool preview = scene_impostor_previewed() == editor_scene.selected;

            if (ImGui::Checkbox("Show it up close", &preview))
            {
                scene_impostor_preview(preview ? editor_scene.selected : -1);
            }

            ImGui::SetItemTooltip("In the editor only, while the object is selected");
        }

        ImGui::Spacing();
    }

    choose_number("Views", &chosen.frames, frame_choices, SDL_arraysize(frame_choices), "%d x %d");
    ImGui::SetItemTooltip("Spread all around the object. More of them : smoother when going around it");
    choose_number("View size", &chosen.frame_size, size_choices, SDL_arraysize(size_choices), "%d pixels");
    ImGui::SetItemTooltip("Larger : it can be used from closer");

    int from = chosen.from_above ? 0 : 1;

    if (ImGui::Combo("Seen from", &from, "Around and above\0Everywhere\0"))
    {
        chosen.from_above = from == 0;
    }

    ImGui::SetItemTooltip("Everywhere : also from below, for what floats or flies ; the views are then farther apart");

    int grid = chosen.frames * chosen.frame_size;
    int lit = scene_impostor_light(object) != 0;
    ImGui::TextDisabled("%d x %d, %.1f MB", grid, grid, (double)impostor_file_size(&chosen, lit, 0) / (1024.0 * 1024.0));

    bool waiting = is_queued(object->name);
    ImGui::BeginDisabled(waiting || editor_is_playing() || lighting_is_baking());

    if (ImGui::Button(waiting ? "Baking..." : object->impostor[0] ? "Bake again" : "Bake", ImVec2(-1.0f, 0.0f)))
    {
        add_request(object, &chosen);
    }

    ImGui::EndDisabled();
    return edit_started;
}
