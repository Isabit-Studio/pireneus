# Scripting

A game's own code is C (or C++) in its project's `Scripts` folder. The editor compiles it as it changes, and shows
each script with the properties it declares, as a component of the objects it's put on. A standalone game has the same
code, in a library next to it (dynamic linking) or in its program (static linking).

One header is all a script needs, and it documents each function: `src/script/pireneus_script.h`. This page is about how
it fits together. The [Scripting demo](Demo-Scenes#scripting) (`demos/Scripting`) uses most of it, in a 3D scene and a
2D one.

- [A first script](#a-first-script)
- [Callbacks](#callbacks)
- [Properties](#properties)
- [What scripts can do](#what-scripts-can-do): objects, physics, terrain, animation, camera, audio, input
- [The character controller](#the-character-controller)
- [In the editor](#in-the-editor)
- [Dynamic or static linking](#dynamic-or-static-linking)
- [Scripting the build](#scripting-the-build)
- [How it works](#how-it-works)
- [Limits](#limits)

## A first script

**Scripts > New Script** makes a file from a template and opens it. This one makes its object turn:

```c
#include "pireneus_script.h"

typedef struct
{
    float speed;
} Spinner;

static const ScriptProperty properties[] = {
    SCRIPT_FLOAT(Spinner, speed, 90.0f, 0.0f, 720.0f, "Degrees per second"),
    SCRIPT_END
};

static void update(ObjectId self, void* data, float delta_time)
{
    Spinner* spinner = (Spinner*)data;
    Vec3 rotation = engine->object.rotation(self);
    rotation.y += spinner->speed * delta_time;
    engine->object.set_rotation(self, rotation);
}

PIRENEUS_SCRIPT(Spinner) = {
    .name = "Spinner",
    .data_size = sizeof(Spinner),
    .properties = properties,
    .update = update
};
```

Once it's saved, the editor compiles it. **Add Component > Script > Spinner** puts it on the selected object, and
**Ctrl+P** plays the scene.

- `PIRENEUS_SCRIPT(identifier)` declares a **class** of scripts. It must start its line, and its identifier be the only
  one with that name in the project.
- `name` is what the editor shows and what scenes store. Renaming it orphans the scripts already in scenes.
- Each object has its own `data`: `data_size` bytes, zeroed, then given the object's properties. Global variables are
  shared by all of them, and start afresh each time the scene is played.
- `engine` is a table of functions: scripts link with nothing else. In C++, the same declarations work, and
  lambdas can be callbacks (`demos/Scripting/Scripts/sentry.cpp`).

A folder can have subfolders, and headers of its own. A file may declare several classes, or none.

## Callbacks

All are optional.

| Callback | When | What for |
| --- | --- | --- |
| `start` | Once, before anything else | Finding objects, making a body |
| `update` | Every frame | Input, gameplay |
| `fixed_update` | Before every physics step, at a fixed rate (**Project Settings > Physics**) | Forces, moving platforms |
| `late_update` | Every frame, once everything has moved | A camera that follows something |
| `contact` | After the physics step, when two bodies start or stop touching | Hits, triggers |
| `message` | When another script calls `engine->script.send()` | Talking to scripts one knows nothing about |
| `stop` | The object is destroyed, the script removed, or the scene ends | Undoing what `start` did |

They run on the main thread, in the order of the scene's objects, then of each object's scripts. Scripts of an inactive
object wait. Times are in seconds and follow the game's pace (`engine->game.set_time_scale()`).

## Properties

Fields of the script's data that the inspector shows, one macro each:

| Macro | Field | In the inspector |
| --- | --- | --- |
| `SCRIPT_FLOAT`, `SCRIPT_INT` | `float`, `int` | A number, with limits if they differ |
| `SCRIPT_BOOL` | `int` | A checkbox |
| `SCRIPT_ENUM` | `int` | A list: `"Walk|Run|Fly"` |
| `SCRIPT_VEC2`, `SCRIPT_VEC3` | `float[2]`, `Vec3` | 2 or 3 numbers |
| `SCRIPT_COLOR` | `float[4]` | A linear color |
| `SCRIPT_STRING` | `char[]` | A text (255 characters at most) |
| `SCRIPT_ASSET` | `char[SCENE_PATH_SIZE]` | A slot for an asset, of a given type |
| `SCRIPT_CLIP` | `char[]` | One of the animations of the object's model |
| `SCRIPT_OBJECT` | `ObjectId` | One of the scene's objects, by its name |
| `SCRIPT_SETTING` | `float` | A number whose default is one of the project's settings |

Scenes only store the values that were changed; the others follow the script's defaults (dimmed in the inspector). The
arrow next to a value brings its default back. Assets given to a property go in the standalone game by themselves.

## What scripts can do

`ObjectId` is a handle: it stays safe once its object is destroyed. Functions given one that no longer exists do
nothing, and return 0. 2D and 3D share the same functions: in 2D, Z is only the depth of what's drawn, and rotations are
around Z. Units are meters, seconds, kilograms and degrees.

Positions are `WorldPos`, in 64 bits; directions, speeds and sizes are `Vec3`. `world_sub(a, b)` gives the vector from
`b` to `a`, and `world_add(position, vector)` moves a position (`src/math/world_position.h`).

### Objects: `engine->object`

```c
ObjectId door = engine->object.find("Door");
engine->object.set_position(door, world_pos(0.0, 3.0, 0.0));   // at once, its body with it
engine->object.edit(door)->base_color[0] = 1.0f;             // any field of SceneObject (scene/scene.h)

// A copy of an object of the scene. An inactive one works too: it's then only there to be copied, as a prefab.
ObjectId crate = engine->object.spawn(engine->object.get(engine->object.find("Crate")), NULL, position);
engine->object.destroy(crate);                               // once every script had its turn
```

An object is made **inactive** with the checkbox next to its name in the inspector, or `set_active()`: it isn't drawn,
has no body, and its scripts wait.

### Other scripts: `engine->script`

```c
engine->script.send(0, "coin", &value);                      // message() of every script of the scene
Health* health = engine->script.data(enemy, "Health");       // the data of an object's script, NULL if it has none
engine->script.add(enemy, "Spinner");
```

### Physics: `engine->physics`

```c
// In fixed_update()
engine->physics.add_force(self, vec3(0.0f, 0.0f, -20.0f), NULL);        // N, until the next step
engine->physics.add_impulse(self, vec3(0.0f, 5.0f * mass, 0.0f), NULL); // kg.m/s, at once
engine->physics.move_to(platform, position, rotation);                  // kinematic bodies: pushes what's in the way

// What's in front?
ScriptQuery query = { .is_2d = 0, .layers = 0, .ignore = self };        // layers 0: all of them
ScriptHit hit;

if (engine->physics.cast(&query, eye, target, 0.0f, &hit))              // a ray, or a sphere if there's a radius
{
    engine->game.log("%s is %.1f m away", engine->object.get(hit.object)->name, hit.distance);
}
```

- An object's body is the one its **Rigid Body** component asks for. `set_body()` gives it another one: its type,
  collider, mass, locked axes, whether it's a trigger, and so on (`PhysicsBodyDef`, `src/physics/physics_body.h`).
- A **trigger** (a checkbox of the component) stops nothing: `contact` tells what goes in and out of it. At least one of
  both objects has to be dynamic or kinematic.
- Scripts can also read and change velocities and gravity, and find what's in a volume (`overlap()`).
- `gravity_at()` is what pulls a given point: a [planet](Terrain#planets)'s gravity around it, the world's elsewhere.

### Terrain: `engine->terrain`

```c
TerrainBrush brush = { .mode = TERRAIN_BRUSH_DIG, .center = hit.point, .radius = 3.0f };
engine->terrain.sculpt(hit.object, &brush);                                  // until the scene is stopped, or loaded again
```

It also casts rays at a [terrain](Terrain#in-scripts) alone, and tells how far the ground is and what it's made of.

### Animation: `engine->animation`

```c
engine->animation.play(self, moving ? script->walk : script->idle, 1, 0.2f); // every frame: it goes on if it's the same
Mat4 hand;
engine->animation.node(self, "Hand.R", &hand);                               // where a bone is, in the world
```

It fades from a clip to the next, and controls time and speed. See [Animation](Animation) for the models that have clips.

### Camera: `engine->camera`

```c
// In late_update()
SceneCamera camera = { .target = engine->object.position(self) };
camera.eye = engine->camera.orbit(camera.target, yaw, pitch, 6.0f);
engine->camera.set(&camera);                                                 // .orthographic, .half_height for 2D
```

Until a script sets one, the camera is where the editor's view was when the scene was saved. `to_screen()` and `ray()`
go from the world to the image and back: what's under the mouse is a `ray()` away from a `cast()`.

### Audio, input, the game

- `engine->audio` plays sounds and musics, from an object's position if asked, and sets the volumes.
- `engine->input` reads the keyboard by the keys' positions (`SCANCODE_W` is Z on a French keyboard) and the mouse.
  `capture_mouse(1)` hides it for a camera turning with it; Escape gives it back to the player.
- `engine->game` changes scenes (`load_scene()`), quits, slows time down, and writes in the log. `headless()` tells whether
  it's a server, without a window.

### Large worlds: `engine->world`

In a [partitioned world](World-Partition), objects come and go as the players move. `set_source()` has it loaded around a
player, and `id()` gives an object's number, which stays the same when it comes back. See
[World partition](World-Partition#from-scripts-engine-world).

## The character controller

`src/script/builtin/character_controller.c` is a script like any other: it only includes `pireneus_script.h`. It's built
into the engine, so every project has it, in **Add Component > Character Controller**, without compiling anything.

It walks, runs, jumps, rides platforms, turns to where it goes, plays the model's clips and has the camera follow, in 3D
and in 2D. Its speeds are the project's (**Project Settings > Physics**) unless the object has its own.

**To change it**, make a copy: **Scripts > New Script > Character Controller**. A project's class takes the place of the
engine's with the same name, so the scenes using it need no change.

Other scripts can drive it:

```c
int on = 0;
engine->script.send(player, "control", &on);       // it no longer listens to the player: a cutscene
engine->script.send(player, "jump", NULL);
int grounded = 0;
engine->script.send(player, "grounded", &grounded);
```

How it moves is explained in [Physics and play mode](Physics-and-Play-Mode#character-controller).

## In the editor

- **Compiling**: whenever a source changes, in the background. Playing waits for it. If scripts don't compile, the
  **Scripts** panel shows the errors (a click opens the file), and playing is refused.
- **Compiling while the scene is played** is fine: the new scripts are used the next time it's played.
- **Properties can be changed while playing**: the running script takes them. Like anything else that changes then, they
  come back to what they were on stop.
- **Scripts** panel (**Window** or **Scripts** menu): what scripts write with `engine->game.log()`, the compiler's
  output, and the classes there are.
- A script whose class doesn't exist (yet) keeps its values in the scene.

**It takes CMake (3.25 or later) and a C and C++ compiler**: those the engine is built with, on Windows the Visual Studio
Build Tools. The first compile of a project takes several seconds, the next ones one to three. What's compiled goes in the
project's `.pireneus` folder, which ignores itself in Git and can be deleted.

**A project's scripts are native code, which runs as soon as the project is opened**: only open projects you trust.

| Environment variable | Effect |
| --- | --- |
| `PIRENEUS_CMAKE` | The CMake to use, rather than the one the engine was built with |
| `PIRENEUS_SCRIPTS_GENERATOR` | The CMake generator to use, `Ninja` for instance |

**Other libraries**: a `scripts.cmake` file in the `Scripts` folder is included by the build, to add include folders,
definitions or libraries to `${PIRENEUS_SCRIPTS_TARGET}`:

```cmake
target_include_directories(${PIRENEUS_SCRIPTS_TARGET} PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../ThirdParty/include)
target_link_libraries(${PIRENEUS_SCRIPTS_TARGET} PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../ThirdParty/lib/steering.lib)
```

## Dynamic or static linking

How a [standalone game](Standalone-Games) has its scripts is the project's choice, in **Project Settings > Scripts** or
the **Build Game** panel. The sources are the same for both.

| | Dynamic | Static |
| --- | --- | --- |
| The game's folder | `My Game.exe`, `scripts.dll`, `game.pak` | `My Game.exe`, `game.pak` |
| The program | The engine's runtime, the same for every game | Linked for this game: the engine and its scripts |
| Making it | Compiles the scripts | Compiles the scripts, and links the engine |
| Updating the scripts | Replace the library | Replace the program |
| When | Working on the game, updates, mods | Releasing it in one piece, platforms that refuse libraries |

(`scripts.so` on Linux, `scripts.dylib` on macOS.) The editor always loads a library, whatever the choice.

It's saved in `project.pireneus`: `"build": { "scripts": "dynamic" }`, or `"static"`. From the command line:

```bash
pireneus-build <project> [output] [--link dynamic|static]   # makes the game; without --link, the project's choice
pireneus-build --scripts <project>                          # only compiles the scripts, as the editor does
```

A library is only for the engine it was compiled with: the runtime and the editor check its version and the layout of
what they share, and refuse another rather than crash.

## Scripting the build

**Scripts > New Script > Build Script**. The hooks run when the game is made, from the editor or from `pireneus-build`:

```c
static void before(ScriptBuild* build)
{
    snprintf(build->name, sizeof(build->name), "%s", "My Game");
    build->link = SCRIPT_LINK_STATIC;
    engine->build.add_scene(build, "Assets/Scenes/Level2.scene");
    engine->build.add_asset(build, "Assets/Audio/secret.ogg");      // only scripts know of it
    engine->build.add_file(build, "LICENSE.txt", "LICENSE.txt");    // copied next to the game
}

PIRENEUS_BUILD_SCRIPT(MyGame) = { .before = before };
```

- `before` can change the game's name, folder, scenes, link, texture compression and window.
- `scene` receives each scene on its way to the game, and can change it: the project's own isn't.
- `after` knows whether it worked.

**Commands** are entries of the editor's **Scripts** menu. `engine->build.start()` makes the game in the background:

```c
static void build_release(void)
{
    engine->build.start("Build/Release", SCRIPT_LINK_STATIC);
}

PIRENEUS_COMMAND(BuildRelease) = { "Build the release", build_release };
```

**Assets**: the game only has what its scenes use. What a script loads by a path written in its code has to be added with
`add_asset()`; a path in a property doesn't.

## How it works

| | |
| --- | --- |
| `src/script/pireneus_script.h` | The API |
| `src/script/script_registry.c` | The classes: the engine's, and those of the library that's loaded or linked |
| `src/script/script_runtime.c` | The scripts of the scene being played, and their turns |
| `src/script/script_engine.c` | `engine`: what each function does |
| `src/script/builtin/` | The engine's own scripts |
| `cmake/pireneus_scripts.cmake` | Finds the declarations in the sources, and writes the list of them |
| `cmake/pireneus_sdk.cmake`, `cmake/sdk/` | The `sdk` folder next to the editor: headers, libraries and the CMake project scripts are compiled with |
| `editor/build-tool/script_compiler.c` | Runs CMake, for `pireneus-build` |
| `editor/app/scripts.cpp` | Compiles and loads them in the editor |
| `editor/app/script_component.cpp` | Their properties in the inspector |

A library has a single entry point, `pireneus_scripts_main()`, that receives `engine` and returns its lists of classes,
build scripts and commands. A static game calls the same function, linked in. The library the editor loads is a copy, so
the compiler can write over the original.

**Adding a function to the API**: declare it in its table in `pireneus_script.h`, write it in `script_engine.c`, and
change `PIRENEUS_SCRIPT_VERSION`.

## Limits

- No joints between bodies, no gamepad, no text or user interface in the game yet.
- A scene holds 1024 objects, and an object 4 scripts, whose changed values take 512 characters each at most.
- Scripts run on one thread. They may start others, but `engine` is only for the main one.
- Commands and build scripts don't act on the scene that's open in the editor.
- Objects with a script are never baked in the lightmaps: they may move.
- Triggers and contacts only tell of bodies that move: two static ones don't touch.
- One build of a project at a time: they share its `.pireneus` folder.
- On UWP, the editor can't compile scripts nor load them. A game can have them, linked into the runtime: see
  [UWP](UWP).
