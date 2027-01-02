// Worlds larger than a scene : the scenes placed in the one that's edited, as they're seen there, its partition, and the
// "World" panel. They're put together for good when it's played or built : world/world_build.h.
//
// What's placed is only looked at : it's edited by opening its own scene. The objects near the camera are drawn in a copy
// of the edited scene, in the slots that it leaves free, those of the objects that only place scenes included : all its
// other objects are where they are in it.

#include "editor.h"

#include <stddef.h>

#include "scene/scene_file.h"
#include "scene/scene_streaming.h"
#include "world/world_build.h"

#define FILES_CHECKED_EVERY 1000 // milliseconds : whether the placed scenes' files changed

typedef struct
{
    char path[SCENE_PATH_SIZE];
    WorldBuild* build;   // NULL : it can't be read
    float bounds[6];     // around all of it, from where it's placed
    bool has_bounds;
    SDL_Time changed;    // when its files last did
} PlacedContent;

// A placed scene that the camera may see.
typedef struct
{
    int owner;           // the object that places it
    const PlacedContent* content;
    float distance;
} SeenPlacement;

static ImVector<PlacedContent*> contents; // read once, whatever the number of times they're placed
static Scene shown;                // the edited one, and what's placed in it
static bool any_placed;            // else `shown` isn't used
static int placed_slots[SCENE_MAX_OBJECTS];  // in `shown` : what comes from placed scenes
static int placed_owners[SCENE_MAX_OBJECTS]; // and the edited scene's object it's there for
static int placed_count;
static int seen_count;             // objects the camera may see : not all of them are shown if there are too many
static uint64_t shown_signature;   // of all that says what's placed where
static WorldPos shown_from;
static bool show_cells;

// --- What placed scenes hold ------------------------------------------------------------------

static SDL_Time file_time(const char* path)
{
    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    SDL_PathInfo info;
    asset_absolute_path(path, absolute, sizeof(absolute));
    return SDL_GetPathInfo(absolute, &info) ? info.modify_time : 0;
}

static SDL_Time files_time(const PlacedContent* content)
{
    SDL_Time newest = file_time(content->path);

    for (int i = 0; content->build && i < world_build_scene_count(content->build); i++)
    {
        const SceneObject* objects;
        int count;
        newest = SDL_max(newest, file_time(world_build_scene(content->build, i, &objects, &count)));
    }

    return newest;
}

static void read_content(PlacedContent* content)
{
    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    WorldBuildOptions options;
    SDL_zero(options);
    world_build_free(content->build);
    content->build = NULL;
    content->has_bounds = false;
    asset_absolute_path(content->path, absolute, sizeof(absolute));
    Scene* scene = (Scene*)SDL_calloc(1, sizeof(Scene));

    if (scene_load(scene, absolute))
    {
        content->build = world_build_create(scene, content->path, &options);
    }

    SDL_free(scene);
    content->changed = files_time(content);

    for (int i = 0; content->build && i < world_build_count(content->build); i++)
    {
        SceneObject object;
        float local[6];
        world_build_object(content->build, i, &object);
        editor_object_bounds(&object, local);
        Mat4 matrix = scene_object_matrix(&object, world_pos(0.0, 0.0, 0.0));

        for (int c = 0; c < 8; c++)
        {
            float p[4];
            mat4_transform(matrix, local[(c & 1) ? 3 : 0], local[(c & 2) ? 4 : 1], local[(c & 4) ? 5 : 2], 1.0f, p);

            for (int axis = 0; axis < 3; axis++)
            {
                content->bounds[axis] = content->has_bounds ? SDL_min(content->bounds[axis], p[axis]) : p[axis];
                content->bounds[axis + 3] = content->has_bounds ? SDL_max(content->bounds[axis + 3], p[axis]) : p[axis];
            }

            content->has_bounds = true;
        }
    }
}

static const PlacedContent* get_content(const char* path)
{
    for (int i = 0; i < contents.Size; i++)
    {
        if (SDL_strcmp(contents[i]->path, path) == 0)
        {
            return contents[i];
        }
    }

    PlacedContent* content = (PlacedContent*)SDL_calloc(1, sizeof(PlacedContent));
    SDL_snprintf(content->path, sizeof(content->path), "%s", path);
    contents.push_back(content);
    read_content(content);
    return content;
}

// Whether the edited scene is somewhere in it : it can't be placed in itself.
static bool holds_edited_scene(const PlacedContent* content)
{
    for (int i = 0; content->build && i < world_build_scene_count(content->build); i++)
    {
        const SceneObject* objects;
        int count;

        if (SDL_strcmp(world_build_scene(content->build, i, &objects, &count), editor_scene_path) == 0)
        {
            return true;
        }
    }

    return false;
}

static const PlacedContent* usable_content(const SceneObject* object)
{
    const PlacedContent* content = object->scene[0] ? get_content(object->scene) : NULL;
    return content && content->build && !holds_edited_scene(content) ? content : NULL;
}

// Files that were saved, from here or from elsewhere, are read again.
static bool refresh_contents(void)
{
    static Uint64 last_check;
    Uint64 now = SDL_GetTicks();
    bool any = false;

    if (now - last_check < FILES_CHECKED_EVERY)
    {
        return false;
    }

    last_check = now;

    for (int i = 0; i < contents.Size; i++)
    {
        if (files_time(contents[i]) != contents[i]->changed)
        {
            read_content(contents[i]);
            any = true;
        }
    }

    return any;
}

void editor_world_clear(void)
{
    for (int i = 0; i < contents.Size; i++)
    {
        world_build_free(contents[i]->build);
        SDL_free(contents[i]);
    }

    contents.clear();
    any_placed = false;
    placed_count = 0;
    shown_signature = 0;
}

int editor_placed_meshes(uint32_t* out_meshes)
{
    int total = 0;

    for (int i = 0; i < contents.Size; i++)
    {
        for (int s = 0; contents[i]->build && s < world_build_scene_count(contents[i]->build); s++)
        {
            const SceneObject* objects;
            int count;
            world_build_scene(contents[i]->build, s, &objects, &count);

            for (int k = 0; k < count; k++)
            {
                if (objects[k].mesh)
                {
                    if (out_meshes)
                    {
                        out_meshes[total] = objects[k].mesh;
                    }

                    total++;
                }
            }
        }
    }

    return total;
}

int editor_placed_scene_bounds(const SceneObject* object, float out_bounds[6])
{
    const PlacedContent* content = usable_content(object);

    if (!content || !content->has_bounds)
    {
        return 0;
    }

    // Placed scenes aren't scaled, and who asks will scale it with the object.
    for (int axis = 0; axis < 3; axis++)
    {
        float scale = SDL_fabsf(object->scale[axis]) > 1e-6f ? SDL_fabsf(object->scale[axis]) : 1.0f;
        out_bounds[axis] = content->bounds[axis] / scale;
        out_bounds[axis + 3] = content->bounds[axis + 3] / scale;
    }

    return 1;
}

// --- The scene as it's shown ------------------------------------------------------------------

static uint64_t hash_bytes(uint64_t hash, const void* data, size_t size)
{
    for (size_t i = 0; i < size; i++)
    {
        hash = (hash ^ ((const uint8_t*)data)[i]) * 1099511628211ull;
    }

    return hash;
}

static uint64_t placements_signature(void)
{
    uint64_t hash = hash_bytes(14695981039346656037ull, editor_scene_path, SDL_strlen(editor_scene_path));
    hash = hash_bytes(hash, &editor_scene.count, sizeof(editor_scene.count));
    hash = hash_bytes(hash, &editor_scene.partition.view_distance, sizeof(float));

    for (int i = 0; i < editor_scene.count; i++)
    {
        const SceneObject* object = &editor_scene.objects[i];

        if (object->scene[0])
        {
            const int states[4] = { i, object->state, object->hidden, world_places_only(object) };
            hash = hash_bytes(hash, states, sizeof(states));
            hash = hash_bytes(hash, object->position, sizeof(object->position));
            hash = hash_bytes(hash, object->rotation, sizeof(object->rotation));
            hash = hash_bytes(hash, object->scene, SDL_strlen(object->scene));
        }
    }

    return hash;
}

static float placement_distance(const SceneObject* object, const PlacedContent* content, WorldPos from)
{
    SceneObject unscaled;
    SDL_zero(unscaled);
    SDL_memcpy(unscaled.position, object->position, sizeof(unscaled.position));
    SDL_memcpy(unscaled.rotation, object->rotation, sizeof(unscaled.rotation));
    unscaled.scale[0] = unscaled.scale[1] = unscaled.scale[2] = 1.0f;

    // From the camera, in the placed scene's own space : its box is straight there.
    float local[4];
    mat4_transform(mat4_inverse(scene_object_matrix(&unscaled, from)), 0.0f, 0.0f, 0.0f, 1.0f, local);
    float squared = 0.0f;

    for (int axis = 0; axis < 3; axis++)
    {
        float outside = SDL_max(0.0f, SDL_max(content->bounds[axis] - local[axis], local[axis] - content->bounds[axis + 3]));
        squared += outside * outside;
    }

    return SDL_sqrtf(squared);
}

static int SDLCALL compare_seen(const void* a, const void* b)
{
    const SeenPlacement* x = (const SeenPlacement*)a;
    const SeenPlacement* y = (const SeenPlacement*)b;
    return x->distance < y->distance ? -1 : x->distance > y->distance ? 1 : x->owner - y->owner;
}

// Nearest first, until the scene is full.
static void place_contents(WorldPos from)
{
    static SeenPlacement seen[SCENE_MAX_OBJECTS];
    float reach = editor_scene.partition.view_distance > 0.0f ? editor_scene.partition.view_distance : SCENE_VIEW_DISTANCE;
    int placement_count = 0;
    int slot = 0;
    placed_count = 0;
    seen_count = 0;

    for (int i = 0; i < editor_scene.count; i++)
    {
        const SceneObject* object = &editor_scene.objects[i];
        const PlacedContent* content = object->state == SCENE_OBJECT_ACTIVE && !object->hidden ? usable_content(object) : NULL;
        float distance = content && content->has_bounds ? placement_distance(object, content, from) : reach;

        if (distance < reach)
        {
            seen[placement_count].owner = i;
            seen[placement_count].content = content;
            seen[placement_count++].distance = distance;
        }
    }

    SDL_qsort(seen, (size_t)placement_count, sizeof(seen[0]), compare_seen);

    for (int p = 0; p < placement_count; p++)
    {
        const WorldBuild* build = seen[p].content->build;
        seen_count += world_build_count(build);

        for (int k = 0; k < world_build_count(build); k++)
        {
            while (slot < editor_scene.count && !world_places_only(&editor_scene.objects[slot]))
            {
                slot++;
            }

            if (slot == SCENE_MAX_OBJECTS)
            {
                break;
            }

            SceneObject* object = &shown.objects[slot];
            world_build_object(build, k, object);

            if (object->state != SCENE_OBJECT_ACTIVE)
            {
                continue; // it isn't in the game : the slot is for another
            }

            world_place_object(&editor_scene.objects[seen[p].owner], object);
            object->instance = (uint32_t)seen[p].owner + 1;
            object->hidden = object->selected = 0;
            placed_slots[placed_count] = slot++;
            placed_owners[placed_count++] = seen[p].owner;
        }
    }

    // The slots that are left, before those of the edited scene's last objects.
    for (; slot < editor_scene.count; slot++)
    {
        if (world_places_only(&editor_scene.objects[slot]))
        {
            shown.objects[slot] = editor_scene.objects[slot];
            shown.objects[slot].hidden = 1;
        }
    }
}

const Scene* editor_update_shown_scene(void)
{
    bool any = false;

    for (int i = 0; i < editor_scene.count && !any; i++)
    {
        any = editor_scene.objects[i].scene[0] != '\0';
    }

    any_placed = any && !editor_is_playing(); // it has everything then

    if (!any_placed)
    {
        placed_count = 0;
        shown_signature = 0;
        return &editor_scene;
    }

    const SceneView* view = editor_camera();
    WorldPos eye = editor_to_world(view->orthographic ? view->target : view->eye);
    bool changed = refresh_contents();
    uint64_t signature = placements_signature();

    if (changed || signature != shown_signature || world_distance(eye, shown_from) > SDL_max(4.0f, editor_scene.partition.view_distance / 32.0f))
    {
        place_contents(eye);
        shown_signature = signature;
        shown_from = eye;
    }

    for (int i = 0; i < editor_scene.count; i++)
    {
        if (!world_places_only(&editor_scene.objects[i]))
        {
            shown.objects[i] = editor_scene.objects[i];
        }
    }

    SDL_memcpy(&shown.count, &editor_scene.count, sizeof(Scene) - offsetof(Scene, count));
    shown.count = placed_count > 0 ? SDL_max(editor_scene.count, placed_slots[placed_count - 1] + 1) : editor_scene.count;
    return &shown;
}

int editor_placed_object_count(void)
{
    return placed_count;
}

const SceneObject* editor_placed_object(int index, int* out_owner)
{
    *out_owner = placed_owners[index];
    return &shown.objects[placed_slots[index]];
}

// --- Placing scenes ---------------------------------------------------------------------------

SceneObject* editor_add_placed_scene(const char* scene_path)
{
    const char* file = SDL_strrchr(scene_path, '/');
    char name[64];

    if (SDL_strcmp(scene_path, editor_scene_path) == 0)
    {
        editor_set_status("A scene can't be placed in itself.");
        return NULL;
    }

    SDL_snprintf(name, sizeof(name), "%s", file ? file + 1 : scene_path);
    char* dot = SDL_strrchr(name, '.');

    if (dot)
    {
        *dot = '\0';
    }

    SceneObject* object = editor_add_object(name);

    if (object)
    {
        SDL_snprintf(object->scene, sizeof(object->scene), "%s", scene_path);
        object->is_2d = 0;
        editor_drop_point(object->position);
        editor_set_status("Placed '%s'.", scene_path);
    }

    return object;
}

void editor_draw_place_scene_menu(void)
{
    bool any = false;

    for (int i = 0; i < asset_database_count(); i++)
    {
        const AssetEntry* entry = asset_database_get(i);

        if (entry->type == ASSET_SCENE && SDL_strcmp(entry->path, editor_scene_path) != 0)
        {
            any = true;

            if (ImGui::MenuItem(entry->path))
            {
                editor_add_placed_scene(entry->path);
                break; // the list may be another one now
            }
        }
    }

    if (!any)
    {
        ImGui::TextDisabled("The project has no other scene.");
    }
}

const char* editor_placed_scene_problem(const SceneObject* object)
{
    const PlacedContent* content = object->scene[0] ? get_content(object->scene) : NULL;
    return !content ? NULL : !content->build ? "It can't be read." : holds_edited_scene(content) ? "This scene is a part of it : it can't be placed in itself." : NULL;
}

int editor_placed_scene_size(const SceneObject* object)
{
    const PlacedContent* content = usable_content(object);
    return content ? world_build_count(content->build) : 0;
}

// --- Over the view ----------------------------------------------------------------------------

static void draw_world_box(ImDrawList* draw_list, const SceneView* view, const double bounds[6], ImU32 color)
{
    WorldPos origin = editor_view_origin();
    const float box[6] = { (float)(bounds[0] - origin.x), (float)(bounds[1] - origin.y), (float)(bounds[2] - origin.z),
        (float)(bounds[3] - origin.x), (float)(bounds[4] - origin.y), (float)(bounds[5] - origin.z) };
    editor_draw_box(draw_list, view, mat4_identity(), box, color);
}

// Played : the cells that are there, around what they hold. Edited : those of the finest level around the camera, as the
// grid cuts the world.
void editor_draw_world_overlay(ImDrawList* draw_list, const SceneView* view)
{
    const ScenePartition* settings = &editor_scene.partition;

    if (!show_cells || settings->grid == SCENE_GRID_NONE)
    {
        return;
    }

    const WorldGrid* grid = editor_is_playing() ? scene_streaming_grid() : NULL;

    for (int i = 0; grid && i < grid->cell_count; i++)
    {
        SceneCellState state = scene_streaming_cell(i);

        if (state != SCENE_CELL_OUT)
        {
            draw_world_box(draw_list, view, grid->cells[i].bounds, state == SCENE_CELL_IN ? IM_COL32(120, 230, 140, 130) : IM_COL32(255, 170, 60, 220));
        }
    }

    if (editor_is_playing())
    {
        return;
    }

    const int reach = 4; // cells, each way
    float size = world_cell_size(settings, 0);
    WorldPos eye = editor_to_world(view->target);
    WorldPos corner = world_cell_corner(settings, world_cell_at(settings, eye, 0));
    bool flat = settings->grid == SCENE_GRID_XY;

    for (int i = -reach; i <= reach + 1; i++)
    {
        double along = (double)i * size;
        double low = (double)-reach * size;
        double high = (double)(reach + 1) * size;
        const double u[6] = { corner.x + along, flat ? corner.y + low : 0.0, flat ? 0.0 : corner.z + low,
            corner.x + along, flat ? corner.y + high : 0.0, flat ? 0.0 : corner.z + high };
        const double v[6] = { corner.x + low, flat ? corner.y + along : 0.0, flat ? 0.0 : corner.z + along,
            corner.x + high, flat ? corner.y + along : 0.0, flat ? 0.0 : corner.z + along };
        draw_world_box(draw_list, view, u, IM_COL32(110, 190, 255, 150));
        draw_world_box(draw_list, view, v, IM_COL32(110, 190, 255, 150));
    }
}

// --- The panel --------------------------------------------------------------------------------

static void draw_partition(void)
{
    static const char* const names[] = { "None", "X and Z : landscapes", "X and Y : 2D", "X, Y and Z : caves, space" };
    ScenePartition* partition = &editor_scene.partition;
    bool edit_started = false;
    int grid = partition->grid;

    ImGui::BeginDisabled(editor_is_playing());

    if (ImGui::Combo("Grid", &grid, names, 4))
    {
        editor_begin_edit();
        partition->grid = grid;
    }

    ImGui::SetItemTooltip("The world is cut into cells, and only those around the players are loaded. None : all of it is always there");

    if (partition->grid != SCENE_GRID_NONE)
    {
        ImGui::DragFloat("Cell size", &partition->cell_size, 1.0f, 4.0f, 4096.0f, "%.0f m", ImGuiSliderFlags_AlwaysClamp);
        edit_started |= ImGui::IsItemActivated();
        ImGui::SetItemTooltip("Of the finest cells : what's larger goes to cells twice as large, and so on");
        ImGui::DragFloat("Load distance", &partition->load_distance, 2.0f, 8.0f, 32768.0f, "%.0f m", ImGuiSliderFlags_AlwaysClamp);
        edit_started |= ImGui::IsItemActivated();
        ImGui::SetItemTooltip("How close the finest cells are loaded : twice as far for those twice as large, and so on");
    }

    ImGui::DragFloat("View distance", &partition->view_distance, 5.0f, 10.0f, 100000.0f, "%.0f m", ImGuiSliderFlags_AlwaysClamp);
    edit_started |= ImGui::IsItemActivated();
    ImGui::SetItemTooltip("How far the camera sees, whether the scene is partitioned or not");
    ImGui::EndDisabled();

    if (edit_started)
    {
        editor_begin_edit();
    }

    if (partition->grid != SCENE_GRID_NONE)
    {
        ImGui::Checkbox("Show the cells", &show_cells);

        if (partition->load_distance < partition->cell_size * 2.0f)
        {
            ImGui::TextDisabled("Loaded from %.0f m : twice the size of a cell, at least.", world_load_distance(partition, 0));
        }
    }
}

void editor_draw_world_panel(bool* open)
{
    ImGui::SetNextWindowPos(ImVec2(340, 60), ImGuiCond_FirstUseEver);

    if (!ImGui::Begin(ICON_EARTH " World", open, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::End();
        return;
    }

    ImGui::PushItemWidth(220);
    draw_partition();
    ImGui::PopItemWidth();

    if (editor_is_playing() && scene_streaming_active())
    {
        SceneStreamingStats stats;
        scene_streaming_stats(&stats);
        ImGui::SeparatorText("Playing");
        ImGui::Text("Cells : %d of %d, %d on their way", stats.cells_in, scene_streaming_grid()->cell_count, stats.cells_loading);
        ImGui::Text("Objects : %d of %u, %d remembered", stats.objects, scene_streaming_grid()->object_count, stats.remembered);
        ImGui::Text("Streaming : %.2f ms, %.2f ms at worst", stats.update_ms, stats.worst_ms);
    }
    else if (!editor_is_playing())
    {
        int placements = 0;
        int objects = 0;

        for (int i = 0; i < editor_scene.count; i++)
        {
            const SceneObject* object = &editor_scene.objects[i];
            bool places = object->scene[0] && object->state == SCENE_OBJECT_ACTIVE;
            placements += places;
            objects += (places ? editor_placed_scene_size(object) : 0) + !world_places_only(object);
        }

        ImGui::SeparatorText("The whole world");
        ImGui::Text("%d objects, %d placed scenes", objects, placements);

        if (any_placed && seen_count > placed_count)
        {
            ImGui::TextDisabled("The nearest %d objects of the placed scenes are shown.", placed_count);
        }

        if (editor_scene.partition.grid == SCENE_GRID_NONE && objects > SCENE_MAX_OBJECTS)
        {
            ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), "More than %d : it needs a grid to be played.", SCENE_MAX_OBJECTS);
        }
    }

    ImGui::End();
}
