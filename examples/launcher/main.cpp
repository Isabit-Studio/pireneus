// The one executable for every example : a Dear ImGui menu to pick an example, then that example running in the same
// window, with a button back to the menu. The editor is another program : editor/app/.
//
// --example <id> (or the PIRENEUS_EXAMPLE environment variable) starts directly in an example.

#include <stdio.h>

#include <SDL3/SDL.h>

#include "imgui/editor_fonts.h"
#include "imgui/pireneus_imgui.h"

#include "jobs/jobs.h"
#include "platforms/platforms_window.h"
#include "render/backend_choice.h"
#include "renderer/renderer.h"
#include "debug.h"
#include "example.h"

#define WINDOW_WIDTH 1600
#define WINDOW_HEIGHT 900
#define WINDOW_TITLE "Pireneus Examples"

static const Example* const examples[] = {
    &example_hello_triangle,
    &example_2d_test,
    &example_pixel_perfect,
    &example_forward_plus,
    &example_deferred_plus,
    &example_skinned_animation
};

#define EXAMPLE_COUNT ((int)(sizeof(examples) / sizeof(examples[0])))

static const Example* current; // NULL : the menu
static const Example* pending;
static int switch_pending;
static char ini_path[512];
static char failure_message[256];

static void return_to_menu(void)
{
    pending = NULL;
    switch_pending = 1;
}

// A fresh Dear ImGui context for each example, whose window layout is saved under its own name.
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

static void enter(const Example* next)
{
    wait_renderer_idle();

    if (current && current->shutdown)
    {
        current->shutdown();
    }

    current = NULL;
    reset_imgui(next ? next->id : "menu");

    if (next && next->init && !next->init())
    {
        SDL_snprintf(failure_message, sizeof(failure_message), "'%s' failed to start : see the console.", next->title);
        next = NULL;
    }

    current = next;

    char title[128];
    SDL_snprintf(title, sizeof(title), next ? WINDOW_TITLE " - %s" : WINDOW_TITLE, next ? next->title : "");
    set_window_title(title);
}

// A small button in a corner, always on top.
static void draw_back_button(void)
{
    ImGuiIO& io = ImGui::GetIO();

    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 10.0f, io.DisplaySize.y - 10.0f), ImGuiCond_Always, ImVec2(1.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##back", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);

    if (ImGui::Button(ICON_ARROW_LEFT " Menu"))
    {
        return_to_menu();
    }

    ImGui::End();
}

static void draw_menu(void)
{
    ImGuiIO& io = ImGui::GetIO();

    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(SDL_min(760.0f, io.DisplaySize.x - 40.0f), 0.0f), ImGuiCond_Always); // as tall as the list
    ImGui::Begin("Pireneus examples", NULL, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking);

    for (int i = 0; i < EXAMPLE_COUNT; i++)
    {
        ImGui::PushID(i);

        if (ImGui::Button(examples[i]->title, ImVec2(180.0f, 0.0f)))
        {
            pending = examples[i];
            switch_pending = 1;
        }

        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextWrapped("%s", examples[i]->description);
        ImGui::PopID();
    }

    if (failure_message[0])
    {
        ImGui::Separator();
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.4f, 1.0f), "%s", failure_message);
    }

    ImGui::End();
}

static void frame(void)
{
    int window_width = 0;
    int window_height = 0;
    get_window_size(&window_width, &window_height);

    if (window_width <= 0 || window_height <= 0)
    {
        return;
    }

    pireneus_imgui_new_frame();

    if (current)
    {
        if (current->update)
        {
            current->update();
        }

        draw_back_button();
    }
    else
    {
        draw_menu();
    }

    pireneus_imgui_prepare_frame();

    if (begin_frame())
    {
        if (current && current->render)
        {
            current->render();
        }

        pireneus_imgui_draw();
        end_frame();
    }

    if (switch_pending)
    {
        switch_pending = 0;
        failure_message[0] = '\0';
        enter(pending);
    }
}

static const Example* find_example(const char* id)
{
    for (int i = 0; id && i < EXAMPLE_COUNT; i++)
    {
        if (SDL_strcmp(examples[i]->id, id) == 0)
        {
            return examples[i];
        }
    }

    return NULL;
}

// On UWP, the platform layer owns the real entry point and calls this from its view's Run().
#ifdef PIRENEUS_UWP
extern "C" int pireneus_app_main(int argc, char** argv)
#else
int main(int argc, char** argv)
#endif
{
    const char* requested = SDL_getenv("PIRENEUS_EXAMPLE");

    for (int i = 1; i + 1 < argc; i++)
    {
        if (SDL_strcmp(argv[i], "--example") == 0)
        {
            requested = argv[i + 1];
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

    enter(find_example(requested));

    set_redraw_callback(frame);

    DEBUG_LOG("[launcher] entering main loop\n");

    while (handle_events())
    {
        call_redraw_callback();
    }

    DEBUG_LOG("[launcher] shutting down\n");

    wait_renderer_idle();

    if (current && current->shutdown)
    {
        current->shutdown();
    }

    jobs_shutdown();
    pireneus_imgui_shutdown();
    destroy_renderer();
    destroy_window();

    return 0;
}
