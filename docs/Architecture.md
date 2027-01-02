# Architecture

## Overview

The engine is split in two: what a finished game needs, and what it takes to make one.

```
src/       pireneus             the runtime: rendering, scenes, physics, sound. Only reads packs.
runtime/   pireneus-runtime     a standalone game: main() + a pack
-------------------------------------------------------------------------------------------------
editor/    pireneus_authoring   importing, baking, compiling, saving: no UI
           pireneus_imgui       Dear ImGui on the engine's renderer
           pireneus-editor      the editor
           pireneus-build       the asset compiler, on the command line
examples/  pireneus-examples    small programs using the engine directly
tests/     pireneus-world-test  partitioned worlds, without a window (PIRENEUS_BUILD_TESTS)
           pireneus-hlod-test   HLODs and baked models, the same way
           pireneus-streaming-test  streamed textures and meshes, the same way
```

| Target | Links | Contents |
| --- | --- | --- |
| `pireneus` (static library, C) | SDL3, SDL_mixer, Box2D, Box3D, LZ4, the graphics APIs | `src/` |
| `pireneus-runtime` | `pireneus` | `runtime/main.c`, see [Standalone games](Standalone-Games) |
| `pireneus_authoring` (static library, C) | `pireneus`, SDL_image, ufbx, cgltf, tinyexr, miniz | `editor/authoring/` |
| `pireneus_imgui` (static library, C++) | `pireneus`, Dear ImGui | `editor/imgui/` |
| `pireneus-editor` | `pireneus_authoring`, `pireneus_imgui`, ImGuizmo | `editor/app/`, see [Editor](Editor) |
| `pireneus-build` | `pireneus_authoring`, LZ4 HC, stb_dxt | `editor/build-tool/` |
| `pireneus-examples` | `pireneus_authoring`, `pireneus_imgui` | `examples/`, see [Examples](Examples) |

**`src/` never includes anything from `editor/`.** The runtime knows no source format: no JSON, no FBX, no PNG.
`-DPIRENEUS_BUILD_EDITOR=OFF` builds it alone, which proves it.

Both sides draw and play a scene with the same code (`src/scene/`): the editor's view, its play mode and a
standalone game can't diverge.

### Where assets come from

Scenes name their assets by path. `src/assets/assets.h` turns a path into a texture, a model or a sound, through a
table of functions (`AssetSource`) with two implementations:

- `src/assets/pak.c`: a game's pack, already compiled (runtime);
- `editor/authoring/assets/asset_database.c`: a project's source files, imported on demand (editor).

## The runtime (`src/`)

| Module | Role |
| --- | --- |
| `platforms` | Platform abstraction. Window and event loop (`platforms_window.h`), keyboard by scancode (`platforms_input.h`), user folders (`platforms_paths.h`). SDL3 (`sdl/`) and UWP (`uwp/`) implementations, and what macOS needs beyond SDL (`apple/`). |
| `renderer` | The RHI (`renderer.h`) and its dispatch to the backends (`renderer.c`, `renderer_backend.h`). The `vulkan/`, `dx12/` and `metal/` backends, the bindless GPU layer (`gpu.h`), the sprite batch, the Slang shaders, the 2D renderer (`render2d/`) and the 3D renderer, Forward+ and Deferred+ (`render3d/`). |
| `assets` | What a path refers to (`assets.h`), packs (`pak.h`), materials. |
| `scene` | Scenes and everything done with one: its data (`scene.h`), camera (`scene_view`), drawing (`scene_render`), baked lighting (`scene_lighting`), what's drawn from afar (`scene_hlod`), how closely things are seen (`scene_detail`), tilemaps (`scene_tilemap`), terrains (`scene_terrain`) and their vegetation (`scene_vegetation`), impostors (`scene_impostor`), animations (`scene_animation`), playing it (`scene_runtime`), and loading it around the players (`scene_streaming`). |
| `world` | The grid of a [partitioned world](World-Partition): its cells, and which ones are wanted. |
| `hlod` | The [HLODs](HLOD) of a scene, as they're stored, and which ones to draw. |
| `streaming` | [Asset streaming](Asset-Streaming): which mips and levels of detail are in video memory. |
| `bake` | Baked lighting's data: finding a lightmap, a probe, what's visible from a cell. |
| `animation` | [Skeletal animation](Animation): rigs, clips, animators. |
| `physics` | Box3D and Box2D physics. |
| `script` | [Scripts](Scripting): the API (`pireneus_script.h`), the classes there are, those of the scene being played, and the engine's own (`builtin/`). |
| `audio` | Clips, 2D and 3D voices, buses. |
| `tiled` | Tile maps in memory, and their culled drawing. |
| `terrain` | [Terrains](Terrain): their volume, its brushes, its meshes, its plants. |
| `impostor` | [Impostors](Impostors): their format, their textures on the GPU. |
| `project` | `ProjectSettings`: what a game is configured with. |
| `jobs` | A thread pool for work done every frame. |
| `math` | Header-only 3D math (`math3d.h`): `Vec3`, row-major `Mat4`, projections; 64-bit positions (`world_position.h`). |
| `debug.h` | `DEBUG_LOG()`, a `printf` that compiles away outside Debug builds. |

## The authoring library (`editor/authoring/`)

Its folders mirror those of `src/`, and both are include paths (`#include "scene/scene_file.h"`): file names are
unique across the two.

| Module | Role |
| --- | --- |
| `project` | Projects: folder, `project.pireneus`, recent projects. |
| `assets` | A project's asset database, its caches, thumbnails, built-in and `.material` materials, images, HDR and EXR. |
| `model` | 3D model import (ufbx, cgltf), flattened into per-material submeshes, with their skeletons and clips. |
| `scene` | Scenes as JSON. |
| `world` | From a scene to the world that's played: placed scenes, cells. |
| `script` | A project's scripts: its `Scripts` folder, templates, where they're compiled. |
| `tiled` | Tiled maps: loading, editing, saving. |
| `terrain` | Terrains: generating, loading, saving, baking. |
| `impostor` | The impostor baker. |
| `meshedit` | The level editor's editable polygon meshes, their triangles, their GPU version. |
| `bake` | The lighting baker, and `.bake` files. |
| `proxy` | The [mesh baker](HLOD): many meshes, terrains and materials into one mesh and its textures; `.glb` files. |
| `hlod` | A scene's HLODs: what has to be built again, `.hlod` files. |
| `detail` | Simplified levels of meshes, and how dense their textures are, for the [streaming](Asset-Streaming). |
| `physics` | Collision geometry (hulls, triangle meshes) cooked for Box3D. |
| `render` | Mips and compressed textures, prefiltered skies, debug views, the backend dialog. |
| `json` | Hand-written JSON reader. |

## Principles

- **Public headers expose no third-party library.** `renderer.h` and `platforms_window.h` use opaque
  types (`Texture`, `Window`...). Only the implementation `.c` (and `.m`) files include SDL, Vulkan, D3D12 or Metal, and
  they convert at the boundary.
- **Headers callable from C++ have `extern "C"` guards.**
- **The runtime doesn't depend on the tools.** A feature that both need goes in `src/`; what only prepares
  content goes in `editor/authoring/`. Where the renderer has something for the tools alone (debug views), it calls
  a table of functions that is empty in a game (`r3_debug_hooks`).
- **Data modules don't depend on rendering.** `tiled_map.c`, `model.c` and `edit_mesh.c` only load or
  process data. Drawing lives elsewhere (`tiled_map_render.c`, `edit_mesh_gpu.c`).
- **Dependencies are kept minimal.**
  - They are fetched with `FetchContent` and built statically, often from their sources alone (see
    `third-parties/CMakeLists.txt`).
  - Small C libraries (ufbx, cgltf, miniz) are preferred over large frameworks.

## A frame

Order of calls in a program with a UI (the editor, or the examples' launcher):

```c
handle_events();                 // platform events, also forwarded to ImGui
pireneus_imgui_new_frame();
update();                        // logic, ImGui panels, synchronous offscreen passes
pireneus_imgui_prepare_frame();  // ImGui::Render() and ImGui's texture updates
if (begin_frame())
{
    render();                    // drawing into the window
    pireneus_imgui_draw();       // the UI on top
    end_frame();
}
```

The main loop goes through `call_redraw_callback()`. It guards rendering against reentrancy, because
some DXGI calls pump the message queue during a resize.
