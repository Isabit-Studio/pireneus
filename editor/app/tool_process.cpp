// Running pireneus-build (editor/build-tool/), a program of its own, so that the editor stays usable meanwhile : for the
// "Build Game" panel, and to compile the project's scripts.

#include "editor.h"

#ifdef _WIN32
#define EXECUTABLE_EXTENSION ".exe"
#else
#define EXECUTABLE_EXTENSION ""
#endif

#define MAX_ARGUMENTS 16

void tool_project_folder(char* out, size_t size)
{
    // One ending with a backslash would escape the quote that follows it in the command line.
    SDL_snprintf(out, size, "%s", editor_project.root);

    for (size_t length = SDL_strlen(out); length > 1 && (out[length - 1] == '\\' || out[length - 1] == '/'); length--)
    {
        out[length - 1] = '\0';
    }
}

bool tool_start(ToolProcess* tool, const char* const* arguments)
{
    char program[1024];
    const char* base_path = SDL_GetBasePath();
    const char* all[MAX_ARGUMENTS] = { program };
    SDL_snprintf(program, sizeof(program), "%spireneus-build" EXECUTABLE_EXTENSION, base_path ? base_path : "");

    for (int i = 0; arguments[i] && i + 2 < MAX_ARGUMENTS; i++)
    {
        all[i + 1] = arguments[i];
    }

    SDL_PropertiesID properties = SDL_CreateProperties();
    SDL_SetPointerProperty(properties, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)all);
    SDL_SetNumberProperty(properties, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
    SDL_SetBooleanProperty(properties, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
    tool->process = SDL_CreateProcessWithProperties(properties);
    SDL_DestroyProperties(properties);

    tool->output.clear();
    tool->line_length = 0;
    tool->succeeded = false;

    if (!tool->process)
    {
        tool->output.appendf("Could not start '%s' : %s\n", program, SDL_GetError());
        return false;
    }

    return true;
}

bool tool_update(ToolProcess* tool, void (*read_line)(const char* line))
{
    if (!tool->process)
    {
        return false;
    }

    char bytes[4096];
    int exit_code = 0;
    bool exited = SDL_WaitProcess(tool->process, false, &exit_code); // before reading : nothing comes after it
    SDL_IOStream* stream = SDL_GetProcessOutput(tool->process);
    size_t count;

    while (stream && (count = SDL_ReadIO(stream, bytes, sizeof(bytes))) > 0)
    {
        for (size_t i = 0; i < count; i++)
        {
            if (bytes[i] == '\n' || tool->line_length == (int)sizeof(tool->line) - 1)
            {
                tool->line[tool->line_length] = '\0';
                tool->line_length = 0;
                tool->output.appendf("%s\n", tool->line);

                if (read_line)
                {
                    read_line(tool->line);
                }
            }
            else if (bytes[i] != '\r')
            {
                tool->line[tool->line_length++] = bytes[i];
            }
        }
    }

    if (!exited)
    {
        return false;
    }

    SDL_DestroyProcess(tool->process);
    tool->process = NULL;
    tool->succeeded = exit_code == 0;
    return true;
}

void tool_stop(ToolProcess* tool)
{
    if (tool->process)
    {
        SDL_KillProcess(tool->process, true);
        SDL_WaitProcess(tool->process, true, NULL);
        SDL_DestroyProcess(tool->process);
        tool->process = NULL;
    }

    tool->output.clear();
}

void editor_open_in_system(const char* path)
{
    char url[PROJECT_PATH_SIZE * 2 + 16];
    SDL_snprintf(url, sizeof(url), path[0] == '/' ? "file://%s" : "file:///%s", path);

    for (char* c = url; *c; c++)
    {
        *c = *c == '\\' ? '/' : *c;
    }

    SDL_OpenURL(url);
}
