// pireneus-build : makes a standalone game from a project (game_compiler.h), or only compiles its scripts
// (script_compiler.h). The editor runs it for both ; so can anything else :
//
//     pireneus-build <project folder> [output folder] [--link dynamic|static]
//     pireneus-build --scripts <project folder>

#include <SDL3/SDL.h>
#include <stdio.h>

#include "game_compiler.h"
#include "jobs/jobs.h"
#include "script_compiler.h"

static int usage(void)
{
    printf("Usage: pireneus-build <project folder> [output folder] [--link dynamic|static]\n"
        "       pireneus-build --scripts <project folder>\n");
    return 2;
}

int main(int argc, char** argv)
{
    const char* folder = NULL;
    const char* output = NULL;
    int only_scripts = 0;
    int link = -1;

    for (int i = 1; i < argc; i++)
    {
        if (SDL_strcmp(argv[i], "--scripts") == 0)
        {
            only_scripts = 1;
        }
        else if (SDL_strcmp(argv[i], "--link") == 0 && i + 1 < argc)
        {
            i++;
            link = SDL_strcmp(argv[i], "static") == 0 ? SCRIPT_LINK_STATIC : SDL_strcmp(argv[i], "dynamic") == 0 ? SCRIPT_LINK_DYNAMIC : -2;
        }
        else if (!folder)
        {
            folder = argv[i];
        }
        else if (!output)
        {
            output = argv[i];
        }
        else
        {
            return usage();
        }
    }

    if (!folder || link == -2 || (only_scripts && output))
    {
        return usage();
    }

    Project* project = SDL_calloc(1, sizeof(Project));

    if (!project_open(folder, project))
    {
        printf("There's no project in '%s'.\n", folder);
        return 1;
    }

    int succeeded = 0;

    if (only_scripts)
    {
        char path[1024];
        succeeded = !script_project_exists(project) || scripts_compile(project, SCRIPT_LINK_DYNAMIC, path, sizeof(path));
    }
    else
    {
        succeeded = game_compile(project, output, link);
        jobs_shutdown();
    }

    SDL_free(project);

    return succeeded ? 0 : 1;
}
