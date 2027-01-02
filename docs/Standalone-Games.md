# Standalone games

A finished game is two files, or three with [scripts](Scripting) in a library, which need nothing else:

```
Build/
  My Game.exe     the runtime: the engine without any editor code (about 4 MB)
  game.pak        its settings, scenes, assets and shaders, compiled for the engine
  scripts.dll     its scripts, unless they're linked into the program
```

## Making one

**From the editor**: **File > Build Game**. Pick the scenes to include (the startup scene always is), the folder,
then **Build**, or **Build and Run**. The open scene is saved first. The game's window (size, fullscreen) and graphics
API are in **Project Settings > Application**.

**From a script**, with `pireneus-build`, next to the editor. That's what the editor runs:

```bash
pireneus-build <project folder> [output folder] [--link dynamic|static]
```

`--link` overrides how the project has its scripts: in a library, or in the program (see
[Scripting](Scripting#dynamic-or-static-linking)). Scripts can change how the game is made, and start it:
[Scripting the build](Scripting#scripting-the-build).

It prints its progress, warnings and errors, and returns 0, or 1 if the game couldn't be made (2: wrong arguments).
A missing texture or scene is a warning: the game is made without it. No GPU is needed.

The output folder is the project's (`Build/` by default). Only assets the chosen scenes use go in the pack.

## What the compiler does

| Source | In the pack |
| --- | --- |
| Textures (PNG, JPEG, TGA...) | BC1 (opaque), BC3 (with alpha) or BC5 (normal maps), with their mips, the finer ones [read as they're needed](Asset-Streaming). DDS files keep their blocks. Uncompressed RGBA8 with *Compress textures* off. |
| Sprites, tilesets | RGBA8: compression would show on pixel art. |
| Models (FBX, glTF, OBJ) | Vertex and index buffers, submeshes, materials, skeletons and clips, as the renderer takes them. Simplified levels too, [streamed](Asset-Streaming). |
| Editable meshes | Triangles, grouped by material. Faces with a tool material (`nodraw`, `clip`) only stay in the collision. |
| Colliders | Hulls and triangle meshes already cooked for Box3D. |
| Skies (HDR, EXR) | The prefiltered environment. |
| Baked lighting | Lightmap pages, probes, visibility, prefiltered reflection probes. |
| [HLODs](HLOD) | Brought up to date, then a proxy per entry, read as it's needed. |
| Tile maps | Their layers of tiles. |
| Sounds | Up to 8 seconds: PCM, mixed without decoding. Longer ones: the original file, decoded as it plays. |
| Scenes, materials, settings | The engine's structures, as they are in memory. |
| [Partitioned worlds](World-Partition) | Their grid, and an entry per cell: its objects, and which assets they need. |
| Shaders | Those of the platform. The debug views' aren't included. |

Every entry is compressed with LZ4 (high compression, which decompresses as fast as the normal one), except what
doesn't get smaller.

## The pack (`src/assets/pak.h`)

A header, the entries, then a table of contents sorted by a hash of the assets' paths.

- **Loading a scene** reads the entries it needs, and that the previous scene hasn't left, in large sequential reads:
  a scene's assets follow each other in the file. They are decompressed on every core, and handed to the GPU. What
  only the previous scene used is released.
- **Nothing is parsed.** Structures are stored with offsets in place of pointers, patched once loaded.
- **A pack is only for the engine that made it**: its header holds a hash of the structures' layout and sizes, and the
  runtime refuses another. Packs are made again in a second, so there's no versioning to maintain.
- It's written for 64-bit little-endian machines, which all the supported platforms are.

Tests and measurements can use the runtime's options:

| Option | Effect |
| --- | --- |
| `--scene <path>` | Starts from another scene of the pack |
| `--pack <file>` | Plays another pack |
| `--frames <n>` | Quits after n frames, and prints how long they took, and what was [streamed](Asset-Streaming). With `--headless`, as fast as it can |
| `--headless` | A server: no window, no picture, no sound (see [World partition](World-Partition#servers-and-multiplayer)). Ctrl+C stops it |
| `PIRENEUS_RENDERER=vulkan`, `dx12`, `metal` | Overrides the project's graphics API |

## The runtime (`runtime/main.c`)

It opens the pack, creates the window and the renderer, loads the startup scene and plays it with `scene_runtime`, the
way the editor's play mode does. When a script captures the mouse (the character controller does), Escape releases it,
and takes it back. Until a script sets a camera, it is where the editor's view was when the scene was saved.

A game's own code is in its [scripts](Scripting), rather than there.

`cmake -DPIRENEUS_BUILD_EDITOR=OFF` builds the runtime alone, without downloading the importers, Dear ImGui or Slang.

Link time optimization (MSVC) was tried: a program 200 KB larger, for about 6% fewer CPU cycles per frame, which is
no more than the difference between two runs. It isn't used.

## Measurements

Release build, DirectX 12, on a Radeon RX 6900 XT:

| | |
| --- | --- |
| Runtime's size | 4.0 MB |
| Examples' program before the split (editor, importers, ImGui: everything in one) | 5.8 MB |
| Making a small 3D game (12 objects, 5 textures, 3 models, baked lighting) | 0.2 to 0.4 s |
| Loading its scene | 40 to 80 ms (Vulkan: 10 to 20 ms) |
| Program start to first frame | about 0.5 s |
| CPU work per frame, all threads | about 1 million cycles |

The [Bistro](Demo-Scenes) (2.8 million triangles, 400 textures) is compiled in 19 seconds into a 764 MB pack. Its first
frame comes after about 1 s, instead of about 5 s from the source files in the editor.

**The very first start takes 3 to 4 seconds**: the graphics driver compiles the shaders for the GPU, then keeps the
result. It happens again after a driver update.

## Limits

- Games with scripts take a compiler to be made (see [Scripting](Scripting#in-the-editor)), not to be played.
- On UWP, the editor can't start other programs, so it has no Build Game: use `pireneus-build` from a desktop build,
  then add the pack to the runtime's package (see [UWP](UWP)).
- On macOS and Linux, a game is made for the platform it's built on.
