#ifndef _GAME_COMPILER_H_
#define _GAME_COMPILER_H_

#include "project/project.h"

// Makes a standalone game from a project : its folder gets the runtime (pireneus-runtime, renamed after the game) and a
// pack (assets/pak.h) with its settings, its scenes (the startup one, and BuildSettings::scenes), the shaders, and the
// assets these scenes use, and only those, each compiled into what the runtime loads directly. Nothing here needs a GPU
// or a window.
//
// Its scripts are compiled too, into a library next to the runtime, or into a runtime of its own : `link`, a ScriptLink
// (script/pireneus_script.h), -1 for the project's choice (BuildSettings::script_link). They may themselves have a say
// in all this (ScriptBuildHooks).
//
// `output` : the folder, created if needed ; NULL : the project's (BuildSettings::output), "Build" by default. 0 on
// failure. Progress is printed, a line at a time : "[ 42%] what it's doing", and at the end "Program: <its executable>".
int game_compile(const Project* project, const char* output, int link);

#endif // _GAME_COMPILER_H_
