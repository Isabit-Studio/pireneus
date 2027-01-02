# Editor

The editor is a program of its own, `pireneus-editor`. It starts on the **hub**: create a project, open one, or
pick a recent one or a [demo](Demo-Scenes). `--project <folder>` opens a project directly, and **File > Close
Project** comes back to the hub.

It is written in simple C++, on Dear ImGui and ImGuizmo, in `editor/app/`. Each file has one job:

| File | Contents |
| --- | --- |
| `main.cpp`, `hub.cpp` | The program and its window; the projects |
| `editor.cpp` | A project being edited: the table of panels, the shortcuts, a frame from start to end |
| `menu_bar.cpp` | Menus and play buttons |
| `scene_edit.cpp`, `scene_files.cpp` | Changing the scene: objects, selection, undo; opening and saving it |
| `viewport.cpp`, `picking.cpp` | The view: camera, overlays, drag and drop, what's under the mouse |
| `play_mode.cpp` | [Play mode](Physics-and-Play-Mode) |
| `hierarchy.cpp`, `inspector.cpp`, `tools_panel.cpp`, `environment_panel.cpp`, `project_settings_panel.cpp` | The panels of these names |
| `asset_browser.cpp`, `asset_editor.cpp` | Asset browser, creating assets; materials and physics materials |
| `level_editor.cpp` | Level design tools (see [Level editing](Level-Editing)) |
| `tilemap_editor.cpp` | [Tilemaps](Tilemaps) |
| `world.cpp` | The World panel, placed scenes (see [World partition](World-Partition)) |
| `terrain_editor.cpp` | [Terrain](Terrain) |
| `hlod.cpp`, `bake_selection.cpp` | The HLOD panel; baking objects into one model (see [HLOD](HLOD)) |
| `impostors.cpp` | [Impostors](Impostors) |
| `lighting.cpp` | Bakes, reflection probe captures (see [Baked lighting](Baked-Lighting)) |
| `scripts.cpp`, `script_component.cpp` | [Scripts](Scripting): compiling and loading them; their properties in the inspector |
| `build_game.cpp`, `tool_process.cpp` | Making a [standalone game](Standalone-Games); running `pireneus-build` |
| `profiler.cpp`, `render_debug.cpp` | [Profiler](#profiler), [rendering debug](#rendering-debug) |
| `editor.h` | What those files share |

What a scene looks like and how it plays isn't in the editor: it's the engine's `src/scene/`, that games use too.

## Changing the editor

- **A new panel**: a function `void editor_draw_...(bool* open)`, declared in `editor.h`, and a line in the
  `editor_panels[]` table of `editor.cpp`. It is then in the Window menu, and drawn while it's open.
- **A new component**: its fields in `SceneObject` (`src/scene/scene.h`), saved in
  `editor/authoring/scene/scene_file.c`, and a line in the `components[]` table of `inspector.cpp`: its name, whether an
  object has it, how to draw, add and remove it. It is then in the inspector and in *Add Component*. What a component
  does in the game alone is better done by a [script](Scripting), which takes none of this.
- **A change to the scene** starts with `editor_begin_edit()`, which makes the undo step. In the inspector, a field
  being dragged returns `true` once, when the drag starts.

## Layout

- **Menu bar**: File, Edit, View, Assets, Object, Tilemap, Terrain, Impostors, Scripts, Lighting, Window, with Play, Pause and Step in the middle
  (Ctrl+P). Object adds empties, point and spot lights, reflection probes, [adaptive probe
  volumes](Baked-Lighting#volumes), [placed scenes](World-Partition), meshes and the
  built-in primitives, flat or smooth shaded. Window opens and closes every panel; its Profiler submenu has the
  FPS counter and the detailed statistics, followed by the Rendering Debug and Lightmap Pages windows. View > Debug View picks what the 3D view shows.
- **Panels**, dockable to the edges:
  - Tools: objects mode snapping, grid, 2D view, controls help;
  - Sky & Sun: skybox, sun, clouds;
  - Level and Materials: level editing;
  - 2D Views;
  - Hierarchy: Ctrl for multiple selection, eye icon to hide;
  - Inspector: [Static](HLOD#static), Transform, Placed Scene, Model or Mesh, Animation, Sprite, Tilemap, Terrain, Impostor, Material,
    Light, Reflection Probe, Adaptive Probe Volume, Rigid Body,
    Audio Source, Character Controller and the project's [scripts](Scripting), Add Component;
  - Assets;
  - and, closed at first: [World](World-Partition), [HLOD](HLOD), Tilemap, Terrain, Project Settings, Build Game, Scripts.
- **Asset browser**:
  - folder tree, thumbnails, search;
  - import (an image can become a Texture, a Sprite or a Skybox);
  - drag and drop from the system, into the view or the inspector;
  - rename, recycle bin, sound preview;
  - [creating assets](#creating-assets).

The view renders the way the project says: Deferred+, Forward+ or 2D (pixel perfect if the project asks
for it). Lights, reflection probes and adaptive probe volumes show as icons in the view; the selected ones
show their reach or their box (what a Scene or World volume holds).

## Creating assets

The **Create** button of the Assets panel, a right click in its empty area, or **Assets > Create**, makes a
material, a physics material, a scene or a folder. The panel's own menus create in the folder being browsed, the
menu bar in the type's default folder. A texture's context menu has **Create Material**, and the Materials panel
a **New** button.

- **Materials** (`.material`) and **physics materials** (`.physmat`) open in the **Asset Editor**, as does a
  double click on one, or Edit in the inspector. Changes show in the scene at once and are saved when the mouse
  lets go. The scene's undo doesn't cover them: **Revert** goes back to how the asset was when it was opened.
- **Using a material**: drop it on an object, on a face of an editable mesh, or in the *Asset* slot of the
  Material component. The Materials panel lists it with the textures.
- **Using a physics material**: drop it on an object (which gets a static body if it has none), or in the
  *Material* slot of its Rigid Body. A game being played keeps the values it started with.
- **Scenes** are created without being opened.

Renaming an asset doesn't change what refers to it.

## 3D view controls

| Action | Control |
| --- | --- |
| Select | Left click; Ctrl to add or remove; drag on empty space for a box selection |
| Fly (noclip) | Hold right click, then mouse and W/A/S/D + Q/E (Z/Q/S/D + A/E on AZERTY); Shift = faster; wheel = speed |
| Orbit | Alt + left drag |
| Pan | Middle drag |
| Zoom | Wheel |
| Frame the selection | F |
| Move, rotate, scale | T, R, E (physical positions) |
| Temporary snapping (objects mode) | Shift while dragging the gizmo |
| Delete, duplicate | Delete, Ctrl+D |
| Undo, redo | Ctrl+Z, Ctrl+Y (or Ctrl+Shift+Z) |
| Save | Ctrl+S |
| Play, stop | Ctrl+P |

The positional keys are grouped in `#define KEY_*` at the top of `viewport.cpp` and `level_editor.cpp` (the
character's, in `src/script/builtin/character_controller.c`).

Picking (and the highlight of what's under the mouse, every frame) casts a ray into each object's local
space: its box first, then each submesh's box (skipped if it starts behind the best hit so far), then the
triangles. A model of millions of
triangles (the [Bistro](Demo-Scenes)) only has a few submeshes' triangles tested. The hover highlight
pauses while the camera orbits, pans or flies.

## Profiler

The **Window > Profiler** menu toggles two displays, independently:

- **FPS counter**: frames per second and frame time, in the top-right corner of the 3D view.
- **Detailed statistics**: a panel with:

  | Section | Contents |
  | --- | --- |
  | Frame | Frames per second, average frame time, min and max over the last 240 frames, graph |
  | CPU | Update time (logic, physics, UI), render time (recording GPU commands), the rest of the frame (UI drawing, events, waiting for vsync), the process' CPU usage, graph |
  | GPU | Device, backend, GPU time of the frame, graph |
  | Memory | Process RAM (in use and committed), system RAM, VRAM used and budget |
  | Rendering | Draw calls, mesh draws, indirect draws, who culls (GPU or CPU), objects drawn and occluded, triangles, sun shadow casters, animated objects and their skinning, 2D / UI vertices, scene objects, resolution |

Displayed values are averaged over half a second, so they can be read.

Where the numbers come from:

- **CPU times**: measured around `editor_update()` and `editor_render()`.
- **GPU time**: `renderer_get_stats()`, from timestamp queries around each frame's command list, a frame
  or two late. Synchronous passes (shadow maps, render targets) aren't included.
- **VRAM**: DXGI's `QueryVideoMemoryInfo` on DirectX 12, VMA's budgets (with `VK_EXT_memory_budget`
  when available) on Vulkan.
- **RAM and CPU usage**: `platform_process_stats()` (`src/platforms/platforms_system.h`).

## Rendering debug

**View > Debug View** replaces the image by one of what makes it. A legend at the bottom of the view names it
and explains its colors. Stripes: that surface has no such data. Views stay on in play mode; nothing of
this is saved.

| Group | Views |
| --- | --- |
| Materials | Albedo, normals, roughness, metallic, emissive, objects (a color per object drawn) |
| Textures | Texel density: the base color's texels per pixel (red: finer than what shows, left out of memory by a game's [streaming](Asset-Streaming); blue: blurred) |
| Light | Lighting only (grey materials), indirect light, its source (realtime GI, lightmap, probes, environment), reflections, ambient occlusion, sun shadows, shadow cascades, light count |
| Lightmaps | The baked light alone, texel density (green: the project's texels per meter; blue: coarser; red: finer; the squares are the texels), pages, baked sun shadows |
| Probe volume | Its light on every surface, density, validity (red: among probes buried in geometry, where light may leak), sky share |

**Window > Rendering Debug** has the same list, and what is drawn over the scene, hidden by what's in front:

- **Adaptive probes**: the baked probes as spheres, showing their light, density, validity, sky share or sun
  visibility; the volume's bricks, a color per density.
- **Realtime GI probes**, while it runs.
- **Reflection probes**: what they captured, on mirror balls, and their boxes.
- The spheres' size, and how far probes and bricks are drawn.

**Window > Lightmap Pages** shows the pages as images: light (with its own exposure) or sun shadows, zoom, a
texel's values under the mouse. The selected object's triangles are outlined in its page (above 4000
triangles, what they span), and a button goes to that page.

The 2D render path has none of these views.

## Internals

- **3D view**: a full-screen ImGui window, transparent and always at the back.
  - ImGuizmo needs a real window's draw list, and this window also receives camera and picking input.
  - Panels dock around it, thanks to `DockSpaceOverViewport(PassthruCentralNode)`, whose central node
    lets the mouse through.
  - `DockSpaceOverViewport()` must be called **before** `Begin("##viewport")`. In the other order, the
    view covers the dockspace host and the docking targets no longer appear.
- **Camera**: framed on the dockspace's central node.
  - The perspective uses that area's aspect ratio.
  - A clip-space scale and offset then maps it to that sub-rectangle.
  - The optical center stays in the middle of the visible area, and picking, gizmo and grid stay
    consistent.
- **Picking**: the ray is transformed into each object's local space and tested against its bounding
  box. It is then tested against the triangles of a CPU copy (Möller–Trumbore), or against the faces
  for editable meshes.
- **Undo**: snapshots of the whole scene, one per gesture and at most one per frame (a scene is copied
  with `=`). Editable meshes use copy-on-write, see [Level editing](Level-Editing).
- **Play mode**: see [Physics and play mode](Physics-and-Play-Mode).
