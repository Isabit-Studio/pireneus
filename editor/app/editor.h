#ifndef _EDITOR_H_
#define _EDITOR_H_

// What the editor's source files share. Each has one job :
//
//     main.cpp                    the program : its window, its frames, going from the hub to a project
//     hub.cpp                     the projects : create, open, recent ones, demos
//     editor.cpp                  a project being edited : the list of panels, the shortcuts, a frame from start to end
//     menu_bar.cpp                the menus and the play buttons
//     scene_edit.cpp              changing the scene : objects, selection, undo
//     scene_files.cpp             new, open and save scenes, and the project
//     viewport.cpp, picking.cpp   the view : its camera, what's drawn over it and dropped into it, what's under the mouse
//     play_mode.cpp               playing the scene, exactly as a game does
//     level_editor.cpp            meshes : Hammer-style level editing
//     tilemap_editor.cpp          tilemaps
//     terrain_editor.cpp          terrains : plains, planets, floating islands
//     impostors.cpp               what stands for objects from afar : baking them
//     lighting.cpp                baking the lighting
//     hlod.cpp                    baking what's drawn from afar ; the panel of that name
//     bake_selection.cpp          baking objects into a single model
//     world.cpp                   the scenes placed in this one, and its partition
//     build_game.cpp              making a standalone game
//     scripts.cpp                 the project's scripts : compiled, loaded ; the menu and the panel of that name
//     script_component.cpp        an object's scripts, in the inspector
//     tool_process.cpp            running pireneus-build, for both
//     hierarchy.cpp, inspector.cpp, environment_panel.cpp, tools_panel.cpp, project_settings_panel.cpp,
//     asset_browser.cpp, asset_editor.cpp, profiler.cpp, render_debug.cpp : the panels of these names
//
// What the scene looks like and how it plays isn't here : that's the engine's (src/scene/), shared with the games.
//
// To add a panel : one function, and a line in editor.cpp's table. To add a component to the inspector : a few small
// functions, and a line in inspector.cpp's.

#include <stdio.h>

#include <SDL3/SDL.h>

#include "imgui/editor_fonts.h"
#include "imgui/pireneus_imgui.h"
#include "imgui_internal.h" // DockBuilderGetCentralNode() : the dockspace's free central area
#include "ImGuizmo.h"

#include "assets/asset_database.h"
#include "bake/bake.h"
#include "math/math3d.h"
#include "meshedit/edit_mesh.h"
#include "renderer/render3d/render3d.h"
#include "project/project.h"
#include "scene/scene.h"
#include "scene/scene_animation.h"
#include "scene/scene_view.h"

#define ASSET_DRAG_TYPE "PIRENEUS_ASSET"

typedef struct
{
    const char* id;     // the model's name : SCENE_BUILTIN_PREFIX + id
    const char* label;
    const char* icon;
} PrimitiveInfo;

#define PRIMITIVE_COUNT 7
extern const PrimitiveInfo primitive_infos[PRIMITIVE_COUNT];

// By SceneProbeVolume.
extern const char* const probe_volume_names[4];
extern const char* const probe_volume_help[4];

// --- The program (main.cpp) ---
void editor_request_project(const char* path); // opens it, once the frame is over ; "" : back to the hub

// --- The hub (hub.cpp) ---
void hub_draw(void);
void hub_shutdown(void);

// --- A project being edited (editor.cpp) ---
bool editor_open(const char* project_path); // false : it can't be
void editor_update(void);  // the panels, and everything they change : before begin_frame()
void editor_render(void);  // the scene, in the window
void editor_close(void);   // the GPU must be idle

extern Project editor_project;
extern Scene editor_scene;
extern char editor_scene_path[ASSET_PATH_SIZE]; // relative to the project
extern int editor_dirty;

// A panel : a function drawing its window (its ImGui::Begin() given `open`, that its cross clears), only called
// while it's open. All of them are in editor.cpp's table, and the Window menu.
typedef void (*EditorPanelDraw)(bool* open);

typedef struct
{
    const char* name;
    EditorPanelDraw draw;
    bool open;            // here : at first
} EditorPanel;

extern EditorPanel editor_panels[];
extern const int editor_panel_count;
bool* editor_panel_open(EditorPanelDraw draw); // to open or close a panel, from its function

extern bool editor_show_grid;
extern bool editor_view_2d;
extern bool editor_snap_enabled;
extern float editor_snap_translation;
extern float editor_snap_rotation;
extern float editor_snap_scale;
extern ImGuizmo::OPERATION editor_gizmo_operation;
extern ImGuizmo::MODE editor_gizmo_mode;

void editor_set_status(const char* format, ...);
const char* editor_status(void);

// Whether the play mode is running, and paused.
extern bool editor_preview_animations; // outside play mode too : else, objects hold their animation's first pose
bool editor_is_playing(void);
bool editor_game_has_input(void);   // the mouse and the keyboard are the game's
void editor_give_input(bool to_game);
bool editor_is_paused(void);
void editor_play(void);
void editor_stop(void);
void editor_toggle_pause(void);
void editor_step_once(void);
void editor_update_play_mode(void); // every frame, before the view is computed
void editor_update_animations(void); // and after the panels
int editor_played_meshes(uint32_t* out_meshes); // those of the world being played, in the scene or not. Returns how many ; NULL : only that

// --- Editing the scene (scene_edit.cpp) ---
void editor_begin_frame(void);     // first thing in a frame : what an undo step goes back to
void editor_end_frame(void);       // last : releases the meshes nothing refers to any more
void editor_clear_history(void);
void editor_keep_scene(void);      // for the play mode : the scene as it was, given back by the next one
void editor_restart_scene(void);   // the kept one again : it stays kept
void editor_restore_scene(void);

void editor_begin_edit(void);      // records the scene as it was at the start of this frame, as one undo step (once per frame)
void editor_cancel_edit(void);     // back to the last recorded step, forgetting it (a gesture that changed nothing)
bool editor_can_undo(void);
bool editor_can_redo(void);
void editor_undo(void);
void editor_redo(void);

SceneObject* editor_add_object(const char* name);
SceneObject* editor_add_model(const char* model_path, const char* name);
SceneObject* editor_add_light(int light_type); // SceneLightType
SceneObject* editor_add_reflection_probe(void);
SceneObject* editor_add_probe_volume(int type); // SceneProbeVolume
SceneObject* editor_add_sprite(const char* sprite_path);
SceneObject* editor_add_tilemap(const char* map_path);
SceneObject* editor_add_terrain(const char* terrain_path); // a static collider
SceneObject* editor_add_mesh(EditMesh* mesh, const char* name); // takes the mesh ; a static collider, at the origin
void editor_delete_selected(void);
void editor_duplicate_selected(void);   // copies, moved aside
void editor_clone_selected(void);       // copies in place, which become the selection
void editor_focus_selected(void);

// The object's editable mesh, ready to be changed : copied first if an undo step or the play mode's
// snapshot may share it (copy on write). Call editor_begin_edit() first (this frame, or when the gesture
// making the change started). NULL if the object has none.
EditMesh* editor_writable_mesh(SceneObject* object);

// --- Selection : several objects, one of them the primary (the inspector's, Scene::selected) ---
enum { SELECT_REPLACE, SELECT_ADD, SELECT_TOGGLE };
void editor_select_object(int index, int how);   // -1 with SELECT_REPLACE : nothing
void editor_select_none(void);
int editor_selection_count(void);
void editor_fix_selection(void);                 // after objects were added or removed : the primary stays one of them

// --- Files (scene_files.cpp) ---
void editor_new_scene(void);
bool editor_save_scene(void);      // and the tilemaps and terrains changed with it ; false : it couldn't be
bool editor_load_scene(const char* relative_path);
int editor_create_scene_file(const char* relative_path); // a new scene's file, without opening it ; 0 on failure
void editor_apply_settings(void);  // after the project's settings changed (editor.cpp)
void editor_save_project(void);

// --- The view (viewport.cpp) ---
void editor_reset_view(void);
void editor_store_view(Scene* scene);          // where the camera is : a scene reopens where it was saved
void editor_apply_view(const Scene* scene);
void editor_drop_point(double out_position[3]); // what it's looking at, for new objects
void editor_update_view(void);                 // from the camera
void editor_set_view_rect(ImVec2 min, ImVec2 size);
void editor_draw_viewport(void);               // its input, and what's drawn over the scene
const SceneView* editor_camera(void);          // this frame's
void editor_view_rect(ImVec2* out_min, ImVec2* out_size); // the part of the window the 3D view shows in
void editor_focus_on(const float bounds[6]); // relative to the view's origin
void editor_draw_box(ImDrawList* draw_list, const SceneView* view, Mat4 matrix, const float box[6], ImU32 color); // its edges

// What the tools see, and draw over the view, is relative to its origin (SceneView::origin), as the view's matrices are :
// it's near the camera, wherever that is in the world, and always where the grid has a line. It's the world's for the
// scenes that stay around it.
Mat4 editor_object_matrix(const SceneObject* object);
WorldPos editor_view_origin(void);
WorldPos editor_to_world(Vec3 point);

// The ray under a point of the window (ImGui coordinates), from the near plane (t = 0) to the far one (t = 1).
void editor_mouse_ray(const SceneView* camera, ImVec2 point, Vec3* out_origin, Vec3* out_direction);

// --- What's under the mouse (picking.cpp) ---
bool editor_object_hidden(const SceneObject* object); // now : hiding is the editor's, the game shows everything

// The closest object along a ray, -1 if none : its ray parameter, and the face hit if it's an editable mesh.
enum { RAYCAST_ALL, RAYCAST_MESHES };
int editor_raycast(Vec3 origin, Vec3 direction, int filter, float* out_t, int* out_face);
bool editor_camera_dragging(void); // orbiting, panning or flying : no hover picking meanwhile
bool editor_camera_flying(void);   // the positional keys move it

// An object's local bounds (min xyz, max xyz), 0 if it has none to speak of.
int editor_object_bounds(const SceneObject* object, float out_bounds[6]);

// --- Placed scenes, and the world's partition (world.cpp) ---
const Scene* editor_update_shown_scene(void); // every frame, last : the scene to draw, what's placed near the camera included
void editor_world_clear(void);                // another project
int editor_placed_meshes(uint32_t* out_meshes); // those of the placed scenes that were read. Returns how many ; NULL : only that
int editor_placed_object_count(void);         // what's shown of them
const SceneObject* editor_placed_object(int index, int* out_owner); // `out_owner` : the scene's object that places it
int editor_placed_scene_bounds(const SceneObject* object, float out_bounds[6]); // local. 0 : it places nothing that can be seen
int editor_placed_scene_size(const SceneObject* object); // objects
const char* editor_placed_scene_problem(const SceneObject* object); // NULL : none
SceneObject* editor_add_placed_scene(const char* scene_path);
void editor_draw_place_scene_menu(void);      // one item per scene of the project
void editor_draw_world_overlay(ImDrawList* draw_list, const SceneView* view);

// --- Baked lighting (lighting.cpp) ---
void lighting_scene_loaded(void);   // after the scene changed : its baked data, if there's some
void lighting_update(void);         // a running bake : polled, its progress shown
void lighting_advance_bake(void);   // its work on the graphics card : between frames, even if nothing is drawn
void lighting_draw_menu(void);
// The world box of an adaptive probe volume of the scene or world type : what it holds. 0 : nothing yet.
int lighting_probe_volume_bounds(int type, float out_bounds[6]);
void lighting_fit_probe_volume(SceneObject* object, bool to_selection); // a local one : around the static geometry, or the other selected objects
int lighting_is_baking(void);
void lighting_shutdown(void);
const BakeResult* lighting_baked(void);    // the scene's bake, NULL if there's none in use
unsigned lighting_bake_number(void);       // changes with it
GpuBuffer* lighting_probe_points(int* out_probe_count, int* out_brick_count); // for Render3DDebug::probe_points ; NULL : no volume
int lighting_capture_render(void);         // capturing reflection probes : renders a face instead of the view ; 1 if it did

// --- HLODs (hlod.cpp) ---
void hlod_scene_loaded(void);   // after the scene changed : its proxies, if there are some
void hlod_scene_changed(void);  // what they're made of, for good : builds them again, if it's to be automatic
void hlod_update(void);         // every frame, before the scene is prepared
void hlod_release(void);        // stops building, and closes their file : another program will. Then : hlod_scene_loaded()
void hlod_shutdown(void);

// --- Baking objects into a model (bake_selection.cpp) ---

bool bake_selection_possible(void); // something that can be is selected
void bake_selection_open(void);     // its window
void bake_selection_draw(void);     // every frame
void bake_selection_shutdown(void);

// --- Level editing (level_editor.cpp), after Valve's Hammer (Source 2) ---
enum { SELECT_VERTICES, SELECT_EDGES, SELECT_FACES, SELECT_MESHES, SELECT_OBJECTS, SELECTION_MODE_COUNT };
enum { TOOL_SELECT, TOOL_BLOCK, TOOL_CLIP };
enum { CLIP_KEEP_BOTH, CLIP_KEEP_FRONT, CLIP_KEEP_BACK };

extern int editor_selection_mode;
extern int editor_tool;
extern float editor_grid_size;     // meters
extern bool editor_grid_snap;
extern char editor_active_material[ASSET_PATH_SIZE];
extern EditShapeParams editor_block_shape;
extern bool editor_block_hollow;
extern float editor_block_thickness;
extern int editor_clip_mode;

void level_editor_init(void);
void level_editor_reset(void);     // a scene was loaded : nothing in progress
void level_editor_move_origin(Vec3 shift); // the view's origin moved : what's in progress, to add to where it is
void level_editor_free_caches(void); // at shutdown : what the 2D views cached about models
const char* level_selection_mode_name(int mode);
void level_set_selection_mode(int mode);
void level_set_tool(int tool);
void level_change_grid(int direction); // -1 : finer, +1 : coarser

// In the 3D view's window, after its grid : selection, gizmos and tools. Returns whether the camera may
// take the mouse (no gesture of the level editor in progress).
bool level_viewport(const SceneView* camera, bool hovered);
void level_shortcuts(bool active); // keys of the level editor : every frame, acting only when `active`

// Mesh operations on the selection, for the panels and the shortcuts.
enum
{
    MESH_OP_EXTRUDE, MESH_OP_INSET, MESH_OP_FLIP, MESH_OP_DELETE, MESH_OP_DETACH, MESH_OP_BRIDGE,
    MESH_OP_MERGE, MESH_OP_WELD, MESH_OP_COLLAPSE, MESH_OP_SPLIT, MESH_OP_CONNECT, MESH_OP_DISSOLVE,
    MESH_OP_FILL, MESH_OP_HOLLOW, MESH_OP_SNAP, MESH_OP_MERGE_MESHES, MESH_OP_CENTER_ORIGIN,
    MESH_OP_SELECT_LOOP, MESH_OP_SELECT_RING, MESH_OP_GROW, MESH_OP_SHRINK, MESH_OP_SELECT_ALL, MESH_OP_INVERT
};
void level_mesh_operation(int operation, float amount);
void level_apply_material(const char* material); // to the selected faces, or the selected meshes' faces
void level_hide_selected(bool hide_unselected);
void level_unhide_all(void);
SceneObject* level_add_block(int shape);         // a default-sized one, on the ground where the view points

// --- Tilemaps (tilemap_editor.cpp) ---
// While one is being edited, the view is the tilemap editor's : it paints the selected object's map.
bool tilemap_editing(void);
void tilemap_set_editing(bool editing);        // the selected object's ; leaves it when nothing's selected
void tilemap_editor_update(void);              // every frame
void tilemap_draw_menu(void);                  // the items of the "Tilemap" menu
bool tilemap_viewport(const SceneView* view, bool hovered); // like level_viewport()
bool tilemap_undo(bool redo);                  // false : it isn't for the maps
bool tilemap_modified(void);                   // some aren't saved
bool tilemap_save_all(void);
void tilemap_editor_reset(void);               // another scene : forgets what wasn't saved
bool tilemap_component(SceneObject* object);   // the inspector's

// --- Terrains (terrain_editor.cpp) ---
// The same as for tilemaps : while one is being edited, the view is the terrain editor's.
bool terrain_editing(void);
void terrain_set_editing(bool editing);        // the selected object's ; leaves it when nothing's selected
void terrain_request_new(int kind);            // a TerrainKind : opens the window that makes one
void terrain_editor_update(void);              // every frame
void terrain_draw_menu(void);                  // the items of the "Terrain" menu
bool terrain_viewport(const SceneView* view, bool hovered); // like level_viewport()
bool terrain_undo(bool redo);                  // false : it isn't for the terrains
bool terrain_modified(void);                   // some aren't saved
bool terrain_save_all(void);
void terrain_editor_reset(void);               // another scene : forgets what wasn't saved
bool terrain_component(SceneObject* object);   // the inspector's
void terrain_set_plant_impostor(const char* path, int type, const char* impostor); // a type of vegetation's, once baked

// --- Impostors (impostors.cpp) : what stands for objects from afar ---
void impostors_update(void);                   // every frame : those being baked
void impostors_render(void);                   // the same, between begin_frame() and the scene's drawing
bool impostors_baking(void);
void impostors_request_plant(const char* terrain, int type); // for a type of vegetation (TerrainPlantType)
bool impostors_plant_queued(const char* terrain, int type);
void impostors_lighting_baked(void);           // those that hold some light are baked again
void impostors_draw_menu(void);                // the items of the "Impostors" menu
void impostors_reset(void);                    // another scene
void impostors_shutdown(void);
bool impostor_component(SceneObject* object);  // the inspector's
bool impostor_has_component(const SceneObject* object);
bool impostor_cannot_add(const SceneObject* object);
void impostor_add_component(SceneObject* object);
void impostor_remove_component(SceneObject* object);

// --- Building the game (build_game.cpp) ---
void build_game_update(void);
void build_game_shutdown(void);
bool build_game_running(void);
int build_game_start(const char* output, int link); // `output` : NULL for the project's ; `link` : a ScriptLink. 0 : it can't

// --- Scripts (scripts.cpp) ---
void scripts_open_project(void);
void scripts_close_project(void);
void scripts_update(void);                  // every frame : compiles them when they change
bool scripts_compiling(void);
bool scripts_ready_to_play(void);           // else it compiles them, or shows what's wrong ; and plays the scene once it can
void scripts_draw_menu(void);
bool editor_script_link_combo(void);        // how a standalone game has them ; true : changed
void scripts_open_new(void);                // asks for the name of a new one
void scripts_draw_windows(void);            // that one's window

// An object's (script_component.cpp).
bool editor_draw_script_components(SceneObject* object); // whether a drag or a text edit started
void editor_draw_add_script_items(SceneObject* object);  // of the "Add Component" menu
bool editor_script_makes_body(const SceneObject* object); // rather than a Rigid Body component
bool editor_add_script(SceneObject* object, const char* name); // false : it has too many
void editor_draw_collision(SceneObject* object);          // its layer, and in which physics it is (inspector.cpp)

// --- Running pireneus-build (tool_process.cpp) ---
typedef struct
{
    SDL_Process* process;    // NULL : it isn't running
    ImGuiTextBuffer output;
    char line[1024];         // the one being read
    int line_length;
    bool succeeded;
} ToolProcess;

void tool_project_folder(char* out, size_t size); // the project's, as an argument
bool tool_start(ToolProcess* tool, const char* const* arguments); // up to NULL
bool tool_update(ToolProcess* tool, void (*read_line)(const char* line)); // true, once : it's over
void tool_stop(ToolProcess* tool);
void editor_open_in_system(const char* path); // a folder, or a file with its own program

// --- Panels ---
bool editor_toggle_button(const char* label, bool active, const char* tooltip);
void editor_draw_main_menu(void);

void editor_draw_level_panel(bool* open);
void editor_draw_tools_panel(bool* open);
void editor_draw_hlod_panel(bool* open);
void editor_draw_environment_panel(bool* open);
void editor_draw_world_panel(bool* open);
void editor_draw_hierarchy(bool* open);
void editor_draw_inspector(bool* open);
void editor_draw_materials_panel(bool* open);
void editor_draw_asset_browser(bool* open);
void editor_draw_2d_views(bool* open);
void editor_draw_tilemap_panel(bool* open);
void editor_draw_terrain_panel(bool* open);
void editor_draw_project_settings(bool* open);
bool editor_draw_bake_effects(BakeSettings* bake); // crispness and grain, in the settings and the Lighting menu ; true : changed
void editor_draw_build_panel(bool* open);
void editor_draw_scripts_panel(bool* open);

// The names of the probes' densities, from the finest one's spacing (inspector.cpp).
void editor_name_spacings(float spacing, char out_texts[BAKE_MAX_PROBE_LEVELS][32], const char* out_names[BAKE_MAX_PROBE_LEVELS]);

// --- Profiler (profiler.cpp) ---
extern bool profiler_show_fps;      // the simple FPS counter, in a corner of the 3D view
extern bool profiler_show_details;  // the detailed statistics panel

void profiler_frame_begin(void);    // first thing in update() : closes the previous frame's numbers
void profiler_update_end(void);     // last thing in update()
void profiler_render_begin(void);   // around render()
void profiler_render_end(void);
void profiler_draw_menu(void);      // the items of the "Window > Profiler" menu
void profiler_draw(void);           // its windows, during update()

// --- Rendering debug tools (render_debug.cpp) ---
void render_debug_draw_menu(void);          // the items of the "View > Debug View" menu
void render_debug_draw_window_menu(void);   // its windows, in the "Window" menu
void render_debug_draw(void);               // those windows, during update()
void render_debug_draw_legend(ImDrawList* draw_list, ImVec2 view_min, ImVec2 view_size); // over the 3D view
void render_debug_apply(bool capture);      // before a frame of the scene is rendered ; `capture` : for a reflection probe
bool render_debug_probes_shown(void);
void render_debug_show_probes(bool shown);
void render_debug_shutdown(void);

void editor_asset_browser_init(void);
void editor_asset_browser_begin_frame(void); // before any panel : drops what editor_forget_asset() was given
void editor_asset_browser_shutdown(void);

// A drop target for assets, on the previous ImGui item : returns the dropped path if it matches `type`.
// Built-in materials count as textures.
const char* editor_accept_asset(int type);

// A slot for an asset : shows its name, accepts a drop, and can be cleared. Returns whether `path` changed.
bool editor_asset_slot(const char* label, char* path, size_t path_size, int type);

// asset_forget(), at the start of the next frame : this one's draw lists may already show its thumbnail.
void editor_forget_asset(const char* path);

// Asks for a new asset's name, then creates it in `folder` (NULL : its type's default one) : a material, a physics
// material, a scene or a folder. A material can start with an albedo texture (or NULL).
void editor_new_asset(int type, const char* folder, const char* albedo_texture);
void editor_draw_new_asset_menu(const char* folder); // the items of a "Create" menu

// --- Asset editor (asset_editor.cpp) : the window editing a material or a physics material ---
void editor_open_asset_editor(const char* path);
void editor_draw_asset_editor(void);
void editor_asset_editor_moved(const char* old_path, const char* new_path); // renamed, or trashed (NULL)
void editor_asset_editor_close(void);

#endif // _EDITOR_H_
