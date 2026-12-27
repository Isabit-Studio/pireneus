// Playing the scene in the editor : with the engine's own runtime (scene/scene_runtime.h), as a standalone game does.

#include "editor.h"

#include "platforms/platforms_input.h"
#include "scene/scene_file.h"
#include "scene/scene_render.h"
#include "scene/scene_runtime.h"

bool editor_preview_animations;

static bool playing;
static bool paused;
static bool step_once;
static bool stepping;       // this frame is a single step
static bool game_has_input;
static bool mouse_captured;
static char edited_path[ASSET_PATH_SIZE]; // the scene that's being edited : scripts may load others

bool editor_is_playing(void) { return playing; }
bool editor_is_paused(void) { return paused; }
bool editor_game_has_input(void) { return game_has_input; }

void editor_give_input(bool to_game)
{
    game_has_input = to_game;
}

// Hidden, and kept in the window : when the game has the input, and its scripts want so.
static void capture_mouse(void)
{
    bool wanted = playing && game_has_input && scene_runtime_wants_mouse();

    if (mouse_captured != wanted)
    {
        mouse_captured = wanted;
        input_set_mouse_captured(wanted);
    }
}

void editor_play(void)
{
    if (playing || !scripts_ready_to_play())
    {
        return; // once they're compiled, then
    }

    editor_keep_scene();
    SDL_snprintf(edited_path, sizeof(edited_path), "%s", editor_scene_path);
    level_editor_reset();
    tilemap_set_editing(false);

    if (!scene_runtime_start(&editor_scene, editor_scene_path, &editor_project.settings))
    {
        editor_restore_scene();
        editor_set_status("Could not start the simulation.");
        return;
    }

    scene_animation_clear(); // from their beginning
    playing = true;
    paused = false;
    game_has_input = false;
    editor_set_status("Playing.");
}

// Another one is in editor_scene now.
static void show_scene(const char* path)
{
    if (SDL_strcmp(editor_scene_path, path) != 0)
    {
        SDL_snprintf(editor_scene_path, sizeof(editor_scene_path), "%s", path);
        lighting_scene_loaded();
    }

    scene_render_clear();
}

void editor_stop(void)
{
    if (!playing)
    {
        return;
    }

    scene_runtime_stop();
    scene_animation_clear();
    editor_give_input(false);
    capture_mouse();
    playing = false;
    paused = false;
    editor_restore_scene();
    show_scene(edited_path);
    editor_set_status("Stopped.");
}

// Scripts asked for another scene, or for the same one again.
static void play_scene(const char* wanted)
{
    char path[ASSET_PATH_SIZE];
    char absolute[PROJECT_PATH_SIZE + ASSET_PATH_SIZE];
    SDL_snprintf(path, sizeof(path), "%s", wanted);
    asset_absolute_path(path, absolute, sizeof(absolute));

    scene_runtime_stop();
    scene_animation_clear();

    // The one that's being edited : as it is now, whether it's saved or not.
    bool loaded = true;

    if (SDL_strcmp(path, edited_path) == 0)
    {
        editor_restart_scene();
    }
    else
    {
        loaded = scene_load(&editor_scene, absolute) != 0;
    }

    if (loaded)
    {
        show_scene(path);
        loaded = scene_runtime_start(&editor_scene, path, &editor_project.settings) != 0;
    }

    if (!loaded)
    {
        editor_stop();
        editor_set_status("A script asked for a scene that can't be read : '%s'.", path);
    }
}

void editor_toggle_pause(void)
{
    paused = !paused;
}

void editor_step_once(void)
{
    step_once = true;
}

void editor_update_play_mode(void)
{
    stepping = playing && paused && step_once;
    step_once = false;

    if (!playing || (paused && !stepping))
    {
        return;
    }

    RuntimeInput input;
    SDL_zero(input);

    if (game_has_input)
    {
        scene_runtime_read_input(&input);
    }

    scene_runtime_update(&input, stepping ? 1.0f / (float)editor_project.settings.physics_rate : ImGui::GetIO().DeltaTime);
    capture_mouse();

    if (scene_runtime_quits())
    {
        editor_stop();
    }
    else if (scene_runtime_next_scene())
    {
        play_scene(scene_runtime_next_scene());
    }
}

void editor_update_animations(void)
{
    float delta_time = 0.0f;

    if (stepping)
    {
        delta_time = 1.0f / (float)editor_project.settings.physics_rate;
    }
    else if (playing ? !paused : editor_preview_animations)
    {
        delta_time = ImGui::GetIO().DeltaTime;
    }

    if (playing)
    {
        delta_time *= scene_runtime_time_scale();
        scene_runtime_set_view(editor_camera());
    }

    scene_animation_update(&editor_scene, delta_time);
}
