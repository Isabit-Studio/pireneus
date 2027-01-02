#include "script/script_project.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#include "script/script_registry.h"

#ifdef _WIN32
#define PROGRAM_FILE_NAME "game.exe"
#else
#define PROGRAM_FILE_NAME "game"
#endif

// --- Sources ------------------------------------------------------------------------------------------

typedef struct
{
    int source_count;
    uint64_t stamp;
} Scan;

static int has_extension(const char* name, const char* const* extensions, int count)
{
    const char* extension = SDL_strrchr(name, '.');

    for (int i = 0; extension && i < count; i++)
    {
        if (SDL_strcasecmp(extension, extensions[i]) == 0)
        {
            return 1;
        }
    }

    return 0;
}

static uint64_t hash(uint64_t value, const void* data, size_t size)
{
    for (size_t i = 0; i < size; i++)
    {
        value = (value ^ ((const uint8_t*)data)[i]) * 1099511628211ull;
    }

    return value;
}

static SDL_EnumerationResult SDLCALL scan_file(void* user_data, const char* directory, const char* name)
{
    static const char* const sources[] = { ".c", ".cpp", ".cc", ".cxx" };
    static const char* const others[] = { ".h", ".hpp", ".inl", ".cmake" };
    Scan* scan = user_data;
    char path[1024];
    SDL_PathInfo info;
    SDL_snprintf(path, sizeof(path), "%s%s", directory, name);

    if (name[0] == '.' || !SDL_GetPathInfo(path, &info))
    {
        return SDL_ENUM_CONTINUE;
    }

    if (info.type == SDL_PATHTYPE_DIRECTORY)
    {
        SDL_EnumerateDirectory(path, scan_file, scan);
        return SDL_ENUM_CONTINUE;
    }

    int is_source = has_extension(name, sources, SDL_arraysize(sources));

    if (is_source || has_extension(name, others, SDL_arraysize(others)))
    {
        // Added up : files don't come in any particular order.
        uint64_t file = hash(14695981039346656037ull, path, SDL_strlen(path));
        file = hash(file, &info.modify_time, sizeof(info.modify_time));
        scan->stamp += hash(file, &info.size, sizeof(info.size));
        scan->source_count += is_source;
    }

    return SDL_ENUM_CONTINUE;
}

static Scan scan_sources(const Project* project)
{
    Scan scan = { 0, 0 };
    char folder[PROJECT_PATH_SIZE + 32];
    SDL_snprintf(folder, sizeof(folder), "%s" SCRIPT_FOLDER, project->root);

    if (SDL_GetPathInfo(folder, NULL))
    {
        SDL_EnumerateDirectory(folder, scan_file, &scan);
    }

    return scan;
}

int script_project_exists(const Project* project)
{
    return scan_sources(project).source_count > 0;
}

uint64_t script_project_stamp(const Project* project)
{
    return scan_sources(project).stamp;
}

// --- Where they're compiled ---------------------------------------------------------------------------

void script_project_build_folder(const Project* project, ScriptLink link, char* out, size_t size)
{
    SDL_snprintf(out, size, "%s" SCRIPT_BUILD_FOLDER "/%s-%s/", project->root, link == SCRIPT_LINK_STATIC ? "static" : "dynamic", PIRENEUS_CONFIGURATION);
}

void script_project_output(const Project* project, ScriptLink link, char* out, size_t size)
{
    char folder[PROJECT_PATH_SIZE + 64];
    script_project_build_folder(project, link, folder, sizeof(folder));
    SDL_snprintf(out, size, "%sout/%s", folder, link == SCRIPT_LINK_STATIC ? PROGRAM_FILE_NAME : SCRIPT_LIBRARY_FILE_NAME);
}

void script_sdk_folder(char* out, size_t size)
{
    const char* base_path = SDL_GetBasePath();
    SDL_snprintf(out, size, "%ssdk/", base_path ? base_path : "");

    for (char* c = out; *c; c++)
    {
        *c = *c == '\\' ? '/' : *c;
    }
}

// --- New ones -----------------------------------------------------------------------------------------

const ScriptTemplate script_templates[] = {
    { "Script", "What an object does : every callback, and a property, to start from", "script.c", "My Script" },
    { "Character Controller", "The engine's own, to change as you like : in the project, it takes its place", "character_controller.c", NULL },
    { "Build Script", "Changes how the standalone game is made, and adds commands to the Scripts menu", "build_script.c", "Build" }
};

const int script_template_count = SDL_arraysize(script_templates);

// "My Script" : MyScript in the sources, my_script.c as a file.
static void make_identifier(const char* name, char* out, size_t size)
{
    size_t length = 0;
    int starts_word = 1;

    for (const char* c = name; *c && length + 2 < size; c++)
    {
        int is_digit = *c >= '0' && *c <= '9';

        if (!SDL_isalpha((unsigned char)*c) && !is_digit)
        {
            starts_word = 1;
            continue;
        }

        if (is_digit && length == 0)
        {
            out[length++] = '_';
        }

        out[length++] = (char)(starts_word ? SDL_toupper((unsigned char)*c) : *c);
        starts_word = 0;
    }

    out[length] = '\0';
}

static void make_file_name(const char* identifier, char* out, size_t size)
{
    size_t length = 0;

    for (const char* c = identifier; *c && length + 3 < size; c++)
    {
        if (SDL_isupper((unsigned char)*c) && c != identifier && !SDL_isupper((unsigned char)c[-1]))
        {
            out[length++] = '_';
        }

        out[length++] = (char)SDL_tolower((unsigned char)*c);
    }

    out[length] = '\0';
}

// Every `from` in `text`, replaced. Takes `text`.
static char* replace(char* text, const char* from, const char* to)
{
    size_t from_length = SDL_strlen(from);
    size_t to_length = SDL_strlen(to);
    size_t count = 0;

    for (const char* c = text; (c = SDL_strstr(c, from)) != NULL; c += from_length)
    {
        count++;
    }

    char* result = SDL_malloc(SDL_strlen(text) + count * to_length + 1);
    char* out = result;
    const char* rest = text;

    for (const char* c; (c = SDL_strstr(rest, from)) != NULL; rest = c + from_length)
    {
        SDL_memcpy(out, rest, (size_t)(c - rest));
        out += c - rest;
        SDL_memcpy(out, to, to_length);
        out += to_length;
    }

    SDL_memcpy(out, rest, SDL_strlen(rest) + 1);
    SDL_free(text);
    return result;
}

int script_project_create(const Project* project, int template_index, const char* name, char* out_path, size_t size)
{
    const ScriptTemplate* source = &script_templates[template_index];
    char identifier[SCENE_SCRIPT_NAME_SIZE] = "";
    char file[SCENE_SCRIPT_NAME_SIZE * 2];
    char path[1024];

    if (source->name)
    {
        make_identifier(name, identifier, sizeof(identifier));
        make_file_name(identifier, file, sizeof(file));

        if (!identifier[0] || SDL_strpbrk(name, "\"\\"))
        {
            printf("'%s' can't be the name of a script : it takes letters.\n", name);
            return 0;
        }
    }
    else
    {
        SDL_snprintf(file, sizeof(file), "%.*s", (int)(SDL_strlen(source->file) - 2), source->file);
    }

    SDL_snprintf(out_path, size, "%s" SCRIPT_FOLDER, project->root);
    SDL_CreateDirectory(out_path);
    SDL_snprintf(out_path, size, "%s" SCRIPT_FOLDER "/%s.c", project->root, file);

    if (SDL_GetPathInfo(out_path, NULL))
    {
        printf("There's already a script in '%s'.\n", out_path);
        return 0;
    }

    script_sdk_folder(path, sizeof(path));
    SDL_strlcat(path, "templates/", sizeof(path));
    SDL_strlcat(path, source->file, sizeof(path));
    char* text = SDL_LoadFile(path, NULL);

    if (!text)
    {
        printf("Could not read the template '%s' : %s\n", path, SDL_GetError());
        return 0;
    }

    if (source->name)
    {
        text = replace(text, "SCRIPT_TITLE", name);
        text = replace(text, "SCRIPT_IDENTIFIER", identifier);
    }

    int saved = SDL_SaveFile(out_path, text, SDL_strlen(text));
    SDL_free(text);

    if (!saved)
    {
        printf("Could not write '%s' : %s\n", out_path, SDL_GetError());
    }

    return saved;
}

AssetType script_asset_type(int script_asset)
{
    switch (script_asset)
    {
    case SCRIPT_ASSET_MODEL: return ASSET_MODEL;
    case SCRIPT_ASSET_SPRITE: return ASSET_SPRITE;
    case SCRIPT_ASSET_TEXTURE: return ASSET_TEXTURE;
    case SCRIPT_ASSET_AUDIO: return ASSET_AUDIO;
    case SCRIPT_ASSET_MATERIAL: return ASSET_MATERIAL;
    case SCRIPT_ASSET_SCENE: return ASSET_SCENE;
    case SCRIPT_ASSET_TILEMAP: return ASSET_TILEMAP;
    case SCRIPT_ASSET_SKYBOX: return ASSET_SKYBOX;
    case SCRIPT_ASSET_TERRAIN: return ASSET_TERRAIN;
    default: return ASSET_OTHER;
    }
}
