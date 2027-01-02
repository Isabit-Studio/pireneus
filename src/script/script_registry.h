#ifndef _SCRIPT_REGISTRY_H_
#define _SCRIPT_REGISTRY_H_

#include "project/project_settings.h"
#include "scene/scene.h"
#include "script/pireneus_script.h"

#ifdef __cplusplus
extern "C" {
#endif

// A project's compiled scripts, next to a standalone game that loads them.
#ifdef _WIN32
#define SCRIPT_LIBRARY_FILE_NAME "scripts.dll"
#elif defined(__APPLE__)
#define SCRIPT_LIBRARY_FILE_NAME "scripts.dylib"
#else
#define SCRIPT_LIBRARY_FILE_NAME "scripts.so"
#endif

// The classes of scripts there are : the engine's own (script/builtin), and those of the project's library. The
// project's go first : one with the name of a built-in class replaces it.

// Opens the project's library, in place of the one that was open : a file, or the scripts linked into this program.
// 0 on failure : it's missing, or made for another version of the engine.
int scripts_open(const char* path);
int scripts_open_linked(ScriptLibraryMain library_main);
void scripts_close(void); // nothing of it may be used anymore : no scene is playing

// Whether that's a class of the project's library.
int script_is_from_project(const ScriptClass* tested);
const ScriptLibrary* scripts_library(void); // NULL : none is open

int script_class_count(void);
const ScriptClass* script_class(int index);
const ScriptClass* script_find_class(const char* name); // NULL : there's none

// What the engine can't do for scripts by itself. Any of them may be NULL.
typedef struct
{
    int in_editor;
    int headless;
    void (*log)(const char* line);                         // engine->game.log(), besides the standard output
    int (*start_build)(const char* output, int link);      // engine->build
    int (*add_asset)(const char* path);
    int (*add_file)(const char* source, const char* destination);
} ScriptHost;

void scripts_set_host(const ScriptHost* host); // copied
const ScriptHost* scripts_host(void);

// --- The values of properties --------------------------------------------------------------------------
// In a scene, they're texts (SceneScript::values) ; here, numbers or a text, whatever the property's type.

typedef struct
{
    float number[4];
    char text[SCENE_SCRIPT_VALUES_SIZE];
} ScriptValue;

// What a property is for an object that doesn't have its own value.
void script_default_value(const ScriptProperty* property, const ProjectSettings* settings, ScriptValue* out_value);

int script_get_value(const SceneScript* script, const ScriptProperty* property, ScriptValue* out_value); // 0 : it has none
int script_set_value(SceneScript* script, const ScriptProperty* property, const ScriptValue* value);     // 0 : no room left
void script_reset_value(SceneScript* script, const char* name);

// As texts, whether the class is known or not : what files are made of.
int script_set_text(SceneScript* script, const char* name, const char* text);
// Each value in turn, from *position (0 at first). 0 : no more.
int script_next_text(const SceneScript* script, int* position, char out_name[SCENE_SCRIPT_NAME_SIZE], char out_text[SCENE_SCRIPT_VALUES_SIZE]);

// The assets a script's properties refer to, with their type : one more each call, from *position (0 at first).
const ScriptProperty* script_next_asset(const SceneScript* script, int* position, char out_path[SCENE_PATH_SIZE]);

#ifdef __cplusplus
}
#endif

#endif // _SCRIPT_REGISTRY_H_
