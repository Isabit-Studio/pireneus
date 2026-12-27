#ifndef _SCRIPT_PROJECT_H_
#define _SCRIPT_PROJECT_H_

#include <stddef.h>
#include <stdint.h>

#include "assets/asset_database.h"
#include "project/project.h"
#include "script/pireneus_script.h"

#ifdef __cplusplus
extern "C" {
#endif

// A project's scripts, as files : the sources in its Scripts folder, and where they're compiled. Compiling them is
// pireneus-build's (editor/build-tool/script_compiler.h) ; what they do once loaded, the engine's (script/).

#define SCRIPT_FOLDER "Scripts"
#define SCRIPT_BUILD_FOLDER ".pireneus" // everything in it can be deleted : it's made again

int script_project_exists(const Project* project); // whether it has any source

// Changes when a source does, or comes, or goes : headers and scripts.cmake too.
uint64_t script_project_stamp(const Project* project);

// Where they're compiled, for one way to link them, by tools of this configuration (Debug, Release...) : absolute,
// with a trailing separator.
void script_project_build_folder(const Project* project, ScriptLink link, char* out_path, size_t size);
// What comes out of it : a library, or a program.
void script_project_output(const Project* project, ScriptLink link, char* out_path, size_t size);

// The folder of the SDK (cmake/sdk), next to the tools : absolute, with a trailing separator.
void script_sdk_folder(char* out_path, size_t size);

// What a new script can start from.
typedef struct
{
    const char* label;
    const char* help;
    const char* file;       // in the SDK's templates
    const char* name;       // of its class, by default ; NULL : it's copied as it is
} ScriptTemplate;

extern const ScriptTemplate script_templates[];
extern const int script_template_count;

// Adds a source to the project. `out_path` : absolute. 0 on failure : there's one already...
int script_project_create(const Project* project, int template_index, const char* name, char* out_path, size_t size);

AssetType script_asset_type(int script_asset); // from a ScriptAssetType

#ifdef __cplusplus
}
#endif

#endif // _SCRIPT_PROJECT_H_
