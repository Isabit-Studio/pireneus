// pireneus-build : makes a standalone game from a project (game_compiler.h). The editor's "Build Game" runs it ;
// so can scripts :
//
//     pireneus-build <project folder> [output folder]

#include <SDL3/SDL.h>
#include <stdio.h>

#include "game_compiler.h"
#include "jobs/jobs.h"

int main(int argc, char** argv)
{
    Project* project = SDL_calloc(1, sizeof(Project));

    if (argc < 2 || argc > 3)
    {
        printf("Usage: pireneus-build <project folder> [output folder]\n");
        return 2;
    }

    if (!project_open(argv[1], project))
    {
        printf("There's no project in '%s'.\n", argv[1]);
        return 1;
    }

    int compiled = game_compile(project, argc == 3 ? argv[2] : NULL);
    jobs_shutdown();
    SDL_free(project);

    return compiled ? 0 : 1;
}
