// A project being edited : its panels, its shortcuts, and what happens in a frame.

#include "editor.h"

#include "audio/audio.h"
#include "meshedit/edit_mesh_gpu.h"
#include "platforms/platforms_window.h"
#include "render/render3d_debug.h"
#include "renderer/render2d/render2d.h"
#include "renderer/renderer.h"
#include "scene/scene_file.h"
#include "scene/scene_render.h"

// Every panel, in the Window menu's order : a name, the function that draws it, whether it's open at first.
EditorPanel editor_panels[] = {
    { "Level", editor_draw_level_panel, true },
    { "Tools", editor_draw_tools_panel, true },
    { "Sky & Sun", editor_draw_environment_panel, true },
    { "World", editor_draw_world_panel, false },
    { "Hierarchy", editor_draw_hierarchy, true },
    { "Inspector", editor_draw_inspector, true },
    { "Materials", editor_draw_materials_panel, true },
    { "Assets", editor_draw_asset_browser, true },
    { "Tilemap", editor_draw_tilemap_panel, false },
    { "Terrain", editor_draw_terrain_panel, false },
    { "HLOD", editor_draw_hlod_panel, false },
    { "2D Views", editor_draw_2d_views, false },
    { "Project Settings", editor_draw_project_settings, false },
#ifndef PIRENEUS_UWP
    { "Build Game", editor_draw_build_panel, false },
#endif
    { "Scripts", editor_draw_scripts_panel, false },
};

const int editor_panel_count = (int)(sizeof(editor_panels) / sizeof(editor_panels[0]));

Project editor_project;

bool editor_snap_enabled;
float editor_snap_translation = 0.5f;
float editor_snap_rotation = 15.0f;
float editor_snap_scale = 0.25f;
ImGuizmo::OPERATION editor_gizmo_operation = ImGuizmo::TRANSLATE;
ImGuizmo::MODE editor_gizmo_mode = ImGuizmo::LOCAL;

static char status_message[256];
static bool render3d_ready;

void editor_set_status(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    SDL_vsnprintf(status_message, sizeof(status_message), format, args);
    va_end(args);
}

const char* editor_status(void)
{
    return status_message;
}

bool* editor_panel_open(EditorPanelDraw draw)
{
    for (int i = 0; i < editor_panel_count; i++)
    {
        if (editor_panels[i].draw == draw)
        {
            return &editor_panels[i].open;
        }
    }

    static bool none;
    return &none;
}

void editor_apply_settings(void)
{
    const ProjectSettings* settings = &editor_project.settings;

    if (render3d_ready)
    {
        render3d_set_settings(&settings->quality, &settings->look);
        render3d_set_pipeline(settings->render_path == RENDER_PATH_FORWARD_PLUS ? RENDER3D_FORWARD_PLUS : RENDER3D_DEFERRED_PLUS);
    }

    audio_set_volumes(settings->master_volume, settings->music_volume, settings->sound_volume);
}

static void handle_shortcuts(void)
{
    // The level editor's keys are sampled every frame (positional ones track their previous state),
    // and act only when no text is typed, nothing's flying, and the game isn't playing.
    bool typing = ImGui::GetIO().WantTextInput;
    level_shortcuts(!typing && !editor_camera_flying() && !editor_is_playing() && !tilemap_editing() && !terrain_editing());

    if (typing)
    {
        return;
    }

    if (tilemap_editing() && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    {
        tilemap_set_editing(false);
    }

    if (terrain_editing() && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    {
        terrain_set_editing(false);
    }

    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_P))
    {
        if (editor_is_playing())
        {
            editor_stop();
        }
        else
        {
            editor_play();
        }
    }

    // While flying, the positional keys move the camera ; in play mode they're the game's.
    if (editor_camera_flying() || editor_is_playing())
    {
        return;
    }

    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Z))
    {
        if (!tilemap_undo(false) && !terrain_undo(false))
        {
            editor_undo();
        }
    }

    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Y) || ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_Z))
    {
        if (!tilemap_undo(true) && !terrain_undo(true))
        {
            editor_redo();
        }
    }

    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_S))
    {
        editor_save_scene();
    }

    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_D))
    {
        editor_duplicate_selected();
    }
}

void editor_update(void)
{
    profiler_frame_begin();
    edit_mesh_gpu_end_frame();
    editor_asset_browser_begin_frame();
    ImGuizmo::BeginFrame();
    editor_begin_frame();

    editor_draw_main_menu();

    // The dockspace FIRST, then the viewport window : both are NoBringToFrontOnFocus windows, which
    // ImGui inserts at the very BACK of the window stack when they're created. Created second, the
    // viewport ends up behind the dockspace's host, as it must : the host's passthru central node is
    // a hit-test hole letting the mouse through to the viewport, except while a panel is being dragged,
    // when the host itself must be hovered to offer its docking targets (window edges included).
    ImGuiID dockspace_id = ImGui::DockSpaceOverViewport(0, NULL, ImGuiDockNodeFlags_PassthruCentralNode);
    ImGuiDockNode* central_node = ImGui::DockBuilderGetCentralNode(dockspace_id);

    if (central_node)
    {
        editor_set_view_rect(central_node->Pos, central_node->Size);
    }

    scripts_update();
    editor_update_play_mode();
    editor_update_view();
    tilemap_editor_update();
    terrain_editor_update();
    editor_draw_viewport();

    for (int i = 0; i < editor_panel_count; i++)
    {
        if (editor_panels[i].open)
        {
            editor_panels[i].draw(&editor_panels[i].open);
        }
    }

    editor_draw_asset_editor();
    scripts_draw_windows();
    build_game_update();
    profiler_draw();
    lighting_update();
    bake_selection_draw();
    hlod_update();
    impostors_update();
    render_debug_draw();
    handle_shortcuts();

    editor_update_view();       // again : the camera may have moved while handling this frame's input
    editor_update_animations(); // after the panels : they may have changed the scene
    scene_render_prepare(editor_update_shown_scene(), &editor_project.settings, editor_camera(), SCENE_RENDER_LIVE | (editor_is_playing() ? 0 : SCENE_RENDER_EDITING));
    editor_end_frame();
    profiler_update_end();
}

void editor_render(void)
{
    profiler_render_begin();

    int width = 0;
    int height = 0;
    get_window_size(&width, &height);

    impostors_render();

    // While reflection probes are captured, the frame is theirs.
    if (!lighting_capture_render())
    {
        render_debug_apply(false);
        scene_render_draw(width, height);
    }

    profiler_render_end();
}

bool editor_open(const char* project_path)
{
    if (!project_open(project_path, &editor_project))
    {
        return false;
    }

    project_recent_add(editor_project.root);
    asset_database_open(&editor_project);
    audio_init();

    render3d_debug_enable();
    render3d_ready = render3d_create() != 0;

    editor_view_2d = editor_project.template_kind == PROJECT_TEMPLATE_2D;
    editor_reset_view();
    editor_apply_settings();
    scripts_open_project();
    editor_asset_browser_init();
    level_editor_init();

    // The project's startup scene if there's one, a new one otherwise.
    char path[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    asset_absolute_path(editor_project.settings.startup_scene, path, sizeof(path));

    if (!SDL_GetPathInfo(path, NULL) || !editor_load_scene(editor_project.settings.startup_scene))
    {
        editor_new_scene();
        SDL_snprintf(editor_scene_path, sizeof(editor_scene_path), "%s", editor_project.settings.startup_scene);

        if (!SDL_GetPathInfo(path, NULL)) // one that can't be read isn't overwritten
        {
            editor_save_scene();
        }
    }

    char title[128];
    SDL_snprintf(title, sizeof(title), "Pireneus Editor - %s", editor_project.name);
    set_window_title(title);

    return true;
}

void editor_close(void)
{
    editor_stop();
    build_game_shutdown();
    scripts_close_project();
    wait_renderer_idle();
    scene_animation_clear();
    editor_clear_history();
    tilemap_editor_reset();
    terrain_editor_reset();

    editor_scene.count = 0;
    editor_world_clear();
    edit_mesh_gpu_clear();
    edit_mesh_store_clear();

    editor_asset_browser_shutdown();
    scene_render_shutdown();
    render_debug_shutdown();
    bake_selection_shutdown();
    hlod_shutdown();
    lighting_shutdown();
    impostors_shutdown();
    render3d_destroy();
    render3d_ready = false;
    render2d_shutdown();

    audio_shutdown();
    level_editor_free_caches();
    asset_database_close();
}
