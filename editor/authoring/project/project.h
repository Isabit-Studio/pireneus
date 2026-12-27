#ifndef _PROJECT_H_
#define _PROJECT_H_

#include <stdint.h>

#include "bake/bake.h"
#include "project/project_settings.h"

#ifdef __cplusplus
extern "C" {
#endif

// A game project : a folder holding a project.pireneus file (these settings, in JSON) and an Assets
// folder, into which the asset browser imports textures, models, sounds...

#define PROJECT_FILE_NAME "project.pireneus"
#define PROJECT_PATH_SIZE 512

typedef enum
{
    PROJECT_TEMPLATE_3D,
    PROJECT_TEMPLATE_2D
} ProjectTemplate;

// What a standalone game is made of (compile/game_compiler.h). Its startup scene always is.
#define PROJECT_MAX_BUILD_SCENES 64

typedef struct
{
    char output[PROJECT_PATH_SIZE];  // the folder it's written to ; "" : Build, next to the project's Assets
    char scenes[PROJECT_MAX_BUILD_SCENES][192]; // the other scenes it has
    int scene_count;
    int compress_textures;           // to BC formats : four to eight times smaller, for the GPU too
    int script_link;                 // ScriptLink (script/pireneus_script.h) : its scripts as a library, or in its program
} BuildSettings;

typedef struct
{
    char name[64];
    char root[PROJECT_PATH_SIZE];  // absolute, with a trailing separator
    int template_kind;             // ProjectTemplate
    ProjectSettings settings;      // the game's (project/project_settings.h)
    BakeSettings bake;             // how its lighting is baked ; the sky : the scene's, at bake time
    BuildSettings build;
} Project;

void project_default_settings(Project* project, ProjectTemplate template_kind); // its name and root left as they are

// Creates `<parent_directory>/<name>/` with its folders and settings. 0 on failure.
int project_create(const char* parent_directory, const char* name, ProjectTemplate template_kind, Project* out_project);

// `path` : the project's folder, or its project.pireneus file. 0 on failure.
int project_open(const char* path, Project* out_project);

int project_save(const Project* project); // 0 on failure

// Recently opened projects, most recent first, kept in the user's preferences folder : what the editor opens goes there.
#define PROJECT_MAX_RECENT 12
int project_recent_list(char out_paths[PROJECT_MAX_RECENT][PROJECT_PATH_SIZE]);
void project_recent_add(const char* root);
void project_recent_remove(const char* root);

// Where new projects go by default : a folder in the user's documents.
void project_default_location(char* out_path, int out_size);

#ifdef __cplusplus
}
#endif

#endif // _PROJECT_H_
