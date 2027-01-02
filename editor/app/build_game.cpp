// The "Build Game" panel : runs pireneus-build (editor/build-tool/), as anything else can.

#include "editor.h"

#include "script/script_project.h"

#ifndef PIRENEUS_UWP // a sandboxed app can't start other programs

#define PROGRAM_PREFIX "Program: "

static ToolProcess builder;
static char built_program[PROJECT_PATH_SIZE * 2]; // the last one's
static int percent;
static char stage[512];
static bool finished;            // there's a result to show
static bool run_after;

static void output_folder(const char* wanted, char* out, size_t size)
{
    bool absolute = wanted[0] == '/' || (wanted[0] && wanted[1] == ':');
    SDL_snprintf(out, size, "%s%s", absolute ? "" : editor_project.root, wanted[0] ? wanted : "Build");
}

static void run_game(void)
{
    const char* arguments[] = { built_program, NULL };
    SDL_Process* game = SDL_CreateProcess(arguments, false);

    if (!game)
    {
        editor_set_status("Could not start '%s' : %s", built_program, SDL_GetError());
    }

    SDL_DestroyProcess(game); // it goes on by itself
}

// `output` : "" for the project's own choice ; `link` : a ScriptLink.
static bool start_build(const char* output, int link, bool run)
{
    if (builder.process || scripts_compiling() || editor_is_playing() || lighting_is_baking() || (editor_dirty && !editor_save_scene()))
    {
        return false;
    }

    editor_save_project();

    char folder[PROJECT_PATH_SIZE * 2];
    char project[PROJECT_PATH_SIZE];
    output_folder(output[0] ? output : editor_project.build.output, folder, sizeof(folder));
    tool_project_folder(project, sizeof(project));
    const char* arguments[] = { project, folder, "--link", link == SCRIPT_LINK_STATIC ? "static" : "dynamic", NULL };

    percent = 0;
    stage[0] = '\0';
    run_after = run;
    hlod_release(); // it brings them up to date
    finished = !tool_start(&builder, arguments);

    if (finished)
    {
        hlod_scene_loaded();
    }

    return !finished;
}

int build_game_start(const char* output, int link)
{
    *editor_panel_open(editor_draw_build_panel) = true;
    return start_build(output ? output : "", link, false);
}

bool build_game_running(void)
{
    return builder.process != NULL;
}

// "[ 42%] what it's doing", or anything else.
static void read_line(const char* text)
{
    int value = 0;

    if (SDL_sscanf(text, "[%d%%]", &value) == 1)
    {
        percent = value;
        const char* rest = SDL_strchr(text, ']');
        SDL_snprintf(stage, sizeof(stage), "%s", rest[1] ? rest + 2 : "");
    }
    else if (SDL_strncmp(text, PROGRAM_PREFIX, SDL_strlen(PROGRAM_PREFIX)) == 0)
    {
        SDL_snprintf(built_program, sizeof(built_program), "%s", text + SDL_strlen(PROGRAM_PREFIX));
    }
}

void build_game_update(void)
{
    if (!tool_update(&builder, read_line))
    {
        return;
    }

    finished = true;
    hlod_scene_loaded();
    editor_set_status(builder.succeeded ? "The game is built." : "The game couldn't be built.");

    if (builder.succeeded && run_after)
    {
        run_game();
    }
}

void build_game_shutdown(void)
{
    tool_stop(&builder);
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
    changed |= editor_script_link_combo();

    if (ImGui::Button("Window and graphics settings..."))
    {
        *editor_panel_open(editor_draw_project_settings) = true;
    }

    ImGui::Separator();
    ImGui::BeginDisabled(builder.process != NULL || scripts_compiling() || editor_is_playing() || lighting_is_baking());

    if (ImGui::Button("Build"))
    {
        start_build("", build->script_link, false);
    }

    ImGui::SetItemTooltip("Saves the scene first");
    ImGui::SameLine();

    if (ImGui::Button(ICON_PLAY " Build and Run"))
    {
        start_build("", build->script_link, true);
    }

    ImGui::EndDisabled();

    if (finished && builder.succeeded)
    {
        ImGui::SameLine();

        if (ImGui::Button("Run"))
        {
            run_game();
        }

        ImGui::SameLine();

        if (ImGui::Button(ICON_FOLDER_OPEN " Open the folder"))
        {
            char folder[PROJECT_PATH_SIZE * 2];
            SDL_snprintf(folder, sizeof(folder), "%s", built_program);
            char* end = SDL_strrchr(folder, '/');

            if (end)
            {
                *end = '\0';
            }

            editor_open_in_system(folder);
        }
    }

    if (builder.process || finished)
    {
        bool running = builder.process != NULL;
        char label[560];
        SDL_snprintf(label, sizeof(label), running ? "%d %%  %s" : builder.succeeded ? "Built" : "Failed", percent, stage);
        ImGui::ProgressBar(running ? (float)percent / 100.0f : builder.succeeded ? 1.0f : 0.0f, ImVec2(-1.0f, 0.0f), label);
        ImGui::BeginChild("output", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
        ImGui::TextUnformatted(builder.output.begin(), builder.output.end());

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
bool build_game_running(void) { return false; }
int build_game_start(const char*, int) { return 0; }

#endif
