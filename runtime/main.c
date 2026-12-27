// A standalone game : plays the pack next to the executable (assets/pak.h), made by the editor's "Build Game" or by
// pireneus-build. No editor, no importer, no file format but its own.
//
// The project's scripts are in a library next to it too, or, compiled with PIRENEUS_STATIC_SCRIPTS, linked with this.
//
//     game                        the game, from its startup scene
//     game --scene <path>         from another of its scenes
//     game --pack <file>          another pack
//     game --frames <count>       quits after that many frames, and prints how long they took : for tests and benchmarks

#include <SDL3/SDL.h>
#include <stdio.h>

#include "assets/pak.h"
#include "audio/audio.h"
#include "jobs/jobs.h"
#include "platforms/platforms_input.h"
#include "platforms/platforms_window.h"
#include "renderer/render2d/render2d.h"
#include "renderer/render3d/render3d.h"
#include "renderer/renderer.h"
#include "scene/scene_animation.h"
#include "scene/scene_lighting.h"
#include "scene/scene_render.h"
#include "scene/scene_runtime.h"
#include "script/script_registry.h"

#define MAX_FRAME_TIME 0.1f // a slower frame slows the game down, rather than making it jump

static const PakGame* game;
static Scene scene;
static char scene_path[SCENE_PATH_SIZE];
static Uint64 last_time;
static int mouse_released; // Escape gives the mouse back to the player, when a script has it (and takes it again)
static int mouse_captured;
static int escape_was_down;

// What a script chose, or where the scene was last seen from in the editor.
static void find_camera(SceneCamera* camera)
{
    if (scene_runtime_camera(camera))
    {
        return;
    }

    SDL_zerop(camera);
    Vec3 target = vec3(scene.view_target[0], scene.view_target[1], scene.view_target[2]);
    float distance = scene.has_view ? scene.view_distance : 10.0f;
    int is_2d = game->settings.render_path == RENDER_PATH_2D;

    camera->target = target;
    camera->eye = is_2d ? vec3(target.x, target.y, target.z + distance) :
        scene_view_orbit(target, scene.view_yaw, scene.has_view ? scene.view_pitch : 0.3f, distance);
    camera->orthographic = is_2d;
    camera->half_height = distance * 0.5f;
}

static void capture_mouse(void)
{
    int escape = input_is_key_down(SCANCODE_ESCAPE);
    int wanted = scene_runtime_wants_mouse();

    if (!wanted)
    {
        mouse_released = 0;
    }
    else if (escape && !escape_was_down)
    {
        mouse_released = !mouse_released;
    }

    escape_was_down = escape;

    if (mouse_captured != (wanted && !mouse_released))
    {
        mouse_captured = !mouse_captured;
        input_set_mouse_captured(mouse_captured);
    }
}

static int play_scene(const char* path)
{
    if (!pak_load_scene(path, &scene))
    {
        return 0;
    }

    SDL_strlcpy(scene_path, path, sizeof(scene_path));
    return scene_runtime_start(&scene, scene_path, &game->settings);
}

// What the scripts asked for, during the last frame. 0 : to stop there.
static int follow_scripts(void)
{
    if (scene_runtime_quits())
    {
        return 0;
    }

    const char* next = scene_runtime_next_scene();

    if (!next)
    {
        return 1;
    }

    char path[SCENE_PATH_SIZE];
    SDL_strlcpy(path, next, sizeof(path));

    if (!pak_has_scene(path))
    {
        printf("The scene '%s' isn't in the game : add it to the ones it's made of (Build Game), or to a script's property.\n", path);
        SDL_strlcpy(path, scene_path, sizeof(path)); // the same one again, rather than one where nothing goes on
    }

    scene_runtime_stop();

    if (!play_scene(path))
    {
        return 0;
    }

    last_time = SDL_GetPerformanceCounter(); // loading isn't time spent playing
    return 1;
}

static int open_scripts(void)
{
#ifdef PIRENEUS_STATIC_SCRIPTS
    extern const ScriptLibrary* pireneus_scripts_main(const ScriptEngine* engine);
    return scripts_open_linked(pireneus_scripts_main);
#else
    if (game->scripts == PAK_NO_SCRIPTS)
    {
        return 1;
    }

    char path[1024];
    const char* base_path = SDL_GetBasePath();
    SDL_snprintf(path, sizeof(path), "%s" SCRIPT_LIBRARY_FILE_NAME, base_path ? base_path : "");
    return game->scripts == PAK_SCRIPTS_IN_LIBRARY && scripts_open(path);
#endif
}

static void frame(void)
{
    int width = 0;
    int height = 0;
    get_window_size(&width, &height);

    if (width <= 0 || height <= 0)
    {
        return;
    }

    Uint64 now = SDL_GetPerformanceCounter();
    float delta_time = (float)((double)(now - last_time) / (double)SDL_GetPerformanceFrequency());
    last_time = now;
    delta_time = SDL_min(delta_time, MAX_FRAME_TIME);

    capture_mouse();

    RuntimeInput input;
    scene_runtime_read_input(&input);

    if (mouse_released)
    {
        input.mouse_dx = input.mouse_dy = 0.0f;
    }

    scene_runtime_update(&input, delta_time);
    scene_animation_update(&scene, delta_time * scene_runtime_time_scale());

    SceneCamera camera;
    SceneView view;
    const float area[4] = { 0.0f, 0.0f, (float)width, (float)height };
    find_camera(&camera);
    scene_view_compute(&view, &camera, area, width, height);
    scene_runtime_set_view(&view);
    scene_render_prepare(&scene, &game->settings, &view, scene_runtime_changed() ? SCENE_RENDER_LIVE : 0);

    if (begin_frame())
    {
        scene_render_draw(width, height);
        end_frame();
    }
}

static int fail(const char* message)
{
    printf("%s\n", message);

    // No console to read it in.
    if (!SDL_getenv("PIRENEUS_HEADLESS"))
    {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, game ? game->name : "Pireneus", message, NULL);
    }

    return 1;
}

// On UWP, the platform layer owns the real entry point and calls this from its view's Run().
#ifdef PIRENEUS_UWP
int pireneus_app_main(int argc, char** argv)
#else
int main(int argc, char** argv)
#endif
{
    Uint64 start = SDL_GetTicks();
    char pack[1024];
    const char* start_scene = NULL;
    const char* base_path = SDL_GetBasePath();
    int frame_limit = 0;
    SDL_snprintf(pack, sizeof(pack), "%s%s", base_path ? base_path : "", PAK_FILE_NAME);

    for (int i = 1; i + 1 < argc; i++)
    {
        if (SDL_strcmp(argv[i], "--scene") == 0)
        {
            start_scene = argv[++i];
        }
        else if (SDL_strcmp(argv[i], "--pack") == 0)
        {
            SDL_snprintf(pack, sizeof(pack), "%s", argv[++i]);
        }
        else if (SDL_strcmp(argv[i], "--frames") == 0)
        {
            frame_limit = SDL_atoi(argv[++i]);
        }
    }

    game = pak_open(pack);

    if (!game)
    {
        return fail("The game's data (game.pak) can't be opened.");
    }

    if (!open_scripts())
    {
        return fail("The game's scripts can't be opened.");
    }

    const ProjectSettings* settings = &game->settings;

    if (settings->graphics_api != GRAPHICS_API_AUTO)
    {
        renderer_set_backend(settings->graphics_api == GRAPHICS_API_VULKAN ? "vulkan" : "dx12");
    }

    if (!create_window(game->name, settings->window_width, settings->window_height))
    {
        return fail("The game's window can't be opened.");
    }

    if (!create_renderer(get_window()))
    {
        destroy_window();
        return fail("The graphics card, or its driver, can't run this game.");
    }

    int is_3d = settings->render_path != RENDER_PATH_2D;

    if (is_3d)
    {
        if (!render3d_create())
        {
            destroy_renderer();
            destroy_window();
            return fail("The graphics card can't draw this game.");
        }

        render3d_set_settings(&settings->quality, &settings->look);
        render3d_set_pipeline(settings->render_path == RENDER_PATH_FORWARD_PLUS ? RENDER3D_FORWARD_PLUS : RENDER3D_DEFERRED_PLUS);
    }

    audio_init();
    audio_set_volumes(settings->master_volume, settings->music_volume, settings->sound_volume);

    int loaded = play_scene(start_scene ? start_scene : game->startup_scene);

    if (loaded)
    {
        if (settings->fullscreen)
        {
            set_window_fullscreen(1);
        }

        set_redraw_callback(frame);
        last_time = SDL_GetPerformanceCounter();

        Uint64 first_frame = last_time;
        int frames = 0;

        while (handle_events())
        {
            call_redraw_callback();

            if (frames++ == 0)
            {
                printf("First frame after %d ms.\n", (int)(SDL_GetTicks() - start));
                first_frame = SDL_GetPerformanceCounter();
            }
            else if (frame_limit > 0 && frames >= frame_limit)
            {
                double seconds = (double)(SDL_GetPerformanceCounter() - first_frame) / (double)SDL_GetPerformanceFrequency();
                printf("%d frames, %.3f ms each.\n", frames - 1, seconds * 1000.0 / (double)(frames - 1));
                break;
            }

            if (!follow_scripts())
            {
                break;
            }
        }

        scene_runtime_stop();
    }

    wait_renderer_idle();
    scene_animation_clear();
    scene_render_shutdown();
    scene_lighting_set(NULL);

    if (!loaded)
    {
        fail("The game's first scene can't be loaded.");
    }

    scripts_close();
    pak_close();
    render2d_shutdown();

    if (is_3d)
    {
        render3d_destroy();
    }

    audio_shutdown();
    jobs_shutdown();
    destroy_renderer();
    destroy_window();

    return loaded ? 0 : 1;
}
