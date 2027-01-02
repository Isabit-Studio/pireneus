// The editor : a window, showing the hub (hub.cpp), then the project opened from it (editor.cpp).
//
//     pireneus-editor [--project <folder>]

#include "editor.h"

#include "jobs/jobs.h"
#include "platforms/platforms_window.h"
#include "render/backend_choice.h"
#include "renderer/renderer.h"

#define WINDOW_WIDTH 1600
#define WINDOW_HEIGHT 900
#define WINDOW_TITLE "Pireneus Editor"

static bool editing;                             // a project ; false : the hub
static char requested_project[PROJECT_PATH_SIZE];
static bool switch_requested;
static char ini_path[512];

void editor_request_project(const char* path)
{
    SDL_snprintf(requested_project, sizeof(requested_project), "%s", path);
    switch_requested = true;
}

// A fresh Dear ImGui context for each, whose window layout is saved under its own name.
static void reset_imgui(const char* name)
{
    pireneus_imgui_shutdown();
    pireneus_imgui_init();
    editor_setup_fonts();

    const char* base_path = SDL_GetBasePath();
    SDL_snprintf(ini_path, sizeof(ini_path), "%simgui_%s.ini", base_path ? base_path : "", name);
    ImGui::GetIO().IniFilename = ini_path;
    ImGui::LoadIniSettingsFromDisk(ini_path);
}

static void switch_project(void)
{
    wait_renderer_idle();

    if (editing)
    {
        editor_close();
        editing = false;
    }

    if (requested_project[0])
    {
        reset_imgui("editor");
        editing = editor_open(requested_project);
    }

    if (!editing)
    {
        reset_imgui("hub");
        set_window_title(WINDOW_TITLE);
    }
}

static void frame(void)
{
    int window_width = 0;
    int window_height = 0;
    get_window_size(&window_width, &window_height);

    if (editing)
    {
        lighting_advance_bake(); // minimized too
    }

    if (window_width <= 0 || window_height <= 0)
    {
        return;
    }

    pireneus_imgui_new_frame();

    if (editing)
    {
        editor_update();
    }
    else
    {
        hub_draw();
    }

    pireneus_imgui_prepare_frame();

    if (begin_frame())
    {
        if (editing)
        {
            editor_render();
        }

        pireneus_imgui_draw();
        end_frame();
    }

    if (switch_requested)
    {
        switch_requested = false;
        switch_project();
    }
}

// On UWP, the platform layer owns the real entry point and calls this from its view's Run().
#ifdef PIRENEUS_UWP
extern "C" int pireneus_app_main(int argc, char** argv)
#else
int main(int argc, char** argv)
#endif
{
    for (int i = 1; i + 1 < argc; i++)
    {
        if (SDL_strcmp(argv[i], "--project") == 0)
        {
            SDL_snprintf(requested_project, sizeof(requested_project), "%s", argv[i + 1]);
        }
    }

    if (!create_window(WINDOW_TITLE, WINDOW_WIDTH, WINDOW_HEIGHT))
    {
        printf("Failed to create window.\n");
        return -1;
    }

    renderer_ask_backend();

    if (!create_renderer(get_window()))
    {
        printf("Failed to initialize the renderer.\n");
        destroy_window();
        return -1;
    }

    if (!pireneus_imgui_init())
    {
        printf("Failed to initialize Dear ImGui.\n");
        destroy_renderer();
        destroy_window();
        return -1;
    }

    switch_project();
    set_redraw_callback(frame);

    while (handle_events())
    {
        call_redraw_callback();
    }

    wait_renderer_idle();

    if (editing)
    {
        editor_close();
    }

    hub_shutdown();
    jobs_shutdown();
    pireneus_imgui_shutdown();
    destroy_renderer();
    destroy_window();

    return 0;
}
