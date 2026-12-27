// Playing the scene in the editor : with the engine's own runtime (scene/scene_runtime.h), as a standalone game does.

#include "editor.h"

#include "platforms/platforms_input.h"
#include "scene/scene_runtime.h"

bool editor_preview_animations;

static bool playing;
static bool paused;
static bool step_once;
static bool stepping;       // this frame is a single step
static bool game_has_input;

bool editor_is_playing(void) { return playing; }
bool editor_is_paused(void) { return paused; }
bool editor_game_has_input(void) { return game_has_input; }

void editor_give_input(bool to_game)
{
    game_has_input = to_game;
    input_set_mouse_captured(to_game);
}

void editor_play(void)
{
    if (playing)
    {
        return;
    }

    editor_keep_scene();
    level_editor_reset();
    tilemap_set_editing(false);

    if (!scene_runtime_start(&editor_scene, &editor_project.settings))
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

void editor_stop(void)
{
    if (!playing)
    {
        return;
    }

    scene_runtime_stop();
    scene_animation_clear();
    editor_give_input(false);
    playing = false;
    paused = false;
    editor_restore_scene();
    editor_set_status("Stopped.");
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

    scene_animation_update(&editor_scene, delta_time);
}
