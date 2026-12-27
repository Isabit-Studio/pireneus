// How the standalone game is made : with a file next to it, that says how to play, and the 2D scene, whether
// the first one leads to it or not. Also two commands in the editor's Scripts menu.

#include "pireneus_script.h"

#include <stdio.h>

static void before(ScriptBuild* build)
{
    snprintf(build->name, sizeof(build->name), "%s", "Coins");
    engine->build.add_scene(build, "Assets/Scenes/Level2D.scene");
    engine->build.add_file(build, "Scripts/how_to_play.txt", "How to play.txt");
    engine->game.log("%s, with its scripts %s", build->name, build->link == SCRIPT_LINK_STATIC ? "in its program" : "in a library");
}

// Each scene, on its way to the game : it could be changed here.
static void scene(ScriptBuild* build, const char* path, Scene* scene)
{
    engine->game.log("%s : %d objects%s", path, scene->count, build->is_debug ? ", for a debug build" : "");
}

static void after(ScriptBuild* build, int succeeded)
{
    engine->game.log(succeeded ? "%s is in %s" : "%s couldn't be made in %s", build->name, build->output);
}

PIRENEUS_BUILD_SCRIPT(Coins) = {
    .before = before,
    .scene = scene,
    .after = after
};

static void build_dynamic(void)
{
    engine->build.start("Build/Dynamic", SCRIPT_LINK_DYNAMIC);
}

static void build_static(void)
{
    engine->build.start("Build/Static", SCRIPT_LINK_STATIC);
}

PIRENEUS_COMMAND(BuildDynamic) = { "Build with the scripts in a library", build_dynamic };
PIRENEUS_COMMAND(BuildStatic) = { "Build with the scripts in the program", build_static };
