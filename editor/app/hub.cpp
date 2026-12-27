// The hub : what the editor shows until a project is open. Creates and opens projects.

#include "editor.h"

#include "assets/image_file.h"
#include "platforms/platforms_paths.h"
#include "renderer/renderer.h"

#define LOGO_PATH "resources/logo_light.png" // the white logo, for the dark theme
#define LOGO_HEIGHT 96                       // in pixels, on screen
#define COPYRIGHT "Copyright \xC2\xA9 2025-2026 Isabit Studio"

static int recent_count = -1; // projects recently opened ; -1 : not read yet

// --- The studio's logo ------------------------------------------------------------------------

static Texture* logo;
static int logo_width;
static int logo_height;
static int logo_tried;

// The logo, cropped to what isn't transparent and reduced to LOGO_HEIGHT by averaging every source pixel
// a destination pixel covers : textures are sampled without filtering, so a 1024 px image drawn ten
// times smaller would alias badly.
static void load_logo(void)
{
    logo_tried = 1;

    char path[512];
    const char* base_path = SDL_GetBasePath();
    SDL_snprintf(path, sizeof(path), "%s%s", base_path ? base_path : "", LOGO_PATH);

    int width = 0;
    int height = 0;
    uint8_t* pixels = image_load(path, &width, &height);

    if (!pixels)
    {
        printf("Could not load the logo '%s'.\n", path);
        return;
    }

    int min_x = width, min_y = height, max_x = -1, max_y = -1;

    for (int y = 0; y < height; y++)
    {
        for (int x = 0; x < width; x++)
        {
            if (pixels[y * width * 4 + x * 4 + 3] > 8)
            {
                min_x = SDL_min(min_x, x);
                min_y = SDL_min(min_y, y);
                max_x = SDL_max(max_x, x);
                max_y = SDL_max(max_y, y);
            }
        }
    }

    if (max_x < 0)
    {
        SDL_free(pixels);
        return;
    }

    int source_width = max_x - min_x + 1;
    int source_height = max_y - min_y + 1;
    logo_height = SDL_min(LOGO_HEIGHT, source_height);
    logo_width = SDL_max(1, (int)((float)source_width * (float)logo_height / (float)source_height + 0.5f));

    uint8_t* reduced = (uint8_t*)SDL_malloc((size_t)logo_width * (size_t)logo_height * 4);

    for (int y = 0; y < logo_height; y++)
    {
        int y0 = min_y + y * source_height / logo_height;
        int y1 = SDL_max(y0 + 1, min_y + (y + 1) * source_height / logo_height);

        for (int x = 0; x < logo_width; x++)
        {
            int x0 = min_x + x * source_width / logo_width;
            int x1 = SDL_max(x0 + 1, min_x + (x + 1) * source_width / logo_width);

            // Colors weighted by alpha, so transparent pixels don't darken the edges.
            float sum[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

            for (int sy = y0; sy < y1; sy++)
            {
                for (int sx = x0; sx < x1; sx++)
                {
                    const uint8_t* p = &pixels[sy * width * 4 + sx * 4];
                    float a = (float)p[3];
                    sum[0] += p[0] * a;
                    sum[1] += p[1] * a;
                    sum[2] += p[2] * a;
                    sum[3] += a;
                }
            }

            uint8_t* out = &reduced[(y * logo_width + x) * 4];
            float count = (float)((x1 - x0) * (y1 - y0));

            for (int c = 0; c < 3; c++)
            {
                out[c] = sum[3] > 0.0f ? (uint8_t)(sum[c] / sum[3] + 0.5f) : 0;
            }

            out[3] = (uint8_t)(sum[3] / count + 0.5f);
        }
    }

    logo = create_texture_from_pixels(reduced, logo_width, logo_height);
    SDL_free(reduced);
    SDL_free(pixels);
}

// --- Projects ---------------------------------------------------------------------------------

static char recent_projects[PROJECT_MAX_RECENT][PROJECT_PATH_SIZE];
static char new_project_name[64] = "My Game";
static char new_project_location[PROJECT_PATH_SIZE];
static int new_project_template;
static char project_error[256];

static void open_project(const char* path)
{
    project_error[0] = '\0';
    recent_count = -1; // it changes
    editor_request_project(path);
}

static void on_location_chosen(void* user_data, const char* const* paths, int count)
{
    (void)user_data;

    if (paths && count > 0)
    {
        SDL_snprintf(new_project_location, sizeof(new_project_location), "%s", paths[0]);
    }
}

static void on_project_chosen(void* user_data, const char* const* paths, int count)
{
    (void)user_data;

    if (paths && count > 0)
    {
        Project probe;

        if (project_open(paths[0], &probe))
        {
            open_project(probe.root);
        }
        else
        {
            SDL_snprintf(project_error, sizeof(project_error), "No project in this folder.");
        }
    }
}

// The demo projects of the source tree (demos/, see docs/Demo-Scenes.md) : read where they are, their
// large assets included, rather than copied next to the executable.
#define MAX_DEMOS 16

static char demo_paths[MAX_DEMOS][PROJECT_PATH_SIZE];
static char demo_names[MAX_DEMOS][64];
static int demo_count = -1;

static SDL_EnumerationResult SDLCALL add_demo(void* user_data, const char* directory, const char* name)
{
    (void)user_data;

    char project_file[PROJECT_PATH_SIZE + 64];
    SDL_snprintf(project_file, sizeof(project_file), "%s%s/project.pireneus", directory, name);

    if (demo_count < MAX_DEMOS && SDL_GetPathInfo(project_file, NULL))
    {
        SDL_snprintf(demo_paths[demo_count], sizeof(demo_paths[demo_count]), "%s%s", directory, name);
        SDL_snprintf(demo_names[demo_count], sizeof(demo_names[demo_count]), "%s", name);
        demo_count++;
    }

    return SDL_ENUM_CONTINUE;
}

static void find_demos(void)
{
    demo_count = 0;

#ifdef PIRENEUS_DEMOS_DIRECTORY
    SDL_EnumerateDirectory(PIRENEUS_DEMOS_DIRECTORY, add_demo, NULL);
#endif
}

static void draw_projects(void)
{
    if (recent_count < 0)
    {
        recent_count = project_recent_list(recent_projects);
        project_default_location(new_project_location, sizeof(new_project_location));
    }

    ImGui::SeparatorText("Projects");

    ImGui::SetNextItemWidth(200);
    ImGui::InputText("Name", new_project_name, sizeof(new_project_name));
    ImGui::SameLine();
    ImGui::RadioButton("3D", &new_project_template, PROJECT_TEMPLATE_3D);
    ImGui::SameLine();
    ImGui::RadioButton("2D", &new_project_template, PROJECT_TEMPLATE_2D);

    ImGui::SetNextItemWidth(440);
    ImGui::InputText("##location", new_project_location, sizeof(new_project_location));
    ImGui::SameLine();

    if (ImGui::Button(ICON_FOLDER " Browse"))
    {
        platform_show_open_folder_dialog(on_location_chosen, NULL);
    }

    if (ImGui::Button(ICON_FOLDER_PLUS " Create Project", ImVec2(180.0f, 0.0f)))
    {
        Project created;

        if (project_create(new_project_location, new_project_name, (ProjectTemplate)new_project_template, &created))
        {
            project_error[0] = '\0';
            open_project(created.root);
        }
        else
        {
            SDL_snprintf(project_error, sizeof(project_error), "Could not create the project : does it already exist ?");
        }
    }

    ImGui::SameLine();

    if (ImGui::Button(ICON_FOLDER " Open Project...", ImVec2(180.0f, 0.0f)))
    {
        platform_show_open_folder_dialog(on_project_chosen, NULL);
    }

    if (project_error[0])
    {
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.4f, 1.0f), "%s", project_error);
    }

    if (demo_count < 0)
    {
        find_demos();
    }

    if (demo_count > 0)
    {
        ImGui::Spacing();
        ImGui::TextDisabled("Demos");

        for (int i = 0; i < demo_count; i++)
        {
            ImGui::PushID(1000 + i);

            if (ImGui::Selectable(demo_names[i]))
            {
                open_project(demo_paths[i]);
            }

            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%s", demo_paths[i]);
            }

            ImGui::PopID();
        }
    }

    if (recent_count > 0)
    {
        ImGui::Spacing();
        ImGui::TextDisabled("Recent");

        for (int i = 0; i < recent_count; i++)
        {
            ImGui::PushID(i);

            if (ImGui::Selectable(recent_projects[i]))
            {
                open_project(recent_projects[i]);
            }

            ImGui::PopID();
        }
    }
}

void hub_draw(void)
{
    ImGuiIO& io = ImGui::GetIO();

    ImVec2 size(SDL_min(760.0f, io.DisplaySize.x - 40.0f), SDL_min(760.0f, io.DisplaySize.y - 40.0f));
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(size, ImGuiCond_Always);
    ImGui::Begin("Pireneus Editor", NULL, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking);

    if (!logo_tried)
    {
        load_logo();
    }

    if (logo)
    {
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - (float)logo_width) * 0.5f);
        ImGui::Image(pireneus_imgui_texture(logo), ImVec2((float)logo_width, (float)logo_height));
        ImGui::Spacing();
    }

    draw_projects();

    // The copyright, centered at the bottom of the window.
    float text_width = ImGui::CalcTextSize(COPYRIGHT).x;
    ImGui::SetCursorPos(ImVec2((ImGui::GetWindowWidth() - text_width) * 0.5f,
        ImGui::GetWindowHeight() - ImGui::GetStyle().WindowPadding.y - ImGui::GetTextLineHeight()));
    ImGui::TextDisabled("%s", COPYRIGHT);

    ImGui::End();
}

void hub_shutdown(void)
{
    if (logo)
    {
        destroy_texture(logo);
        logo = NULL;
    }
}
