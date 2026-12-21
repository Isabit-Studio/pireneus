# Editor

The editor (`examples/scene-editor/`) opens on a project, from the main menu or with
`--project <folder>`. It is written in simple C++, on Dear ImGui and ImGuizmo:

| File | Contents |
| --- | --- |
| `main.cpp` | Lifecycle, 3D view, camera, picking, rendering, undo, play mode, shortcuts |
| `panels.cpp` | Menus and panels: Tools, Hierarchy, Inspector, Project Settings... |
| `asset_browser.cpp` | Asset browser |
| `level_editor.cpp` | Level design tools (see [Level editing](Level-Editing)) |
| `profiler.cpp` | FPS counter and detailed statistics (see [Profiler](#profiler)) |
| `lighting.cpp` | Baked lighting: the Lighting menu, bakes, reflection probe captures (see [Baked lighting](Baked-Lighting)) |
| `editor.h` | What those files share |

## Layout

- **Menu bar**: File, Edit, View, Object, Lighting, Window, with Play, Pause and Step in the middle
  (Ctrl+P). Object adds empties, point and spot lights, reflection probes, meshes and the
  built-in primitives, flat or smooth shaded. Window opens and closes the Tools and Sky & Sun panels, and
  its Profiler submenu the FPS counter and the detailed statistics.
- **Panels**, dockable to the edges:
  - Tools: objects mode snapping, grid, 2D view, controls help;
  - Sky & Sun: skybox, sun, clouds;
  - Level and Materials: level editing;
  - 2D Views;
  - Hierarchy: Ctrl for multiple selection, eye icon to hide;
  - Inspector: Transform, Model or Mesh, Sprite, Material, Light, Reflection Probe, Rigid Body,
    Character Controller, Audio Source, Add Component;
  - Project Settings;
  - Assets.
- **Asset browser**:
  - folder tree, thumbnails, search;
  - import (an image can become a Texture, a Sprite or a Skybox);
  - drag and drop from the system, into the view or the inspector;
  - rename, recycle bin, new folder, sound preview.

The view renders the way the project says: Deferred+, Forward+ or 2D (pixel perfect if the project asks
for it). Lights and reflection probes show as icons in the view; the selected ones show their reach or
their box.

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

The positional keys are grouped in `#define KEY_*` at the top of `main.cpp` and `level_editor.cpp`.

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
  | Rendering | Draw calls, mesh draws, indirect draws, who culls (GPU or CPU), objects drawn and occluded, triangles, sun shadow casters, 2D / UI vertices, scene objects, resolution |

Displayed values are averaged over half a second, so they can be read.

Where the numbers come from:

- **CPU times**: measured around the editor's `update()` and `render()`.
- **GPU time**: `renderer_get_stats()`, from timestamp queries around each frame's command list, a frame
  or two late. Synchronous passes (shadow maps, render targets) aren't included.
- **VRAM**: DXGI's `QueryVideoMemoryInfo` on DirectX 12, VMA's budgets (with `VK_EXT_memory_budget`
  when available) on Vulkan.
- **RAM and CPU usage**: `platform_process_stats()` (`src/platforms/platforms_system.h`).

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
