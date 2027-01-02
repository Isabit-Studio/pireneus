// Playing the scene in the editor : with the engine's own runtime (scene/scene_runtime.h), as a standalone game does.

#include "editor.h"

#include "physics/physics.h"
#include "platforms/platforms_input.h"
#include "scene/scene_file.h"
#include "scene/scene_render.h"
#include "scene/scene_runtime.h"
#include "world/world_build.h"

bool editor_preview_animations;

static bool playing;
static bool paused;
static bool step_once;
static bool stepping;       // this frame is a single step
static bool game_has_input;
static bool mouse_captured;
static char edited_path[ASSET_PATH_SIZE]; // the scene that's being edited : scripts may load others
static bool too_large;      // the scene that couldn't be played
static WorldBuild* world;   // the one being played, with the scenes placed in it, and its cells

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

static void object_extent(void* context, const SceneObject* object, float out_half[3], float out_center[3])
{
    (void)context;
    physics_object_extent(object, out_half, out_center);
}

static void stop_scene(void)
{
    scene_runtime_stop();
    world_build_free(world); // the runtime reads its cells until then
    world = NULL;
}

// What's in editor_scene : made into the world that a standalone game would have.
static bool start_scene(const char* path)
{
    WorldBuildOptions options = { object_extent, NULL, NULL };
    world = world_build_create(&editor_scene, path, &options);
    world_build_partition(world);

    too_large = !world_build_fill(world, &editor_scene);

    if (too_large || !scene_runtime_start(&editor_scene, path, &editor_project.settings, world_build_scene_world(world)))
    {
        world_build_free(world);
        world = NULL;
        return false;
    }

    return true;
}

int editor_played_meshes(uint32_t* out_meshes)
{
    int count = 0;

    for (int s = 0; world && s < world_build_scene_count(world); s++)
    {
        const SceneObject* objects;
        int object_count;
        world_build_scene(world, s, &objects, &object_count);

        for (int i = 0; i < object_count; i++)
        {
            if (objects[i].mesh)
            {
                if (out_meshes)
                {
                    out_meshes[count] = objects[i].mesh;
                }

                count++;
            }
        }
    }

    return count;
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
    terrain_set_editing(false);

    editor_store_view(&editor_scene); // what the world is first loaded around ; it's only for this game : the scene is restored

    if (!start_scene(editor_scene_path))
    {
        editor_restore_scene();
        editor_set_status(too_large ? "More than %d objects would always be there : give the scene a grid, in the World panel." : "Could not start the simulation.",
            SCENE_MAX_OBJECTS);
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
        hlod_scene_loaded();
    }

    scene_render_clear();
}

void editor_stop(void)
{
    if (!playing)
    {
        return;
    }

    stop_scene();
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

    stop_scene();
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
        loaded = start_scene(path);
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
