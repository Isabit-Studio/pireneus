#ifndef _SCRIPT_COMPILER_H_
#define _SCRIPT_COMPILER_H_

#include "script/script_project.h"

// Compiles a project's scripts, with CMake and the SDK next to this program (cmake/sdk) : into a library, or with the
// engine into the game's program. Both are incremental : fast when nothing changed. What the compiler says is printed.
//
// Environment variables : PIRENEUS_CMAKE, another cmake than the engine was built with ; PIRENEUS_SCRIPTS_GENERATOR,
// one of its generators ("Ninja"...).
//
// `out_path` : what comes out of it. 0 on failure.
int scripts_compile(const Project* project, ScriptLink link, char* out_path, size_t size);

#endif // _SCRIPT_COMPILER_H_
