// The "Build Game" panel : runs pireneus-build (editor/build-tool/), a program of its own, so that the editor stays
// usable meanwhile and scripts can do the same.

#include "editor.h"

#ifndef PIRENEUS_UWP // a sandboxed app can't start other programs

#ifdef _WIN32
#define EXECUTABLE_EXTENSION ".exe"
#else
#define EXECUTABLE_EXTENSION ""
#endif

static SDL_Process* process;
static ImGuiTextBuffer output;
static char line[1024];          // the one being read
static int line_length;
static int percent;
static char stage[512];
static bool succeeded;
static bool finished;            // there's a result to show
static bool run_after;

static void output_folder(char* out, size_t size)
{
    const char* wanted = editor_project.build.output;
    bool absolute = wanted[0] == '/' || (wanted[0] && wanted[1] == ':');
    SDL_snprintf(out, size, "%s%s", absolute ? "" : editor_project.root, wanted[0] ? wanted : "Build");
}

static void run_game(void)
{
    char folder[PROJECT_PATH_SIZE * 2];
    char program[PROJECT_PATH_SIZE * 2 + 80];
    output_folder(folder, sizeof(folder));
    SDL_snprintf(program, sizeof(program), "%s/%s" EXECUTABLE_EXTENSION, folder, editor_project.name);

    const char* arguments[] = { program, NULL };
    SDL_Process* game = SDL_CreateProcess(arguments, false);

    if (!game)
    {
        editor_set_status("Could not start '%s' : %s", program, SDL_GetError());
    }

    SDL_DestroyProcess(game); // it goes on by itself
}

static void start_build(bool run)
{
    if (process || (editor_dirty && !editor_save_scene()))
    {
        return;
    }

    editor_save_project();

    char program[1024];
    const char* base_path = SDL_GetBasePath();
    SDL_snprintf(program, sizeof(program), "%spireneus-build" EXECUTABLE_EXTENSION, base_path ? base_path : "");

    // A folder ending with a backslash would escape the quote that follows it in the command line.
    char root[PROJECT_PATH_SIZE];
    SDL_snprintf(root, sizeof(root), "%s", editor_project.root);

    for (size_t length = SDL_strlen(root); length > 1 && (root[length - 1] == '\\' || root[length - 1] == '/'); length--)
    {
        root[length - 1] = '\0';
    }

    const char* arguments[] = { program, root, NULL };
    SDL_PropertiesID properties = SDL_CreateProperties();
    SDL_SetPointerProperty(properties, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)arguments);
    SDL_SetNumberProperty(properties, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
    SDL_SetBooleanProperty(properties, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
    process = SDL_CreateProcessWithProperties(properties);
    SDL_DestroyProperties(properties);

    output.clear();
    line_length = 0;
    percent = 0;
    stage[0] = '\0';
    finished = false;
    run_after = run;

    if (!process)
    {
        output.appendf("Could not start '%s' : %s\n", program, SDL_GetError());
        finished = true;
        succeeded = false;
    }
}

// "[ 42%] what it's doing", or anything else.
static void read_line(const char* text)
{
    int value = 0;

    if (SDL_sscanf(text, "[%d%%]", &value) == 1)
    {
        percent = value;
        const char* rest = SDL_strchr(text, ']');
        SDL_snprintf(stage, sizeof(stage), "%s", rest ? rest + 2 : "");
    }

    output.appendf("%s\n", text);
}

void build_game_update(void)
{
    if (!process)
    {
        return;
    }

    char bytes[4096];
    int exit_code = 0;
    bool exited = SDL_WaitProcess(process, false, &exit_code); // before reading : nothing comes after it
    SDL_IOStream* stream = SDL_GetProcessOutput(process);
    size_t count;

    while (stream && (count = SDL_ReadIO(stream, bytes, sizeof(bytes))) > 0)
    {
        for (size_t i = 0; i < count; i++)
        {
            if (bytes[i] == '\n' || line_length == (int)sizeof(line) - 1)
            {
                line[line_length] = '\0';
                line_length = 0;
                read_line(line);
            }
            else if (bytes[i] != '\r')
            {
                line[line_length++] = bytes[i];
            }
        }
    }

    if (!exited)
    {
        return;
    }

    SDL_DestroyProcess(process);
    process = NULL;
    finished = true;
    succeeded = exit_code == 0;
    editor_set_status(succeeded ? "The game is built." : "The game couldn't be built.");

    if (succeeded && run_after)
    {
        run_game();
    }
}

void build_game_shutdown(void)
{
    if (process)
    {
        SDL_KillProcess(process, true);
        SDL_WaitProcess(process, true, NULL);
        SDL_DestroyProcess(process);
        process = NULL;
    }

    output.clear();
    finished = false;
}

static int build_scene_index(const char* path)
{
    for (int i = 0; i < editor_project.build.scene_count; i++)
    {
        if (SDL_strcmp(editor_project.build.scenes[i], path) == 0)
        {
            return i;
        }
    }

    return -1;
}

static bool draw_scenes(void)
{
    BuildSettings* build = &editor_project.build;
    bool changed = false;
    ImGui::SeparatorText("Scenes");

    for (int i = 0; i < asset_database_count(); i++)
    {
        const AssetEntry* entry = asset_database_get(i);

        if (entry->type != ASSET_SCENE)
        {
            continue;
        }

        bool startup = SDL_strcmp(entry->path, editor_project.settings.startup_scene) == 0;
        int index = build_scene_index(entry->path);
        bool included = startup || index >= 0;
        ImGui::BeginDisabled(startup || (index < 0 && build->scene_count == PROJECT_MAX_BUILD_SCENES));

        if (ImGui::Checkbox(entry->path, &included))
        {
            if (included)
            {
                SDL_snprintf(build->scenes[build->scene_count++], sizeof(build->scenes[0]), "%s", entry->path);
            }
            else
            {
                SDL_memmove(build->scenes[index], build->scenes[index + 1], sizeof(build->scenes[0]) * (size_t)(--build->scene_count - index));
            }

            changed = true;
        }

        ImGui::EndDisabled();

        if (startup)
        {
            ImGui::SameLine();
            ImGui::TextDisabled("(startup)");
        }
    }

    return changed;
}

void editor_draw_build_panel(bool* open)
{
    BuildSettings* build = &editor_project.build;
    bool changed = false;
    ImGui::SetNextWindowSize(ImVec2(560, 520), ImGuiCond_FirstUseEver);

    if (!ImGui::Begin(ICON_ROCKET " Build Game", open))
    {
        ImGui::End();
        return;
    }

    ImGui::TextWrapped("A standalone game : one program, and one file of its scenes and what they use, compiled for the engine.");
    changed |= draw_scenes();

    ImGui::SeparatorText("Options");
    ImGui::InputTextWithHint("Folder", "Build", build->output, sizeof(build->output));
    changed |= ImGui::IsItemDeactivatedAfterEdit();
    ImGui::SetItemTooltip("In the project's folder, or a full path");
    bool compress = build->compress_textures != 0;

    if (ImGui::Checkbox("Compress textures", &compress))
    {
        build->compress_textures = compress;
        changed = true;
    }

    ImGui::SetItemTooltip("To BC1, BC3 and BC5 : four to eight times less memory, a little less precise. Sprites never are");

    if (ImGui::Button("Window and graphics settings..."))
    {
        *editor_panel_open(editor_draw_project_settings) = true;
    }

    ImGui::Separator();
    ImGui::BeginDisabled(process != NULL || editor_is_playing() || lighting_is_baking());

    if (ImGui::Button("Build"))
    {
        start_build(false);
    }

    ImGui::SetItemTooltip("Saves the scene first");
    ImGui::SameLine();

    if (ImGui::Button(ICON_PLAY " Build and Run"))
    {
        start_build(true);
    }

    ImGui::EndDisabled();

    if (finished && succeeded)
    {
        ImGui::SameLine();

        if (ImGui::Button("Run"))
        {
            run_game();
        }

        char folder[PROJECT_PATH_SIZE * 2];
        output_folder(folder, sizeof(folder));
        ImGui::SameLine();

        if (ImGui::Button(ICON_FOLDER_OPEN " Open the folder"))
        {
            char url[PROJECT_PATH_SIZE * 2 + 16];
            SDL_snprintf(url, sizeof(url), folder[0] == '/' ? "file://%s" : "file:///%s", folder);

            for (char* c = url; *c; c++)
            {
                *c = *c == '\\' ? '/' : *c;
            }

            SDL_OpenURL(url);
        }
    }

    if (process || finished)
    {
        char label[560];
        SDL_snprintf(label, sizeof(label), process ? "%d %%  %s" : succeeded ? "Built" : "Failed", percent, stage);
        ImGui::ProgressBar(process ? (float)percent / 100.0f : succeeded ? 1.0f : 0.0f, ImVec2(-1.0f, 0.0f), label);
        ImGui::BeginChild("output", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
        ImGui::TextUnformatted(output.begin(), output.end());

        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY())
        {
            ImGui::SetScrollHereY(1.0f);
        }

        ImGui::EndChild();
    }

    if (changed)
    {
        editor_save_project();
    }

    ImGui::End();
}

#else

void build_game_update(void) {}
void build_game_shutdown(void) {}

#endif
