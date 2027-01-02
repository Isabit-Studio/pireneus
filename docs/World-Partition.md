# World partition and large worlds

Two things make a world of any size possible:

- **64-bit positions**: nothing shakes nor drifts, thousands of kilometers from the origin;
- **world partition**: the world is cut into cells, and only what's near the players is loaded.

They are independent. Every scene has the first one; the second is a setting of the scene.

## Making a large world

1. Make **scenes** of its parts: a building, a street, a forest. Each is edited on its own, near its origin.
2. **Place** them in the world's scene: drag a scene from the Assets panel into the view, or **Object > Placed Scene**.
   A scene can be placed any number of times, and place others itself.
3. Pick a **grid** in the **World** panel. Without one, the whole world is loaded at once.

A placed scene is one object (its **Placed Scene** component): it's moved, turned and copied as such, and its contents
show in the view. Its scale isn't applied. Opening the scene itself changes it everywhere it's placed.

| World panel | Default | Effect |
| --- | --- | --- |
| Grid | None | **X and Z**: landscapes, cities. **X and Y**: a 2D game. **X, Y and Z**: cut by height too, for caves or space. |
| Cell size | 64 m | That of the finest cells |
| Load distance | 192 m | How close the finest cells are loaded: at least twice their size |
| View distance | 500 m | How far the camera sees, partitioned or not |
| Show the cells | | The grid, in the view. While playing, which cells are loaded |

What's **always loaded**, wherever the players are:

- objects with **Always loaded** checked in the inspector, and those with a script that asks for it (the character
  controller does);
- inactive objects, as scripts copy them (see `spawn()` in [Scripting](Scripting#what-scripts-can-do));
- reflection probes, probe volumes, and music that plays by itself;
- what's larger than the largest cells;
- what the scripts of any of those refer to.

Keep that list short: it's in the scene, and in memory, all the time.

## The grid (`src/world/world_partition.h`)

It has 8 levels. Each one's cells are twice as wide as the previous one's, and loaded from twice as far. An object goes
to the finest level whose cells are larger than it is: with the default settings, a crate is loaded from 192 m, a
200 m wide hill from 768 m.

- The distance to a cell is the distance to **what's in it**, not to its square of the grid.
- A cell leaves at 1.1 times the distance it came from, so walking along a limit doesn't load anything twice.
- Finding what's around a source only looks at the cells near it: its cost doesn't depend on the world's size.

## Streaming (`src/scene/scene_streaming.h`)

- **Static objects** come and go with their cell.
- **The others** go by where they really are, not by where they started. They leave when every source is far, and come
  back as they were, once the ground is there.
- **What the game changed is remembered**: an object moved, changed or destroyed is still so when the player comes back.
  So is what scripts made. That's kept compressed in memory, until the scene ends. Scripts that come back start again,
  with their properties.
- **Objects whose scripts refer to each other** come into the scene together.
- The main thread spends **1.5 ms per frame** on it at most, nearest first. Files are read and decompressed on other
  threads, and sent to the GPU without waiting for it.
- There's one exception to that limit: the cells a source is already in (it was teleported, or is faster than the disk)
  are waited for. Nobody falls through a missing ground.

## From scripts: `engine->world`

```c
engine->world.set_source(player, 0.0f);          // the world is loaded around it ; 0 : from the scene's distance
engine->world.remove_source(player);

if (engine->world.is_loaded(destination)) { }    // is everything around there in the scene?

uint32_t id = engine->world.id(crate);           // the same each time it comes back, and on every computer
ObjectId same_crate = engine->world.find(id);    // 0 : it isn't there now
```

Without a source, the world is loaded around the camera: a game for one player has nothing to do. There can be 64
sources (`SCENE_MAX_SOURCES`).

- **An `ObjectId` dies when its object leaves**, as if it had been destroyed. To find it again, keep its world number.
- `engine->object.find()` only finds what's in the scene. Objects of a placed scene find those of the same copy first.
- A class of scripts whose objects must never leave sets `.always_loaded` (`ScriptClass`, `script/pireneus_script.h`).

## Large coordinates (`src/math/world_position.h`)

A float moves by steps of 1 mm at 16 km from the origin, and of 6 cm at 1 000 km. So:

| | Positions | Everything else (directions, speeds, sizes) |
| --- | --- | --- |
| Scenes, 2D and 3D physics, scripts, sounds | `WorldPos`: 64-bit | `Vec3`: 32-bit |
| What's drawn | 32-bit, from an origin that follows the camera | 32-bit |

- **`world_sub(a, b)`** is the way from one to the other: the difference of two positions is small, and exact.
- **The simulation never shifts.** Engines that move the whole world around the player can't have two players far from
  each other. Here, only what's drawn has an origin near the camera, and only the renderer and the views know of it.
- That origin moves by steps of 1 024 m, when the camera is more than 2 048 m from it. The renderer moves what it kept
  from the previous frames along with it, so nothing shows.

## Servers, and multiplayer

The engine has **no networking yet**. This is what is ready for it:

- **A server** is the same game, run with `--headless`: no window, no picture, no sound, physics at its fixed rate. It
  has the whole simulation in 64 bits, and a source per player, however far from each other.
- **A client** has the same simulation, its own player as its source, and an origin of its own for what it draws.
- **Objects have the same number everywhere** (`engine->world.id()`): it comes from the world, not from the order things
  were loaded in.
- `engine->game.headless()` tells scripts which one they're in.

What remains: the connections, sending what changes, and deciding who simulates what. Scripts have to make the players
of a server, and call `set_source()` for each.

## How it's built

`editor/authoring/world/world_build.h` turns a scene into the world that's played: placed scenes are put in their place,
and objects sorted into cells. The editor's play mode uses it from memory, and `pireneus-build` writes its result to the
[pack](Standalone-Games#the-pack-srcassetspakh), where each cell knows the assets it needs.

`SceneWorld` (`src/scene/scene_streaming.h`) is where the streaming gets its cells from: the pack, or the editor's
memory.

`tests/world_test.c` checks all of it, without a window nor a GPU:

```bash
cmake -S . -B build -G Ninja -DPIRENEUS_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

## Measurements

Release build, on a Radeon RX 6900 XT with a 16-thread CPU. The world is a generated one: 153 761 objects in 19 345
cells of 64 m, loaded from 256 m.

| | |
| --- | --- |
| Main thread's work for the streaming, flying at 60 m/s | 0.13 ms in the worst frame |
| The same at 250 m/s, over 5 000 km from the origin | 0.2 ms in the worst frame |
| A whole frame | 4.3 to 4.5 ms, 12 ms at worst, as far from the origin as near it |
| A server with 16 players, all in different places (12 300 objects at once) | 1.5 ms per step, 8 ms at worst |

## Limits

- **16 384 objects at once** in the scene, for all the players together (`SCENE_MAX_OBJECTS`, 65 535 at most). The world
  itself can have as many as needed. Each one takes about 5 KB while it's there.
- **Baked lighting isn't partitioned**: it's loaded whole, with the scene, and only covers the scene's own objects, not
  those of placed scenes. It's also in floats, so it has to be near the origin.
- **What isn't loaded only shows with [HLODs](HLOD)**: without them, the view ends where the cells do. Fog hides it.
- **On macOS (Metal)**, sending a texture to the GPU still waits for it: cells that bring new textures may cost more
  than the 1.5 ms. Partitioned worlds haven't been tried there yet.
- What the game changed is remembered until the scene ends. It isn't saved to a file.
