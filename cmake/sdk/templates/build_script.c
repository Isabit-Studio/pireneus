// SCRIPT_TITLE : follows how the standalone game is made, by the editor's Build Game or by pireneus-build, and adds
// commands to the editor's Scripts menu.
//
// The scripting API is documented in pireneus_script.h, and in the engine's docs/Scripting.md.

#include "pireneus_script.h"

// Before anything's made : the settings can still be changed, and what only scripts know of can be added.
static void before(ScriptBuild* build)
{
    engine->game.log("Building %s in %s", build->name, build->output);

    // engine->build.add_scene(build, "Assets/Scenes/Level2.scene");
    // engine->build.add_asset(build, "Assets/Audio/secret.ogg");
    // engine->build.add_file(build, "README.txt", "README.txt");
    // build->link = SCRIPT_LINK_STATIC;
}

// Each scene, as it will be in the game : the project's own isn't changed.
static void scene(ScriptBuild* build, const char* path, Scene* scene)
{
    engine->game.log("%s has %d objects", path, scene->count);
    (void)build;
}

// Once it's made, if it could be.
static void after(ScriptBuild* build, int succeeded)
{
    if (succeeded)
    {
        engine->game.log("%s is ready in %s", build->name, build->output);
    }
}

PIRENEUS_BUILD_SCRIPT(SCRIPT_IDENTIFIER) = {
    .before = before,
    .scene = scene,
    .after = after
};

// In the editor's Scripts menu : the game, with its scripts linked in.
static void build_static(void)
{
    engine->build.start(NULL, SCRIPT_LINK_STATIC);
}

PIRENEUS_COMMAND(SCRIPT_IDENTIFIERStatic) = {
    .label = "Build the game (static)",
    .run = build_static
};
