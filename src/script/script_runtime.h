#ifndef _SCRIPT_RUNTIME_H_
#define _SCRIPT_RUNTIME_H_

#include "script/pireneus_script.h"

#ifdef __cplusplus
extern "C" {
#endif

// The scripts of the scene being played : an instance, with its own data, for each script of each object, and their
// callbacks' turns. Called by scene/scene_runtime.c.

// Makes the instances of an object's scripts, their properties set ; start() comes with script_runtime_start_new().
void script_runtime_add_object(int index);
void script_runtime_remove_object(int index); // stopped first
void script_runtime_clear(void);              // all of them

void script_runtime_start_new(void);
void script_runtime_update(float delta_time);
void script_runtime_fixed_update(float delta_time);
void script_runtime_late_update(float delta_time);
void script_runtime_contacts(void);           // those that physics_next_contact() has

// A property of an object's script was changed, by the editor : the running one takes its value.
void script_runtime_apply(int index, const SceneScript* script, const ScriptProperty* property);

// engine->script.
void* script_runtime_data(int index, const char* name);
void* script_runtime_add(int index, const char* name);
void script_runtime_remove(int index, const char* name);
void script_runtime_send(int index, const char* message, void* argument); // -1 : to all of them

#ifdef __cplusplus
}
#endif

#endif // _SCRIPT_RUNTIME_H_
