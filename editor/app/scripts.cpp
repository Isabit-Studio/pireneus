// The project's scripts, in the editor : compiled by pireneus-build whenever their sources change, and loaded from the
// library that makes. Also the "Scripts" menu, with the commands that the scripts add to it, and the "Scripts" panel :
// what the compiler says, and what scripts do (engine->game.log()).

#include "editor.h"

#include "script/script_project.h"
#include "script/script_registry.h"

#define CHECK_INTERVAL 500 // ms between two looks at the sources
#define MAX_LOG_SIZE (256 * 1024)

static ToolProcess compiler;
static bool compiled;            // at least once, whether it worked or not
static uint64_t compiled_stamp;  // the sources as they were then
static uint64_t seen_stamp;      // and the last time they were looked at
static Uint64 next_check;
static bool load_wanted;         // there's a new library
static bool play_wanted;         // once it's loaded
static char loaded_path[1024];   // the copy that's loaded ; "" : none
static ImGuiTextBuffer log_text;
static bool log_scrolls;
static bool shows_errors;        // the compiler's : its tab is brought to the front
static bool new_wanted;          // to open the window for it

static void log_line(const char* line)
{
    if (log_text.size() > MAX_LOG_SIZE)
    {
        log_text.clear();
    }

    log_text.appendf("%s\n", line);
    log_scrolls = true;
}

// The library is loaded from a copy of it : the compiler couldn't write over one that's in use.
static void loaded_folder(char* out, size_t size)
{
    script_project_build_folder(&editor_project, SCRIPT_LINK_DYNAMIC, out, size);
    SDL_strlcat(out, "loaded", size);
}

static void unload_library(void)
{
    scripts_close();

    if (loaded_path[0])
    {
        SDL_RemovePath(loaded_path);
        loaded_path[0] = '\0';
    }
}

static bool load_library(void)
{
    char source[1024];
    script_project_output(&editor_project, SCRIPT_LINK_DYNAMIC, source, sizeof(source));
    unload_library();

    if (!SDL_GetPathInfo(source, NULL))
    {
        return false;
    }

    // A name of its own each time : another editor may have this project open.
    loaded_folder(loaded_path, sizeof(loaded_path));
    SDL_CreateDirectory(loaded_path);
    size_t length = SDL_strlen(loaded_path);
    SDL_snprintf(loaded_path + length, sizeof(loaded_path) - length, "/%llx-" SCRIPT_LIBRARY_FILE_NAME, (unsigned long long)SDL_GetPerformanceCounter());

    if (!SDL_CopyFile(source, loaded_path) || !scripts_open(loaded_path))
    {
        unload_library();
        return false;
    }

    return true;
}

static SDL_EnumerationResult SDLCALL remove_copy(void* user_data, const char* directory, const char* name)
{
    (void)user_data;
    char path[1024];
    SDL_snprintf(path, sizeof(path), "%s%s", directory, name);
    SDL_RemovePath(path); // it fails for those another editor has loaded
    return SDL_ENUM_CONTINUE;
}

bool scripts_compiling(void)
{
    return compiler.process != NULL;
}

bool editor_script_link_combo(void)
{
    static const char* const links[] = { "Dynamic library", "Static : in the program" };
    bool changed = ImGui::Combo("Scripts", &editor_project.build.script_link, links, 2);
    ImGui::SetItemTooltip("Dynamic : in a library next to the game. The engine's program stays the same for every game, and the\n"
        "scripts alone can be updated.\n"
        "Static : linked with the engine into the game's own program, a single file. Slower to build.\n"
        "The scripts are the same for both. The editor always loads them from a library");
    return changed;
}

#ifndef PIRENEUS_UWP // a sandboxed app can't start a compiler, nor load what it makes

static void show_errors(void)
{
    *editor_panel_open(editor_draw_scripts_panel) = true;
    ImGui::SetWindowFocus("Scripts");
    shows_errors = true;
    editor_set_status("The scripts couldn't be compiled : see the Scripts panel.");
}

static void compile(uint64_t stamp)
{
    if (compiler.process || build_game_running())
    {
        return; // the next check will
    }

    char project[PROJECT_PATH_SIZE];
    tool_project_folder(project, sizeof(project));
    const char* arguments[] = { "--scripts", project, NULL };
    compiled = true;
    compiled_stamp = stamp;
    load_wanted = false;
    tool_start(&compiler, arguments);
}

void scripts_open_project(void)
{
    ScriptHost host;
    SDL_zero(host);
    host.in_editor = 1;
    host.log = log_line;
    host.start_build = build_game_start;
    scripts_set_host(&host);

    compiled = false;
    seen_stamp = script_project_stamp(&editor_project);
    next_check = 0;

    char folder[1024];
    loaded_folder(folder, sizeof(folder));

    if (SDL_GetPathInfo(folder, NULL))
    {
        SDL_EnumerateDirectory(folder, remove_copy, NULL);
    }

    // What was compiled last time, until it's checked : scenes are shown with their scripts right away.
    if (seen_stamp)
    {
        load_library();
    }
}

void scripts_close_project(void)
{
    tool_stop(&compiler);
    unload_library();
    log_text.clear();
    load_wanted = play_wanted = new_wanted = false;
}

void scripts_update(void)
{
    if (tool_update(&compiler, NULL))
    {
        load_wanted = compiler.succeeded;

        if (!compiler.succeeded)
        {
            play_wanted = false;
            show_errors();
        }
    }

    // While the scene is played, its scripts stay the ones it started with.
    if (load_wanted && !editor_is_playing())
    {
        load_wanted = false;
        editor_set_status(load_library() ? "The scripts are ready." : "The scripts couldn't be loaded.");

        if (play_wanted)
        {
            play_wanted = false;
            editor_play();
        }
    }

    if (SDL_GetTicks() < next_check || compiler.process)
    {
        return;
    }

    // Once a change is over : the same twice in a row.
    next_check = SDL_GetTicks() + CHECK_INTERVAL;
    uint64_t stamp = script_project_stamp(&editor_project);
    bool settled = stamp == seen_stamp;
    seen_stamp = stamp;

    if (!settled || (compiled && stamp == compiled_stamp))
    {
        return;
    }

    if (stamp && script_project_exists(&editor_project))
    {
        compile(stamp);
    }
    else if (!editor_is_playing())
    {
        unload_library();
    }
}

bool scripts_ready_to_play(void)
{
    uint64_t stamp = script_project_stamp(&editor_project);

    if (!script_project_exists(&editor_project))
    {
        return true;
    }

    if (compiler.process || load_wanted || !compiled || stamp != compiled_stamp)
    {
        play_wanted = true;
        editor_set_status("Compiling the scripts...");
        compile(stamp);
        return false;
    }

    if (!compiler.succeeded)
    {
        show_errors();
        return false;
    }

    // Again, each time : their global variables are as they were at first, like in a game that starts.
    return loaded_path[0] ? scripts_open(loaded_path) != 0 : load_library();
}

static void open_folder(void)
{
    char path[PROJECT_PATH_SIZE + 32];
    SDL_snprintf(path, sizeof(path), "%s" SCRIPT_FOLDER, editor_project.root);
    SDL_CreateDirectory(path);
    editor_open_in_system(path);
}

void scripts_open_new(void)
{
    new_wanted = true;
}

static void draw_new_script(void)
{
    static int chosen;
    static char name[SCENE_SCRIPT_NAME_SIZE];
    static char error[1100];

    if (new_wanted)
    {
        new_wanted = false;
        chosen = 0;
        error[0] = '\0';
        SDL_snprintf(name, sizeof(name), "%s", script_templates[0].name);
        ImGui::OpenPopup("New Script");
    }

    ImGui::SetNextWindowSize(ImVec2(420, 0));

    if (!ImGui::BeginPopupModal("New Script", NULL, ImGuiWindowFlags_NoResize))
    {
        return;
    }

    for (int i = 0; i < script_template_count; i++)
    {
        if (ImGui::RadioButton(script_templates[i].label, chosen == i))
        {
            chosen = i;
            SDL_snprintf(name, sizeof(name), "%s", script_templates[i].name ? script_templates[i].name : "");
        }

        ImGui::Indent();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("%s", script_templates[i].help);
        ImGui::PopStyleColor();
        ImGui::Unindent();
    }

    ImGui::BeginDisabled(script_templates[chosen].name == NULL); // it's a copy, with its own
    ImGui::InputText("Name", name, sizeof(name));
    ImGui::EndDisabled();

    if (error[0])
    {
        ImGui::TextWrapped("%s", error);
    }

    if (ImGui::Button("Create"))
    {
        char path[1024];

        if (script_project_create(&editor_project, chosen, name, path, sizeof(path)))
        {
            editor_open_in_system(path);
            editor_set_status("Created '%s'.", path);
            ImGui::CloseCurrentPopup();
        }
        else
        {
            SDL_snprintf(error, sizeof(error), "It couldn't be created : a name takes letters, and no other script can have it ('%s').", path);
        }
    }

    ImGui::SameLine();

    if (ImGui::Button("Cancel"))
    {
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndPopup();
}

void scripts_draw_menu(void)
{
    if (ImGui::MenuItem(ICON_PLUS "  New Script..."))
    {
        scripts_open_new();
    }

    if (ImGui::MenuItem(ICON_REFRESH "  Compile", NULL, false, !compiler.process && script_project_exists(&editor_project)))
    {
        compile(script_project_stamp(&editor_project));
    }

    ImGui::SetItemTooltip("They are by themselves, whenever they change");

    if (ImGui::MenuItem(ICON_FOLDER_OPEN "  Open Folder"))
    {
        open_folder();
    }

    // Those of the project : PIRENEUS_COMMAND().
    const ScriptLibrary* library = scripts_library();

    for (int i = 0; library && library->commands[i]; i++)
    {
        if (i == 0)
        {
            ImGui::Separator();
        }

        if (library->commands[i]->label && ImGui::MenuItem(library->commands[i]->label) && library->commands[i]->run)
        {
            library->commands[i]->run();
        }
    }

    ImGui::Separator();
    ImGui::MenuItem("Scripts Panel", NULL, editor_panel_open(editor_draw_scripts_panel));
}

// The file a line of the compiler's is about : "C:/.../spinner.c(12): error..." or "/.../spinner.c:12:4: error: ...".
static bool find_file(const char* line, char* out, size_t size)
{
    const char* start = line;

    while (*start == ' ')
    {
        start++;
    }

    const char* end = SDL_strpbrk(start + (start[0] && start[1] == ':' ? 2 : 0), "(:");

    if (!end || end == start)
    {
        return false;
    }

    SDL_snprintf(out, size, "%.*s", (int)(end - start), start);
    return SDL_strrchr(out, '.') != NULL;
}

static void draw_compiler_output(bool show_first_error)
{
    const ImGuiTextBuffer* text = &compiler.output;
    ImGui::BeginChild("compiler", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar);
    int number = 0;

    for (const char* line = text->begin(); line < text->end(); number++)
    {
        const char* end = SDL_strchr(line, '\n');
        char copy[1024];
        SDL_snprintf(copy, sizeof(copy), "%.*s", (int)((end ? end : text->end()) - line), line);
        bool is_error = SDL_strcasestr(copy, "error") != NULL;
        bool is_warning = !is_error && SDL_strcasestr(copy, "warning") != NULL;

        if (is_error || is_warning)
        {
            char file[1024];
            ImGui::PushID(number);
            ImGui::PushStyleColor(ImGuiCol_Text, is_error ? ImVec4(1.0f, 0.45f, 0.4f, 1.0f) : ImVec4(1.0f, 0.8f, 0.4f, 1.0f));

            if (ImGui::Selectable(copy) && find_file(copy, file, sizeof(file)))
            {
                editor_open_in_system(file);
            }

            ImGui::PopStyleColor();
            ImGui::SetItemTooltip("Opens the file");

            if (is_error && show_first_error)
            {
                show_first_error = false;
                ImGui::SetScrollHereY();
            }

            ImGui::PopID();
        }
        else
        {
            ImGui::TextUnformatted(copy);
        }

        line = end ? end + 1 : text->end();
    }

    ImGui::EndChild();
}

static void draw_classes(void)
{
    if (!ImGui::BeginTable("classes", 3, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollY))
    {
        return;
    }

    ImGui::TableSetupColumn("Script");
    ImGui::TableSetupColumn("From");
    ImGui::TableSetupColumn("What it does", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableHeadersRow();

    for (int i = 0; i < script_class_count(); i++)
    {
        const ScriptClass* type = script_class(i);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(type->name);
        ImGui::TableNextColumn();
        ImGui::TextDisabled(script_is_from_project(type) ? "the project" : "the engine");
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(type->help ? type->help : "");
    }

    ImGui::EndTable();
}

void editor_draw_scripts_panel(bool* open)
{
    ImGui::SetNextWindowSize(ImVec2(640, 320), ImGuiCond_FirstUseEver);

    if (!ImGui::Begin("Scripts", open))
    {
        ImGui::End();
        return;
    }

    bool exists = seen_stamp != 0;

    if (ImGui::Button(ICON_PLUS " New Script..."))
    {
        scripts_open_new();
    }

    ImGui::SameLine();
    ImGui::BeginDisabled(!exists || compiler.process);

    if (ImGui::Button(ICON_REFRESH " Compile"))
    {
        compile(script_project_stamp(&editor_project));
    }

    ImGui::EndDisabled();
    ImGui::SameLine();

    if (ImGui::Button(ICON_FOLDER_OPEN " Folder"))
    {
        open_folder();
    }

    ImGui::SameLine();
    ImGui::TextUnformatted(!exists ? "The project has no script yet." : compiler.process ? "Compiling..." : !compiled ? "" :
        !compiler.succeeded ? "They don't compile." : load_wanted ? "Ready, for the next time the scene is played." : "Ready.");

    if (ImGui::BeginTabBar("tabs"))
    {
        if (ImGui::BeginTabItem("Log"))
        {
            ImGui::BeginChild("log", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar);

            if (log_text.empty())
            {
                ImGui::TextDisabled("What scripts say with engine->game.log() comes here.");
            }

            ImGui::TextUnformatted(log_text.begin(), log_text.end());

            if (ImGui::BeginPopupContextWindow())
            {
                if (ImGui::MenuItem("Clear"))
                {
                    log_text.clear();
                }

                ImGui::EndPopup();
            }

            if (log_scrolls)
            {
                ImGui::SetScrollHereY(1.0f);
                log_scrolls = false;
            }

            ImGui::EndChild();
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem("Compiler", NULL, shows_errors ? ImGuiTabItemFlags_SetSelected : 0))
        {
            draw_compiler_output(shows_errors);
            shows_errors = false;
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem("Classes"))
        {
            draw_classes();
            ImGui::EndTabItem();
        }

        ImGui::EndTabBar();
    }

    ImGui::End();
}

void scripts_draw_windows(void)
{
    draw_new_script();
}

#else

void scripts_open_project(void)
{
    ScriptHost host;
    SDL_zero(host);
    host.in_editor = 1;
    host.log = log_line;
    scripts_set_host(&host);
}

void scripts_close_project(void) { log_text.clear(); }
void scripts_update(void) {}
bool scripts_ready_to_play(void) { return true; }
void scripts_open_new(void) {}
void scripts_draw_windows(void) {}
void scripts_draw_menu(void) { ImGui::TextDisabled("Scripts can't be compiled here : see docs/Scripting.md."); }

void editor_draw_scripts_panel(bool* open)
{
    if (ImGui::Begin("Scripts", open))
    {
        ImGui::TextUnformatted(log_text.begin(), log_text.end());
    }

    ImGui::End();
}

#endif
