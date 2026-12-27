#include "script/script_registry.h"

#include <SDL3/SDL.h>
#include <stdio.h>

extern const ScriptClass pireneus_script_CharacterController;

static const ScriptClass* const builtin_classes[] = {
    &pireneus_script_CharacterController
};

#define BUILTIN_COUNT ((int)(sizeof(builtin_classes) / sizeof(builtin_classes[0])))

static SDL_SharedObject* object;
static const ScriptLibrary* library;
static ScriptHost host;

// --- Classes ------------------------------------------------------------------------------------------

void scripts_close(void)
{
    library = NULL;

    if (object)
    {
        SDL_UnloadObject(object);
        object = NULL;
    }
}

int scripts_open_linked(ScriptLibraryMain library_main)
{
    const ScriptLibrary* opened = library_main(engine);

    if (!opened || opened->version != PIRENEUS_SCRIPT_VERSION || opened->layout != PIRENEUS_SCRIPT_LAYOUT)
    {
        printf("The scripts were made for another version of the engine : compile them again.\n");
        return 0;
    }

    library = opened;
    return 1;
}

int scripts_open(const char* path)
{
    scripts_close();
    object = SDL_LoadObject(path);

    if (!object)
    {
        printf("Could not open the scripts '%s' : %s\n", path, SDL_GetError());
        return 0;
    }

    ScriptLibraryMain library_main = (ScriptLibraryMain)SDL_LoadFunction(object, PIRENEUS_SCRIPT_MAIN_NAME);

    if (!library_main || !scripts_open_linked(library_main))
    {
        if (!library_main)
        {
            printf("'%s' isn't a library of scripts.\n", path);
        }

        scripts_close();
        return 0;
    }

    return 1;
}

const ScriptLibrary* scripts_library(void)
{
    return library;
}

static int library_class_count(void)
{
    int count = 0;

    while (library && library->classes[count])
    {
        count++;
    }

    return count;
}

int script_is_from_project(const ScriptClass* tested)
{
    int count = library_class_count();

    for (int i = 0; i < count; i++)
    {
        if (library->classes[i] == tested)
        {
            return 1;
        }
    }

    return 0;
}

static const ScriptClass* find_in_library(const char* name)
{
    int count = library_class_count();

    for (int i = 0; i < count; i++)
    {
        if (SDL_strcmp(library->classes[i]->name, name) == 0)
        {
            return library->classes[i];
        }
    }

    return NULL;
}

// The engine's own classes come first in the list, but for the ones the project replaces.
int script_class_count(void)
{
    int count = library_class_count();

    for (int i = 0; i < BUILTIN_COUNT; i++)
    {
        count += find_in_library(builtin_classes[i]->name) == NULL;
    }

    return count;
}

const ScriptClass* script_class(int index)
{
    for (int i = 0; i < BUILTIN_COUNT; i++)
    {
        if (!find_in_library(builtin_classes[i]->name) && index-- == 0)
        {
            return builtin_classes[i];
        }
    }

    return index >= 0 && index < library_class_count() ? library->classes[index] : NULL;
}

const ScriptClass* script_find_class(const char* name)
{
    const ScriptClass* found = find_in_library(name);

    for (int i = 0; !found && i < BUILTIN_COUNT; i++)
    {
        if (SDL_strcmp(builtin_classes[i]->name, name) == 0)
        {
            found = builtin_classes[i];
        }
    }

    return found;
}

void scripts_set_host(const ScriptHost* new_host)
{
    host = *new_host;
}

const ScriptHost* scripts_host(void)
{
    return &host;
}

// --- Values -------------------------------------------------------------------------------------------

static const struct
{
    const char* name;
    size_t offset;
} setting_values[] = {
    { "character.speed", offsetof(ProjectSettings, character_speed) },
    { "character.sprint", offsetof(ProjectSettings, character_sprint_multiplier) },
    { "character.jump_speed", offsetof(ProjectSettings, character_jump_speed) },
    { "character.acceleration", offsetof(ProjectSettings, character_acceleration) },
    { "character.air_control", offsetof(ProjectSettings, character_air_control) },
    { "character.max_slope", offsetof(ProjectSettings, character_max_slope) },
    { "character.mass", offsetof(ProjectSettings, character_mass) },
    { "physics.friction", offsetof(ProjectSettings, default_friction) },
    { "physics.restitution", offsetof(ProjectSettings, default_restitution) },
    { "audio.master", offsetof(ProjectSettings, master_volume) },
    { "audio.music", offsetof(ProjectSettings, music_volume) },
    { "audio.sound", offsetof(ProjectSettings, sound_volume) }
};

void script_default_value(const ScriptProperty* property, const ProjectSettings* settings, ScriptValue* out)
{
    SDL_zerop(out);
    SDL_memcpy(out->number, property->value, sizeof(out->number));

    // An enum's text is its choices.
    if (property->text && property->type != SCRIPT_PROPERTY_ENUM)
    {
        SDL_snprintf(out->text, sizeof(out->text), "%s", property->text);
    }

    for (size_t i = 0; property->setting && settings && i < sizeof(setting_values) / sizeof(setting_values[0]); i++)
    {
        if (SDL_strcmp(setting_values[i].name, property->setting) == 0)
        {
            out->number[0] = *(const float*)((const char*)settings + setting_values[i].offset);
        }
    }
}

int script_next_text(const SceneScript* script, int* position, char out_name[SCENE_SCRIPT_NAME_SIZE], char out_text[SCENE_SCRIPT_VALUES_SIZE])
{
    const char* line = script->values + *position;
    const char* equals = SDL_strchr(line, '=');
    const char* end = SDL_strchr(line, '\n');

    if (!equals || !end || equals > end)
    {
        return 0;
    }

    SDL_snprintf(out_name, SCENE_SCRIPT_NAME_SIZE, "%.*s", (int)(equals - line), line);
    SDL_snprintf(out_text, SCENE_SCRIPT_VALUES_SIZE, "%.*s", (int)(end - equals - 1), equals + 1);
    *position = (int)(end + 1 - script->values);
    return 1;
}

void script_reset_value(SceneScript* script, const char* name)
{
    char found[SCENE_SCRIPT_NAME_SIZE];
    char text[SCENE_SCRIPT_VALUES_SIZE];
    int start = 0;
    int end = 0;

    while (script_next_text(script, &end, found, text))
    {
        if (SDL_strcmp(found, name) == 0)
        {
            // What's after the end of the texts stays at 0 : scenes are compared, and packed, as they are.
            size_t length = SDL_strlen(script->values);
            SDL_memmove(script->values + start, script->values + end, length - (size_t)end);
            SDL_memset(script->values + length - (size_t)(end - start), 0, (size_t)(end - start));
            return;
        }

        start = end;
    }
}

int script_set_text(SceneScript* script, const char* name, const char* text)
{
    script_reset_value(script, name);

    size_t length = SDL_strlen(script->values);
    size_t needed = SDL_strlen(name) + SDL_strlen(text) + 2;

    if (length + needed >= sizeof(script->values) || SDL_strlen(name) >= SCENE_SCRIPT_NAME_SIZE)
    {
        printf("Too many values for the script '%s' : '%s' is left as it is by default.\n", script->name, name);
        return 0;
    }

    char* line = script->values + length;
    SDL_snprintf(line, sizeof(script->values) - length, "%s=%s", name, text);

    // A value is a line.
    for (char* c = line; *c; c++)
    {
        if (*c == '\n' || *c == '\r')
        {
            *c = ' ';
        }
    }

    script->values[length + needed - 1] = '\n';
    return 1;
}

static int is_text(const ScriptProperty* property)
{
    return property->type == SCRIPT_PROPERTY_STRING || property->type == SCRIPT_PROPERTY_ASSET ||
        property->type == SCRIPT_PROPERTY_CLIP || property->type == SCRIPT_PROPERTY_OBJECT;
}

static int number_count(const ScriptProperty* property)
{
    return property->type == SCRIPT_PROPERTY_VEC2 ? 2 : property->type == SCRIPT_PROPERTY_VEC3 ? 3 : property->type == SCRIPT_PROPERTY_COLOR ? 4 : 1;
}

int script_get_value(const SceneScript* script, const ScriptProperty* property, ScriptValue* out)
{
    char name[SCENE_SCRIPT_NAME_SIZE];
    char text[SCENE_SCRIPT_VALUES_SIZE];
    int position = 0;

    while (script_next_text(script, &position, name, text))
    {
        if (SDL_strcmp(name, property->name) != 0)
        {
            continue;
        }

        SDL_zerop(out);

        if (is_text(property))
        {
            SDL_memcpy(out->text, text, sizeof(out->text));
            return 1;
        }

        char* next = text;

        for (int i = 0; i < number_count(property); i++)
        {
            out->number[i] = (float)SDL_strtod(next, &next);
        }

        return 1;
    }

    return 0;
}

int script_set_value(SceneScript* script, const ScriptProperty* property, const ScriptValue* value)
{
    if (is_text(property))
    {
        return script_set_text(script, property->name, value->text);
    }

    char text[96] = "";

    for (int i = 0; i < number_count(property); i++)
    {
        size_t length = SDL_strlen(text);
        SDL_snprintf(text + length, sizeof(text) - length, i > 0 ? " %.7g" : "%.7g", value->number[i]);
    }

    return script_set_text(script, property->name, text);
}

const ScriptProperty* script_next_asset(const SceneScript* script, int* position, char out_path[SCENE_PATH_SIZE])
{
    const ScriptClass* found = script_find_class(script->name);
    const ScriptProperty* properties = found ? found->properties : NULL;

    while (properties && properties[*position].type != SCRIPT_PROPERTY_END)
    {
        const ScriptProperty* property = &properties[(*position)++];
        ScriptValue value;

        if (property->type == SCRIPT_PROPERTY_ASSET && script_get_value(script, property, &value) && value.text[0])
        {
            SDL_snprintf(out_path, SCENE_PATH_SIZE, "%s", value.text);
            return property;
        }
    }

    return NULL;
}
