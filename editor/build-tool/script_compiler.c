#include "script_compiler.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#define MAX_ARGUMENTS 24
#define PATH_SIZE (PROJECT_PATH_SIZE + 256)

// What a build folder was last configured with : it has to be again for anything else.
#define STAMP_FILE_NAME "configured.txt"

static int run(const char* const* arguments)
{
    fflush(stdout); // its output comes after ours
    SDL_Process* process = SDL_CreateProcess(arguments, false);

    if (!process)
    {
        printf("Error: could not start '%s' : %s\nCompiling scripts needs CMake, and a C compiler.\n", arguments[0], SDL_GetError());
        return 0;
    }

    int exit_code = 1;
    SDL_WaitProcess(process, true, &exit_code);
    SDL_DestroyProcess(process);
    return exit_code == 0;
}

static const char* find_cmake(void)
{
    const char* wanted = SDL_getenv("PIRENEUS_CMAKE");

    if (wanted && wanted[0])
    {
        return wanted;
    }

    return SDL_GetPathInfo(PIRENEUS_CMAKE_COMMAND, NULL) ? PIRENEUS_CMAKE_COMMAND : "cmake";
}

// The one the engine was built with, if it can be used here. "" : CMake's own choice.
static const char* find_generator(void)
{
    const char* wanted = SDL_getenv("PIRENEUS_SCRIPTS_GENERATOR");

    if (wanted && wanted[0])
    {
        return wanted;
    }

    if (SDL_strncmp(PIRENEUS_CMAKE_GENERATOR, "Visual Studio", 13) == 0 || SDL_strcmp(PIRENEUS_CMAKE_GENERATOR, "Xcode") == 0)
    {
        return PIRENEUS_CMAKE_GENERATOR;
    }

#ifdef _MSC_VER
    // Others need Microsoft's compiler to be set up, as it is in its own command prompt only. Visual Studio's generator,
    // which is CMake's choice then, finds it anywhere.
    if (!SDL_getenv("VCINSTALLDIR") || !SDL_getenv("INCLUDE"))
    {
        return "";
    }
#endif

    return SDL_GetPathInfo(PIRENEUS_CMAKE_MAKE_PROGRAM, NULL) ? PIRENEUS_CMAKE_GENERATOR : "";
}

static int configure(const char* cmake, const Project* project, ScriptLink link, const char* folder)
{
    char sdk[1024];
    char source[PATH_SIZE + 32];
    char build_type[64];
    char make_program[1024];
    char c_compiler[1024];
    char cxx_compiler[1024];
    const char* generator = find_generator();
    const char* arguments[MAX_ARGUMENTS];
    int count = 0;

    script_sdk_folder(sdk, sizeof(sdk));
    SDL_snprintf(source, sizeof(source), "-DPIRENEUS_SCRIPTS=%s" SCRIPT_FOLDER, project->root);
    SDL_snprintf(build_type, sizeof(build_type), "-DCMAKE_BUILD_TYPE=%s", PIRENEUS_CONFIGURATION);
    SDL_snprintf(make_program, sizeof(make_program), "-DCMAKE_MAKE_PROGRAM=%s", PIRENEUS_CMAKE_MAKE_PROGRAM);
    SDL_snprintf(c_compiler, sizeof(c_compiler), "-DCMAKE_C_COMPILER=%s", PIRENEUS_C_COMPILER);
    SDL_snprintf(cxx_compiler, sizeof(cxx_compiler), "-DCMAKE_CXX_COMPILER=%s", PIRENEUS_CXX_COMPILER);

    arguments[count++] = cmake;
    arguments[count++] = "-S";
    arguments[count++] = sdk;
    arguments[count++] = "-B";
    arguments[count++] = folder;
    arguments[count++] = source;
    arguments[count++] = link == SCRIPT_LINK_STATIC ? "-DPIRENEUS_SCRIPTS_LINK=static" : "-DPIRENEUS_SCRIPTS_LINK=dynamic";
    arguments[count++] = build_type;

    if (generator[0])
    {
        arguments[count++] = "-G";
        arguments[count++] = generator;
    }

    // The engine's own compiler, for what they share to be the same. Visual Studio picks it by itself.
    if (generator[0] && SDL_strcmp(generator, PIRENEUS_CMAKE_GENERATOR) == 0 && SDL_strncmp(generator, "Visual Studio", 13) != 0)
    {
        arguments[count++] = make_program;
        arguments[count++] = c_compiler;
        arguments[count++] = cxx_compiler;
    }

    // Already done ?
    char stamp_path[PATH_SIZE + 32];
    char stamp[8192] = "";
    SDL_snprintf(stamp_path, sizeof(stamp_path), "%s" STAMP_FILE_NAME, folder);

    for (int i = 0; i < count; i++)
    {
        SDL_strlcat(stamp, arguments[i], sizeof(stamp));
        SDL_strlcat(stamp, "\n", sizeof(stamp));
    }

    char* previous = SDL_LoadFile(stamp_path, NULL);
    int same = previous && SDL_strcmp(previous, stamp) == 0;
    SDL_free(previous);

    if (same)
    {
        return 1;
    }

    printf("Preparing to compile the scripts, once for all...\n");
    SDL_RemovePath(stamp_path);
    arguments[count++] = "--fresh";
    arguments[count] = NULL;
    return run(arguments) && SDL_SaveFile(stamp_path, stamp, SDL_strlen(stamp));
}

// Nothing in there is worth keeping under version control.
static void create_folder(const Project* project, const char* folder)
{
    char path[PATH_SIZE];
    SDL_CreateDirectory(folder);
    SDL_snprintf(path, sizeof(path), "%s" SCRIPT_BUILD_FOLDER "/.gitignore", project->root);

    if (!SDL_GetPathInfo(path, NULL))
    {
        SDL_SaveFile(path, "*\n", 2);
    }
}

int scripts_compile(const Project* project, ScriptLink link, char* out_path, size_t size)
{
    char folder[PATH_SIZE];
    char config[1024];
    script_sdk_folder(config, sizeof(config));
    SDL_strlcat(config, "sdk_config.cmake", sizeof(config));

    if (!SDL_GetPathInfo(config, NULL))
    {
        printf("Error: what scripts are compiled with isn't there : '%s'.\n", config);
        return 0;
    }

    script_project_build_folder(project, link, folder, sizeof(folder));
    script_project_output(project, link, out_path, size);
    create_folder(project, folder);

    // Its messages in English : in others, they come in the console's encoding, whatever that is.
    SDL_setenv_unsafe("VSLANG", "1033", 0);

    const char* cmake = find_cmake();
    const char* arguments[] = { cmake, "--build", folder, "--config", PIRENEUS_CONFIGURATION, "--parallel", NULL };

    if (!configure(cmake, project, link, folder) || !run(arguments))
    {
        printf("Error: the scripts couldn't be compiled.\n");
        return 0;
    }

    if (!SDL_GetPathInfo(out_path, NULL))
    {
        printf("Error: compiling the scripts didn't make '%s'.\n", out_path);
        return 0;
    }

    return 1;
}
