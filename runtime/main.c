// A standalone game : plays the pack next to the executable (assets/pak.h), made by the editor's "Build Game" or by
// pireneus-build. No editor, no importer, no file format but its own.
//
// The project's scripts are in a library next to it too, or, compiled with PIRENEUS_STATIC_SCRIPTS, linked with this.
//
//     game                        the game, from its startup scene
//     game --scene <path>         from another of its scenes
//     game --pack <file>          another pack
//     game --frames <count>       quits after that many frames, and prints how long they took : for tests and benchmarks
//     game --headless             a server : the same simulation without a window, a picture or sounds, at the physics'
//                                 rate, until Ctrl+C. What it's loaded around is up to the scripts (engine->world.set_source) ;
//                                 with --frames, as fast as it goes

#include <SDL3/SDL.h>
#include <signal.h>
#include <stdio.h>

#if defined(_WIN32) && !defined(PIRENEUS_UWP)
#include <windows.h>
#endif

#include "assets/pak.h"
#include "audio/audio.h"
#include "jobs/jobs.h"
#include "platforms/platforms_input.h"
#include "platforms/platforms_window.h"
#include "renderer/render2d/render2d.h"
#include "renderer/render3d/render3d.h"
#include "renderer/renderer.h"
#include "scene/scene_animation.h"
#include "scene/scene_hlod.h"
#include "scene/scene_lighting.h"
#include "scene/scene_render.h"
#include "scene/scene_runtime.h"
#include "scene/scene_terrain.h"
#include "script/script_registry.h"
#include "streaming/asset_streaming.h"

#define MAX_FRAME_TIME 0.1f // a slower frame slows the game down, rather than making it jump
#define MAX_SERVER_DELAY 0.25 // seconds : a server that's later than that doesn't catch up with the clock anymore

static const PakGame* game;
static Scene scene;
static char scene_path[SCENE_PATH_SIZE];
static WorldPos view_origin; // it follows the camera
static Uint64 last_time;
static int mouse_released; // Escape gives the mouse back to the player, when a script has it (and takes it again)
static int mouse_captured;
static int escape_was_down;
static int headless;
static volatile sig_atomic_t interrupted;

// What a script chose, or where the scene was last seen from in the editor.
static void find_camera(SceneCamera* camera)
{
    if (scene_runtime_camera(camera))
    {
        return;
    }

    SDL_zerop(camera);
    WorldPos target = world_from_array(scene.view_target);
    float distance = scene.has_view ? scene.view_distance : 10.0f;
    int is_2d = game->settings.render_path == RENDER_PATH_2D;

    camera->target = target;
    camera->eye = is_2d ? world_pos(target.x, target.y, target.z + distance) :
        scene_view_orbit(target, scene.view_yaw, scene.has_view ? scene.view_pitch : 0.3f, distance);
    camera->orthographic = is_2d;
    camera->half_height = distance * 0.5f;
    camera->view_distance = scene.partition.view_distance;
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
    return scene_runtime_start(&scene, scene_path, &game->settings, pak_scene_world());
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
    world_follow_origin(&view_origin, camera.eye);
    camera.view_distance = SDL_max(camera.view_distance, scene_terrain_view_distance(&scene, camera.eye));
    scene_view_compute(&view, &camera, view_origin, area, width, height);
    scene_runtime_set_view(&view);

    const int* changed = NULL;
    int changed_count = scene_runtime_changes(&changed);

    if (changed_count > 0)
    {
        scene_render_touch(changed, changed_count);
    }

    scene_render_prepare(&scene, &game->settings, &view, changed_count < 0 ? SCENE_RENDER_LIVE : 0);

    if (begin_frame())
    {
        scene_render_draw(width, height);
        end_frame();
    }
}

static void print_frames(int count, Uint64 duration, Uint64 worst)
{
    double to_ms = 1000.0 / (double)SDL_GetPerformanceFrequency();
    printf("%d frames, %.3f ms each, %.3f ms at worst.\n", count, (double)duration * to_ms / (double)count, (double)worst * to_ms);

    if (scene_streaming_active())
    {
        SceneStreamingStats stats;
        scene_streaming_stats(&stats);
        printf("World : %d cells in, %d on their way, %d objects, %d remembered ; streaming took %.3f ms at worst.\n", stats.cells_in,
            stats.cells_loading, stats.objects, stats.remembered, stats.worst_ms);
    }

    if (scene_hlod_active())
    {
        SceneHlodStats stats;
        scene_hlod_get_stats(&stats);
        printf("HLODs : %d proxies drawn, for %d parts of objects ; %d triangles, %d on their way, %.1f MB.\n", stats.proxies, stats.replaced,
            stats.triangles, stats.loading, (double)stats.memory / (1024.0 * 1024.0));
    }

    AssetStreamingStats assets;
    asset_streaming_get_stats(&assets);

    if (assets.textures + assets.meshes > 0)
    {
        printf("Streaming : %d textures and %d meshes, %.1f MB out of %.1f, budget %.0f MB, %d on their way ; it took %.3f ms at worst.\n", assets.textures,
            assets.meshes, (double)assets.memory / (1024.0 * 1024.0), (double)assets.whole / (1024.0 * 1024.0),
            (double)assets.budget / (1024.0 * 1024.0), assets.loading, assets.worst_ms);
    }
}

static int fail(const char* message)
{
    printf("%s\n", message);

    // No console to read it in.
    if (!headless && !SDL_getenv("PIRENEUS_HEADLESS"))
    {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, game ? game->name : "Pireneus", message, NULL);
    }

    return 1;
}

static void interrupt(int number)
{
    (void)number;
    interrupted = 1;
}

// A game isn't a console program on Windows : its server joins the one it's started from, for Ctrl+C, and writes into it
// unless it's told where to.
static void open_console(void)
{
#if defined(_WIN32) && !defined(PIRENEUS_UWP)
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);

    if (AttachConsole(ATTACH_PARENT_PROCESS) && (!output || output == INVALID_HANDLE_VALUE))
    {
        FILE* ignored;
        freopen_s(&ignored, "CONOUT$", "w", stdout);
        freopen_s(&ignored, "CONOUT$", "w", stderr);
    }
#endif
}

// Steps of the physics' length, when the clock says so. Returns the program's exit code.
static int run_server(const char* start_scene, int step_limit)
{
    const float step = 1.0f / (float)SDL_max(1, game->settings.physics_rate);
    const Uint64 frequency = SDL_GetPerformanceFrequency();
    RuntimeInput input;
    SDL_zero(input);
    pak_set_headless(1);

    if (!play_scene(start_scene))
    {
        return fail("The game's first scene can't be loaded.");
    }

    signal(SIGINT, interrupt);
    signal(SIGTERM, interrupt);
    printf("Server : '%s', %d steps per second.\n", start_scene, game->settings.physics_rate);
    fflush(stdout);

    Uint64 first = SDL_GetPerformanceCounter();
    Uint64 busy = 0;
    Uint64 worst = 0;
    double due = 0.0; // seconds since `first`
    int steps = 0;

    while (!interrupted && (step_limit <= 0 || steps < step_limit))
    {
        const int* changed;
        Uint64 begin = SDL_GetPerformanceCounter();
        scene_runtime_update(&input, step);
        scene_animation_update(&scene, step * scene_runtime_time_scale());
        scene_runtime_changes(&changed); // nothing is drawn
        steps++;

        if (!follow_scripts())
        {
            break;
        }

        Uint64 end = SDL_GetPerformanceCounter();
        busy += end - begin;
        worst = SDL_max(worst, end - begin);
        due += step;

        double ahead = due - (double)(end - first) / (double)frequency;

        if (step_limit <= 0 && ahead > 0.0)
        {
            SDL_DelayPrecise((Uint64)(ahead * 1e9));
        }
        else if (ahead < -MAX_SERVER_DELAY)
        {
            due -= ahead;
        }
    }

    print_frames(SDL_max(1, steps), busy, worst);
    scene_runtime_stop();
    scene_animation_clear();
    scripts_close();
    pak_close();
    jobs_shutdown();
    return 0;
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

    for (int i = 1; i < argc; i++)
    {
        if (SDL_strcmp(argv[i], "--headless") == 0)
        {
            headless = 1;
        }
        else if (i + 1 == argc)
        {
            break; // the others have a value
        }
        else if (SDL_strcmp(argv[i], "--scene") == 0)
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

    if (headless)
    {
        ScriptHost host;
        SDL_zero(host);
        host.headless = 1;
        scripts_set_host(&host);
        open_console();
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

    if (headless)
    {
        return run_server(start_scene ? start_scene : game->startup_scene, frame_limit);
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
        Uint64 previous_frame = last_time;
        Uint64 worst_frame = 0;
        int frames = 0;

        while (handle_events())
        {
            call_redraw_callback();

            if (frames++ == 0)
            {
                printf("First frame after %d ms.\n", (int)(SDL_GetTicks() - start));
                first_frame = previous_frame = SDL_GetPerformanceCounter();
            }
            else if (frame_limit > 0)
            {
                Uint64 now = SDL_GetPerformanceCounter();
                worst_frame = SDL_max(worst_frame, now - previous_frame);
                previous_frame = now;

                if (frames >= frame_limit)
                {
                    print_frames(frames - 1, now - first_frame, worst_frame);
                    break;
                }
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
    scene_hlod_set(NULL);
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
