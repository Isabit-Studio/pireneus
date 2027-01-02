// Editing tilemaps in the scene, where they are : the "Tilemap" menu, its panel (layers, brush, tileset), and painting
// in the view. What's edited is the map of the selected object ; the scene shows it as it changes.
//
// Controls, over the view, while a tilemap is being edited :
//   Left click / drag         paint the selected tile on the current layer
//   Right click / drag        erase
//   Shift + left click        pick the tile under the mouse
//   Middle drag, mouse wheel  pan, zoom
//   Ctrl+Z / Ctrl+Y           undo / redo (one step per stroke)
//   Ctrl+S                    save the scene, and the maps with it
//   Escape                    done

#include "editor.h"

#include "platforms/platforms_input.h"
#include "renderer/renderer.h"
#include "scene/scene_render.h"
#include "scene/scene_tilemap.h"
#include "tiled/tiled_map_file.h"
#include "tiled/tiled_map_internal.h"

#define MAX_UNDO_STEPS 64
#define MAX_UNDO_TILES (32 << 20)  // 128 MB of them, all steps together
#define MAX_MODIFIED 32
#define MAX_GRID_LINES 512         // more would only be a gray veil

// One step : a whole map, from before (undo) or after (redo) a change.
typedef struct
{
    char path[ASSET_PATH_SIZE];
    TiledMap* map;
} Snapshot;

typedef struct
{
    Snapshot steps[MAX_UNDO_STEPS];
    int count;
} SnapshotStack;

typedef enum
{
    STROKE_NONE,
    STROKE_PAINT,
    STROKE_ERASE
} StrokeKind;

static bool editing;
static char edited_path[ASSET_PATH_SIZE]; // the map being edited
static SnapshotStack undo_stack;
static SnapshotStack redo_stack;
static char modified[MAX_MODIFIED][ASSET_PATH_SIZE]; // not saved yet
static int modified_count;

static int current_layer;
static uint32_t hidden_layers;            // a bit each : only while editing
static bool only_current_layer;
static bool show_grid = true;
static uint32_t selected_gid = 1;         // what the brush paints : a tile's index in the tileset + 1, 0 : none
static float palette_zoom = 2.0f;
static StrokeKind stroke;
static bool stroke_changed;
static int last_tile[2];                  // where the stroke was last frame

// The window making a new map.
static bool new_map_requested;
static char new_name[64] = "Tilemap";
static char new_tileset[ASSET_PATH_SIZE];
static int new_size[2] = { 32, 32 };
static int new_tile_size[2] = { 16, 16 };
static int new_margin;
static int new_spacing;
static int resized[2];

static SceneObject* selected_tilemap(void)
{
    SceneObject* object = editor_scene.selected >= 0 && editor_scene.selected < editor_scene.count ? &editor_scene.objects[editor_scene.selected] : NULL;
    return object && object->tilemap[0] ? object : NULL;
}

bool tilemap_editing(void)
{
    return editing;
}

// --- Undo / redo ------------------------------------------------------------------------------

static void stack_drop(SnapshotStack* stack, int index)
{
    tiled_map_destroy(stack->steps[index].map);
    stack->count--;
    SDL_memmove(&stack->steps[index], &stack->steps[index + 1], sizeof(Snapshot) * (size_t)(stack->count - index));
}

static void stack_clear(SnapshotStack* stack)
{
    while (stack->count > 0)
    {
        stack_drop(stack, stack->count - 1);
    }
}

static size_t tile_count(const TiledMap* map)
{
    return (size_t)tiled_map_width(map) * (size_t)tiled_map_height(map) * (size_t)tiled_map_layer_count(map);
}

static void stack_push(SnapshotStack* stack, const char* path, const TiledMap* map)
{
    size_t tiles = tile_count(map);

    for (int i = stack->count - 1; i >= 0; i--)
    {
        tiles += tile_count(stack->steps[i].map);

        if (tiles > MAX_UNDO_TILES || stack->count - i >= MAX_UNDO_STEPS)
        {
            while (i-- >= 0)
            {
                stack_drop(stack, 0);
            }

            break;
        }
    }

    Snapshot* step = &stack->steps[stack->count++];
    SDL_snprintf(step->path, sizeof(step->path), "%s", path);
    step->map = tiled_map_copy(map);
}

static void mark_modified(const char* path)
{
    editor_dirty = 1;

    for (int i = 0; i < modified_count; i++)
    {
        if (SDL_strcmp(modified[i], path) == 0)
        {
            return;
        }
    }

    if (modified_count < MAX_MODIFIED)
    {
        SDL_snprintf(modified[modified_count++], ASSET_PATH_SIZE, "%s", path);
    }
}

// Before changing the map being edited.
static TiledMap* begin_change(void)
{
    TiledMap* map = asset_get_tilemap(edited_path);

    if (map)
    {
        stack_push(&undo_stack, edited_path, map);
        stack_clear(&redo_stack);
        mark_modified(edited_path);
    }

    return map;
}

bool tilemap_undo(bool redo)
{
    SnapshotStack* from = redo ? &redo_stack : &undo_stack;
    SnapshotStack* to = redo ? &undo_stack : &redo_stack;

    if (!editing)
    {
        return false;
    }

    if (from->count == 0 || stroke != STROKE_NONE)
    {
        return true; // while a map is edited, the scene's own steps are out of reach
    }

    Snapshot step = from->steps[--from->count];
    const TiledMap* current = asset_get_tilemap(step.path);

    if (current)
    {
        stack_push(to, step.path, current);
    }

    asset_set_tilemap(step.path, step.map);
    mark_modified(step.path);
    return true;
}

// --- Files ------------------------------------------------------------------------------------

bool tilemap_modified(void)
{
    return modified_count > 0;
}

bool tilemap_save_all(void)
{
    while (modified_count > 0)
    {
        const char* path = modified[modified_count - 1];
        const TiledMap* map = asset_get_tilemap(path);
        char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
        asset_absolute_path(path, absolute, sizeof(absolute));

        if (map && !tiled_map_save(map, absolute))
        {
            editor_set_status("Could not save '%s'.", path);
            return false;
        }

        modified_count--;
    }

    return true;
}

void tilemap_editor_reset(void)
{
    tilemap_set_editing(false);
    stack_clear(&undo_stack);
    stack_clear(&redo_stack);

    if (modified_count > 0)
    {
        wait_renderer_idle();
    }

    while (modified_count > 0)
    {
        asset_forget(modified[--modified_count]); // read again from its file
    }
}

// An asset's path as a map names it : relative to the map's own folder.
static void relative_path(const char* map_path, const char* path, char* out, size_t out_size)
{
    size_t common = 0; // after the last '/' both have

    for (size_t i = 0; map_path[i] && map_path[i] == path[i]; i++)
    {
        if (path[i] == '/')
        {
            common = i + 1;
        }
    }

    out[0] = '\0';

    for (const char* c = map_path + common; *c; c++)
    {
        if (*c == '/')
        {
            SDL_strlcat(out, "../", out_size);
        }
    }

    SDL_strlcat(out, path + common, out_size);
}

static void create_map(void)
{
    int width = 0;
    int height = 0;
    char path[ASSET_PATH_SIZE];
    char image[ASSET_PATH_SIZE * 2];
    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];

    if (!asset_get_sprite(new_tileset, &width, &height))
    {
        editor_set_status("Could not load the tileset '%s'.", new_tileset);
        return;
    }

    if (!asset_new_path(asset_default_folder(ASSET_TILEMAP), new_name, ".json", path, sizeof(path)))
    {
        editor_set_status("Could not make a file for '%s'.", new_name);
        return;
    }

    relative_path(path, new_tileset, image, sizeof(image));
    TiledMap* map = tiled_map_create(new_size[0], new_size[1], new_tile_size[0], new_tile_size[1], image, width, height);
    tiled_map_set_tileset(map, image, width, height, new_margin, new_spacing);
    asset_absolute_path(path, absolute, sizeof(absolute));
    int saved = tiled_map_save(map, absolute);
    tiled_map_destroy(map);

    if (!saved)
    {
        editor_set_status("Could not save '%s'.", path);
        return;
    }

    asset_database_refresh();

    if (editor_add_tilemap(path))
    {
        tilemap_set_editing(true);
        editor_set_status("Created '%s'.", path);
    }
}

static void draw_new_map(void)
{
    if (new_map_requested)
    {
        ImGui::OpenPopup("New Tilemap");
        new_map_requested = false;
    }

    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

    if (!ImGui::BeginPopupModal("New Tilemap", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings))
    {
        return;
    }

    ImGui::PushItemWidth(220);
    ImGui::InputText("Name", new_name, sizeof(new_name));

    // The tileset : any image of the project, sprites first.
    const char* name = SDL_strrchr(new_tileset, '/');

    if (ImGui::BeginCombo("Tileset", new_tileset[0] ? name + 1 : "Choose an image..."))
    {
        static const AssetType types[2] = { ASSET_SPRITE, ASSET_TEXTURE };

        for (int t = 0; t < 2; t++)
        {
            for (int i = 0; i < asset_database_count(); i++)
            {
                const AssetEntry* entry = asset_database_get(i);

                if (entry->type == types[t] && ImGui::Selectable(entry->path, SDL_strcmp(entry->path, new_tileset) == 0))
                {
                    SDL_snprintf(new_tileset, sizeof(new_tileset), "%s", entry->path);
                }
            }
        }

        ImGui::EndCombo();
    }

    ImGui::SetItemTooltip("An image of the project, of tiles all of the same size : import it in the Assets panel first");
    ImGui::InputInt2("Tile size (pixels)", new_tile_size);
    ImGui::InputInt("Margin (pixels)", &new_margin);
    ImGui::SetItemTooltip("Around the tileset");
    ImGui::InputInt("Spacing (pixels)", &new_spacing);
    ImGui::SetItemTooltip("Between its tiles");
    ImGui::InputInt2("Map size (tiles)", new_size);
    ImGui::PopItemWidth();

    for (int axis = 0; axis < 2; axis++)
    {
        new_size[axis] = SDL_clamp(new_size[axis], 1, TILED_MAX_SIZE);
        new_tile_size[axis] = SDL_clamp(new_tile_size[axis], 1, 1024);
    }

    new_margin = SDL_clamp(new_margin, 0, 1024);
    new_spacing = SDL_clamp(new_spacing, 0, 1024);

    ImGui::Separator();
    ImGui::BeginDisabled(!new_tileset[0] || !new_name[0]);

    if (ImGui::Button("Create", ImVec2(120.0f, 0.0f)))
    {
        create_map();
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndDisabled();
    ImGui::SameLine();

    if (ImGui::Button("Cancel", ImVec2(120.0f, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    {
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndPopup();
}

// --- What's being edited ----------------------------------------------------------------------

void tilemap_set_editing(bool wanted)
{
    const SceneObject* object = selected_tilemap();
    const TiledMap* map = wanted && object ? asset_get_tilemap(object->tilemap) : NULL;
    editing = map != NULL;
    stroke = STROKE_NONE;

    if (!editing)
    {
        scene_render_hide_layers(-1, 0);
        return;
    }

    if (SDL_strcmp(edited_path, object->tilemap) != 0)
    {
        SDL_snprintf(edited_path, sizeof(edited_path), "%s", object->tilemap);
        hidden_layers = 0;
        current_layer = 0;
    }

    resized[0] = tiled_map_width(map);
    resized[1] = tiled_map_height(map);
    *editor_panel_open(editor_draw_tilemap_panel) = true;
}

void tilemap_editor_update(void)
{
    draw_new_map();

    if (!editing)
    {
        return;
    }

    // It follows the selection.
    const SceneObject* object = selected_tilemap();

    if (!object || editor_is_playing() || !asset_get_tilemap(object->tilemap))
    {
        tilemap_set_editing(false);
        return;
    }

    if (SDL_strcmp(edited_path, object->tilemap) != 0)
    {
        tilemap_set_editing(true);
    }

    int layers = tiled_map_layer_count(asset_get_tilemap(edited_path));
    current_layer = SDL_clamp(current_layer, 0, SDL_max(0, layers - 1));
    scene_render_hide_layers(editor_scene.selected, only_current_layer ? ~(1u << current_layer) : hidden_layers);
}

void tilemap_draw_menu(void)
{
    if (ImGui::MenuItem(ICON_PLUS "  New Tilemap..."))
    {
        new_map_requested = true;
    }

    if (ImGui::MenuItem(ICON_LAYERS "  Edit Tilemap", NULL, editing, selected_tilemap() != NULL))
    {
        tilemap_set_editing(!editing);
    }

    ImGui::SetItemTooltip("Paints the selected object's map, in the view");

    // The project's maps, to put in the scene.
    if (ImGui::BeginMenu("Add to the Scene"))
    {
        int found = 0;

        for (int i = 0; i < asset_database_count(); i++)
        {
            const AssetEntry* entry = asset_database_get(i);

            if (entry->type == ASSET_TILEMAP)
            {
                found++;

                if (ImGui::MenuItem(entry->path))
                {
                    editor_add_tilemap(entry->path);
                    break; // it may have changed the list
                }
            }
        }

        if (!found)
        {
            ImGui::TextDisabled("No tilemap in Assets : import one (Tiled's JSON), or make a new one.");
        }

        ImGui::EndMenu();
    }

    ImGui::Separator();
    ImGui::MenuItem("Tile Grid", NULL, &show_grid);
    ImGui::MenuItem("Only the Current Layer", NULL, &only_current_layer);
    ImGui::Separator();

    if (ImGui::MenuItem("Undo", "Ctrl+Z", false, editing && undo_stack.count > 0))
    {
        tilemap_undo(false);
    }

    if (ImGui::MenuItem("Redo", "Ctrl+Y", false, editing && redo_stack.count > 0))
    {
        tilemap_undo(true);
    }
}

bool tilemap_component(SceneObject* object)
{
    bool edit_started = false;

    if (editor_asset_slot("Map", object->tilemap, sizeof(object->tilemap), ASSET_TILEMAP))
    {
        editor_begin_edit();
    }

    const TiledMap* map = object->tilemap[0] ? asset_get_tilemap(object->tilemap) : NULL;

    if (!map)
    {
        ImGui::TextDisabled("This map can't be read.");
        return false;
    }

    ImGui::DragFloat("Tile size", &object->tile_size, 0.01f, 0.01f, 100.0f, "%.2f m");
    edit_started |= ImGui::IsItemActivated();
    ImGui::DragFloat("Layer depth", &object->tilemap_depth, 0.01f, 0.0f, 100.0f, "%.2f m");
    edit_started |= ImGui::IsItemActivated();
    ImGui::SetItemTooltip("Between its layers, toward the camera : what's in between shows over some, and behind the others");
    ImGui::TextDisabled("%d x %d tiles, %d layer%s", tiled_map_width(map), tiled_map_height(map), tiled_map_layer_count(map),
        tiled_map_layer_count(map) == 1 ? "" : "s");

    ImGui::BeginDisabled(editor_is_playing());

    if (ImGui::Button(editing ? "Done" : "Edit"))
    {
        tilemap_set_editing(!editing);
    }

    ImGui::EndDisabled();

    return edit_started;
}

// --- Painting ---------------------------------------------------------------------------------

static uint32_t tile_at(const TiledMap* map, int layer, int x, int y)
{
    return tiled_map_layer_tiles(map, layer)[y * tiled_map_width(map) + x];
}

static bool layer_shown(int layer)
{
    return only_current_layer ? layer == current_layer : !(hidden_layers & (1u << layer));
}

// The current layer's tile if it has one there, else the topmost one that's shown.
static void pick_tile(const TiledMap* map, int x, int y)
{
    uint32_t gid = tile_at(map, current_layer, x, y);

    for (int layer = tiled_map_layer_count(map) - 1; gid == 0 && layer >= 0; layer--)
    {
        gid = layer_shown(layer) ? tile_at(map, layer, x, y) : 0;
    }

    selected_gid = gid ? gid : selected_gid;
}

// From the last tile of the stroke to this one : a fast mouse leaves no holes.
static void paint_line(int x, int y, uint32_t gid)
{
    TiledMap* map = asset_get_tilemap(edited_path);
    int steps = SDL_max(SDL_abs(x - last_tile[0]), SDL_abs(y - last_tile[1]));

    for (int i = 0; i <= steps; i++)
    {
        float t = steps > 0 ? (float)i / (float)steps : 1.0f;
        int tx = (int)SDL_lroundf((float)last_tile[0] + (float)(x - last_tile[0]) * t);
        int ty = (int)SDL_lroundf((float)last_tile[1] + (float)(y - last_tile[1]) * t);

        if (tx < 0 || ty < 0 || tx >= tiled_map_width(map) || ty >= tiled_map_height(map) || tile_at(map, current_layer, tx, ty) == gid)
        {
            continue;
        }

        if (!stroke_changed)
        {
            stroke_changed = true;
            map = begin_change(); // a click that changes nothing leaves no step
        }

        tiled_map_set_tile(map, current_layer, tx, ty, gid);
    }

    last_tile[0] = x;
    last_tile[1] = y;
}

typedef struct
{
    const SceneView* view;
    Mat4 to_clip;
    float tile[2];  // a tile's size, in the object's space
    float left;     // the map's corner
    float top;
    ImVec2 window;
} MapSpace;

static bool map_point(const MapSpace* space, float x, float y, ImVec2* out)
{
    float clip[4];
    mat4_transform(space->to_clip, space->left + x * space->tile[0], space->top - y * space->tile[1], 0.0f, 1.0f, clip);

    if (clip[3] <= 1e-4f)
    {
        return false;
    }

    *out = ImVec2((clip[0] / clip[3] * 0.5f + 0.5f) * space->window.x, (0.5f - clip[1] / clip[3] * 0.5f) * space->window.y);
    return true;
}

static void map_line(ImDrawList* draw_list, const MapSpace* space, float x0, float y0, float x1, float y1, ImU32 color, float thickness)
{
    ImVec2 a, b;

    if (map_point(space, x0, y0, &a) && map_point(space, x1, y1, &b))
    {
        draw_list->AddLine(a, b, color, thickness);
    }
}

static void map_rectangle(ImDrawList* draw_list, const MapSpace* space, float x0, float y0, float x1, float y1, ImU32 color, float thickness)
{
    map_line(draw_list, space, x0, y0, x1, y0, color, thickness);
    map_line(draw_list, space, x1, y0, x1, y1, color, thickness);
    map_line(draw_list, space, x1, y1, x0, y1, color, thickness);
    map_line(draw_list, space, x0, y1, x0, y0, color, thickness);
}

bool tilemap_viewport(const SceneView* view, bool hovered)
{
    const SceneObject* object = selected_tilemap();
    const TiledMap* map = object ? asset_get_tilemap(object->tilemap) : NULL;
    ImGuiIO& io = ImGui::GetIO();

    if (!map)
    {
        return true;
    }

    int width = tiled_map_width(map);
    int height = tiled_map_height(map);
    float size[2];
    scene_tilemap_size(object, map, size);

    MapSpace space;
    space.view = view;
    space.to_clip = mat4_multiply(view->view_projection, scene_object_matrix(object, view->origin));
    space.tile[0] = size[0] / (float)width;
    space.tile[1] = size[1] / (float)height;
    space.left = size[0] * -0.5f;
    space.top = size[1] * 0.5f;
    space.window = io.DisplaySize;

    // The tile under the mouse.
    Vec3 origin, direction;
    float tile[2] = { -1.0f, -1.0f };
    editor_mouse_ray(view, io.MousePos, &origin, &direction);
    bool on_plane = scene_tilemap_raycast(object, map, world_add(view->origin, origin), direction, tile) != 0;
    int x = (int)SDL_floorf(SDL_clamp(tile[0], -1e6f, 1e6f));
    int y = (int)SDL_floorf(SDL_clamp(tile[1], -1e6f, 1e6f));
    bool on_map = on_plane && x >= 0 && y >= 0 && x < width && y < height;

    if (stroke == STROKE_NONE && hovered && !editor_camera_dragging() && on_map)
    {
        bool left = ImGui::IsMouseClicked(ImGuiMouseButton_Left);

        if (left && io.KeyShift)
        {
            pick_tile(map, x, y);
        }
        else if (left || ImGui::IsMouseClicked(ImGuiMouseButton_Right))
        {
            stroke = left ? STROKE_PAINT : STROKE_ERASE;
            stroke_changed = false;
            last_tile[0] = x;
            last_tile[1] = y;
        }
    }

    // A stroke goes on until its button is released, even out of the map or over a panel.
    if (stroke != STROKE_NONE)
    {
        if (on_plane)
        {
            paint_line(x, y, stroke == STROKE_PAINT ? selected_gid : 0);
        }

        if (!ImGui::IsMouseDown(stroke == STROKE_PAINT ? ImGuiMouseButton_Left : ImGuiMouseButton_Right))
        {
            stroke = STROKE_NONE;
        }
    }

    // Over the map.
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    ImVec2 view_min, view_size;
    editor_view_rect(&view_min, &view_size);
    draw_list->PushClipRect(view_min, ImVec2(view_min.x + view_size.x, view_min.y + view_size.y), true);

    if (show_grid && width + height <= MAX_GRID_LINES)
    {
        for (int column = 1; column < width; column++)
        {
            map_line(draw_list, &space, (float)column, 0.0f, (float)column, (float)height, IM_COL32(255, 255, 255, 28), 1.0f);
        }

        for (int row = 1; row < height; row++)
        {
            map_line(draw_list, &space, 0.0f, (float)row, (float)width, (float)row, IM_COL32(255, 255, 255, 28), 1.0f);
        }
    }

    map_rectangle(draw_list, &space, 0.0f, 0.0f, (float)width, (float)height, IM_COL32(255, 170, 40, 200), 1.5f);

    if (on_map && (hovered || stroke != STROKE_NONE))
    {
        map_rectangle(draw_list, &space, (float)x, (float)y, (float)x + 1.0f, (float)y + 1.0f, IM_COL32(255, 220, 64, 255), 2.0f);
    }

    draw_list->PopClipRect();

    // Right drags erase over the map ; elsewhere, and with the other buttons, they move the camera.
    return stroke == STROKE_NONE && !(on_map && ImGui::IsMouseClicked(ImGuiMouseButton_Right));
}

// --- The panel --------------------------------------------------------------------------------

static void tile_region(const TiledMap* map, uint32_t gid, float out_min[2], float out_max[2])
{
    int spacing = tiled_map_tileset_spacing(map);
    int margin = tiled_map_tileset_margin(map);
    int columns = SDL_max(1, tiled_map_tileset_columns(map));
    int index = (int)gid - 1;
    out_min[0] = (float)(margin + (index % columns) * (tiled_map_tile_width(map) + spacing));
    out_min[1] = (float)(margin + (index / columns) * (tiled_map_tile_height(map) + spacing));
    out_max[0] = out_min[0] + (float)tiled_map_tile_width(map);
    out_max[1] = out_min[1] + (float)tiled_map_tile_height(map);
}

static void draw_layers(const TiledMap* map)
{
    int count = tiled_map_layer_count(map);
    ImGui::SeparatorText("Layers");

    for (int layer = count - 1; layer >= 0; layer--) // the closest first, like Tiled
    {
        ImGui::PushID(layer);

        if (ImGui::SmallButton(hidden_layers & (1u << layer) ? ICON_EYE_OFF : ICON_EYE))
        {
            hidden_layers ^= 1u << layer;
        }

        ImGui::SetItemTooltip("In the view only, while editing : the game shows every layer");
        ImGui::SameLine();
        char label[96];
        SDL_snprintf(label, sizeof(label), "%s##layer", tiled_map_layer_name(map, layer));

        if (ImGui::Selectable(label, layer == current_layer))
        {
            current_layer = layer;
        }

        ImGui::PopID();
    }

    if (ImGui::SmallButton(ICON_PLUS))
    {
        char name[32];
        SDL_snprintf(name, sizeof(name), "Layer %d", count + 1);
        current_layer = count < TILED_MAX_LAYERS ? tiled_map_add_layer(begin_change(), name) : current_layer;
    }

    ImGui::SetItemTooltip("A new layer, in front of the others");
    ImGui::SameLine();
    ImGui::BeginDisabled(count < 2);

    if (ImGui::SmallButton(ICON_TRASH))
    {
        tiled_map_remove_layer(begin_change(), current_layer);
        hidden_layers = 0;
        current_layer = SDL_max(0, current_layer - 1);
    }

    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(current_layer >= count - 1);

    if (ImGui::SmallButton("Forward"))
    {
        current_layer = tiled_map_move_layer(begin_change(), current_layer, 1);
        hidden_layers = 0;
    }

    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(current_layer <= 0);

    if (ImGui::SmallButton("Backward"))
    {
        current_layer = tiled_map_move_layer(begin_change(), current_layer, -1);
        hidden_layers = 0;
    }

    ImGui::EndDisabled();

    static char name[64];
    static bool renaming;

    if (!renaming)
    {
        SDL_snprintf(name, sizeof(name), "%s", tiled_map_layer_name(asset_get_tilemap(edited_path), current_layer));
    }

    ImGui::SetNextItemWidth(160);
    ImGui::InputText("Name", name, sizeof(name));
    renaming = ImGui::IsItemActive();

    if (ImGui::IsItemDeactivatedAfterEdit())
    {
        tiled_map_rename_layer(begin_change(), current_layer, name);
    }

    ImGui::Checkbox("Only this layer", &only_current_layer);
}

static void draw_palette(const TiledMap* map)
{
    char path[SCENE_PATH_SIZE * 2];
    int width = 0;
    int height = 0;
    scene_tilemap_tileset_path(edited_path, map, path, sizeof(path));
    Texture* tileset = asset_get_sprite(path, &width, &height);

    if (!tileset)
    {
        ImGui::TextWrapped("The tileset '%s' can't be read.", path);
        return;
    }

    float low[2], high[2];

    if (selected_gid > 0)
    {
        tile_region(map, selected_gid, low, high);
        ImGui::Image(pireneus_imgui_texture(tileset), ImVec2(32.0f, 32.0f), ImVec2(low[0] / (float)width, low[1] / (float)height),
            ImVec2(high[0] / (float)width, high[1] / (float)height));
        ImGui::SameLine();
        ImGui::Text("Tile %u", selected_gid - 1);
        ImGui::SameLine();
    }

    ImGui::SetNextItemWidth(120);
    ImGui::SliderFloat("##zoom", &palette_zoom, 1.0f, 4.0f, "x%.0f");
    ImGui::BeginChild("palette", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);

    ImVec2 origin = ImGui::GetCursorScreenPos();
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    ImGui::Image(pireneus_imgui_texture(tileset), ImVec2((float)width * palette_zoom, (float)height * palette_zoom));

    if (ImGui::IsItemHovered())
    {
        ImVec2 mouse = ImGui::GetIO().MousePos;
        float margin = (float)tiled_map_tileset_margin(map);
        int spacing = tiled_map_tileset_spacing(map);
        int column = (int)SDL_floorf(((mouse.x - origin.x) / palette_zoom - margin) / (float)(tiled_map_tile_width(map) + spacing));
        int row = (int)SDL_floorf(((mouse.y - origin.y) / palette_zoom - margin) / (float)(tiled_map_tile_height(map) + spacing));
        int index = row * tiled_map_tileset_columns(map) + column;

        if (column >= 0 && row >= 0 && column < tiled_map_tileset_columns(map) && index < tiled_map_tileset_tile_count(map))
        {
            tile_region(map, (uint32_t)index + 1, low, high);
            draw_list->AddRect(ImVec2(origin.x + low[0] * palette_zoom, origin.y + low[1] * palette_zoom),
                ImVec2(origin.x + high[0] * palette_zoom, origin.y + high[1] * palette_zoom), IM_COL32(255, 255, 255, 160));
            ImGui::SetTooltip("Tile %d", index);

            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
            {
                selected_gid = (uint32_t)index + 1;
            }
        }
    }

    if (selected_gid > 0)
    {
        tile_region(map, selected_gid, low, high);
        draw_list->AddRect(ImVec2(origin.x + low[0] * palette_zoom, origin.y + low[1] * palette_zoom),
            ImVec2(origin.x + high[0] * palette_zoom, origin.y + high[1] * palette_zoom), IM_COL32(255, 220, 64, 255), 0.0f, 2.0f);
    }

    ImGui::EndChild();
}

void editor_draw_tilemap_panel(bool* open)
{
    ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x - 312 - 372, 40), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(360, 620), ImGuiCond_FirstUseEver);

    if (!ImGui::Begin(ICON_LAYERS " Tilemap", open))
    {
        ImGui::End();
        return;
    }

    if (!editing)
    {
        const SceneObject* object = selected_tilemap();
        ImGui::BeginDisabled(!object || editor_is_playing());

        if (ImGui::Button("Edit the selected tilemap", ImVec2(-1.0f, 0.0f)))
        {
            tilemap_set_editing(true);
        }

        ImGui::EndDisabled();
        ImGui::BeginDisabled(editor_is_playing());

        if (ImGui::Button("New tilemap...", ImVec2(-1.0f, 0.0f)))
        {
            new_map_requested = true;
        }

        ImGui::EndDisabled();
        ImGui::End();
        return;
    }

    const TiledMap* map = asset_get_tilemap(edited_path);

    if (ImGui::Button("Done"))
    {
        tilemap_set_editing(false);
        ImGui::End();
        return;
    }

    ImGui::SameLine();
    ImGui::TextUnformatted(edited_path);
    ImGui::TextDisabled("Left : paint, right : erase, Shift + left : pick");

    if (ImGui::CollapsingHeader("Map size"))
    {
        ImGui::SetNextItemWidth(160);
        ImGui::InputInt2("Tiles", resized);
        resized[0] = SDL_clamp(resized[0], 1, TILED_MAX_SIZE);
        resized[1] = SDL_clamp(resized[1], 1, TILED_MAX_SIZE);
        ImGui::SameLine();
        ImGui::BeginDisabled(resized[0] == tiled_map_width(map) && resized[1] == tiled_map_height(map));

        if (ImGui::Button("Resize"))
        {
            tiled_map_resize(begin_change(), resized[0], resized[1]);
        }

        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Keeps the tiles that still fit, from the top left corner");
    }

    draw_layers(map);
    ImGui::SeparatorText("Tileset");
    draw_palette(asset_get_tilemap(edited_path));
    ImGui::End();
}
