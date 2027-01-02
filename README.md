<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="resources/logo_light.png">
    <source media="(prefers-color-scheme: light)" srcset="resources/logo_dark.png">
    <img alt="Isabit Studio" src="resources/logo_dark.png" width="220">
  </picture>
</p>

<h1 align="center">Pireneus</h1>

<p align="center">
  A 2D / 3D game engine written in <b>Orthodox C++</b>, by <b>Isabit Studio</b>.<br>
  Vulkan, DirectX 12 and Metal · Forward+ and Deferred+ · baked lighting · scene and level editor · Box2D / Box3D physics.
</p>

<p align="center">
  <picture>
    <img alt="Screenshot" src="resources/screenshot.png">
  </picture>
</p>

---

## Overview

Pireneus is a game engine written mostly in C, in the spirit of
[Orthodox C++](https://bkaradzic.github.io/posts/orthodoxc++/): simple, explicit code, with no advanced
templates, exceptions, RTTI or heavy STL. C++ is only used where a library requires it (Dear ImGui,
VMA, C++/WinRT) and for the tools.

What it includes:

- **Rendering**: a minimal RHI with three backends, **Vulkan**, **DirectX 12** and **Metal**. Those
  available on the platform are compiled into the same binary, and one is picked at startup. On top of it:
  - batched 2D rendering, with an API inspired by XNA / MonoGame, and a 2D renderer with a pixel-perfect
    mode;
  - two 3D pipelines sharing physically based materials, lighting and post-processing:
    - **Forward+**, built to rely on baked lighting: depth prepass, MSAA;
    - **Deferred+**: visibility buffer, sharp TAA, screen-space reflections, realtime ray-traced GI;
    - and in both: GPU-driven rendering with two-phase occlusion culling (Vulkan and DirectX 12),
      unlimited clustered lights with cached shadows, cascaded soft shadows, GTAO,
      procedural clouds, volumetric fog, reflection probes, bloom, tone mapping, FXAA, sharpening.
- **[Skeletal animation](docs/Animation.md)**: skinned FBX and glTF models, poses on every CPU core, skinning on the GPU or
  the CPU.
- **Baked lighting**: lightmaps on level geometry and models (path traced, several bounces) by ray tracing hardware,
  compute shaders or the CPU, bicubic filtering, static sun
  shadows, an adaptive probe volume, occlusion culling, reflection probes.
- **Shaders**: a single [Slang](https://shader-slang.org/) source for every backend (SPIR-V, DXIL and
  Metal Shading Language).
- **Platforms**: Windows (Win32 through SDL3, and UWP with a custom CoreWindow backend), Linux and
  SteamOS / Steam Deck (SDL3, Vulkan, Steam Linux Runtime 4.0), macOS on Apple silicon and Intel (SDL3,
  Metal). See [platform status](docs/Platforms-and-Input.md).
- **Content**:

  | Kind | Formats |
  | --- | --- |
  | Models | FBX, OBJ, glTF |
  | Textures | PNG, JPEG, TGA, BMP, DDS (BC1, BC3, BC5) |
  | Skies | HDR, EXR |
  | Maps | Tiled |
  | Sounds | WAV, AIFF, MP3, FLAC, Ogg |

- **Physics**: Box3D for 3D, Box2D for 2D, with a dynamic character controller.
- **[World partition](docs/World-Partition.md)**: worlds of any size, loaded around the players, with 64-bit positions; the
  same game runs as a server, without a window.
- **[HLOD](docs/HLOD.md)**: static objects, terrains and their materials, baked together on their own for what's far, or by
  hand into a model.
- **[Asset streaming](docs/Asset-Streaming.md)**: only the mips of textures and the levels of detail of meshes that show are
  in video memory, within a budget; levels are made on their own.
- **[Scripting](docs/Scripting.md)**: C or C++ in the project, for 2D and 3D alike: objects, physics, animation, camera,
  audio, input, and making the standalone game. Linked in a library or in the game's program, as the project chooses.
- **Editor**: projects, asset browser, hierarchy, inspector, gizmos, play mode, tilemap painting.
  - **[Terrain](docs/Terrain.md)**: plains, planets and floating islands, sculpted and painted in the scene, as 3D chunks.
  - **[Impostors](docs/Impostors.md)**: distant objects and whole terrains replaced by baked views of them, still lit and
    casting shadows.
  - **Level design tools (whiteboxing / greyboxing) inspired by Valve's Hammer (Source 2)**: editable
    polygon meshes, block tool, clipping tool, 2D views, "dev" textures.

- **[Standalone games](docs/Standalone-Games.md)**: one program with no editor code in it (about 4 MB), and one pack of
  assets compiled for the GPU and the engine.

The full documentation lives in [`docs/`](docs/Home.md), in GitHub Wiki format.

## Building

### Requirements (Windows)

| Tool | Version | Purpose |
| --- | --- | --- |
| [CMake](https://cmake.org/) | 3.25 or later | Project generation |
| Visual Studio (MSVC) | 2026 (tested), with the "Desktop development with C++" workload | C/C++ compiler |
| Windows SDK | Windows 11 SDK (tested with 10.0.26100) | DirectX 12 and `dxc.exe` (DX12 shader compilation) |
| Git | recent | `FetchContent` downloads the dependencies |
| Ninja | optional | Faster generator (required for UWP) |

No Vulkan SDK is needed. The Vulkan headers, volk and VMA are downloaded, and Vulkan functions are
loaded at runtime. Every dependency is fetched automatically on the first configure, which takes a few
minutes (see [third-parties.md](third-parties.md)).

### Desktop build (Win32)

From an "x64 Native Tools Command Prompt" (or after running `vcvars64.bat`):

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
```

```bash
cmake --build build
```

Ninja doesn't find the compiler by itself, neither to configure nor to build. From any other terminal, this loads the
MSVC environment first, then does both, into `build-ninja-Debug/` (or `Release`...):

```powershell
.\cmake\windows\build-ninja.bat Debug
```

The programs are written to `build/bin/Debug/`, next to their `shaders/` and `resources/` folders:

- `pireneus-editor`, the editor;
- `pireneus-build`, which makes standalone games from the command line;
- `pireneus-runtime`, the runtime those games are made of;
- `pireneus-examples`, the examples.

With the Visual Studio generator (`cmake -S . -B build`, without `-G`), pick the configuration at build time:
`cmake --build build --config Release`. The programs are then in `build/bin/Release/`.

CMake options:

| Option | Default | Effect |
| --- | --- | --- |
| `PIRENEUS_RENDERER` | `dx12` | Backend selected by default at startup (`vulkan` or `dx12`; on macOS, Metal unless `vulkan`) |
| `PIRENEUS_BUILD_EDITOR` | `ON` | Off: only the engine and the standalone runtime |
| `PIRENEUS_BUILD_TESTS` | `OFF` | The tests, to run with `ctest` |
| `PIRENEUS_UWP` | `OFF` | Universal Windows Platform build (see below) |
| `PIRENEUS_SCRIPTS` | | A project's `Scripts` folder, to link into the runtime (UWP) |

### Running

```bash
build/bin/Debug/pireneus-editor.exe
```

On Windows, a dialog first asks for the graphics backend (Enter picks the default). Then the hub opens:
create or open a project, or a demo project. **File > Build Game** turns it into a standalone game.

The **Scripting** demo (`demos/Scripting`) is a small game to try the scripting API with.

The **Bistro** demo (`demos/Bistro`) needs Amazon Lumberyard Bistro, which isn't in the repository:
download it from [NVIDIA ORCA](https://developer.nvidia.com/orca/amazon-lumberyard-bistro) and extract
`Bistro_v5_2` into `resources/3D-test/`. See [Demo scenes](docs/Demo-Scenes.md).

Options:

- `pireneus-editor --project <folder>` opens a project directly.
- `pireneus-examples --example <id>` starts an example: `hello-triangle`, `2d-test`, `pixel-perfect`,
  `forward-plus`, `deferred-plus` or `skinned-animation`.
- The `PIRENEUS_RENDERER=vulkan|dx12|metal` environment variable picks the backend without the dialog.
- The `PIRENEUS_EXAMPLE` environment variable works like `--example`.

### UWP build

In a `vcvars64` shell, in a separate build folder:

```bash
cmake -S . -B build-uwp -G Ninja -DCMAKE_BUILD_TYPE=Release -DPIRENEUS_UWP=ON
```

```bash
cmake --build build-uwp
```

Each program gets a package layout, in `build-uwp/uwp_layout/<program>`. To install it for development, turn on
Windows' "Developer Mode", then run from PowerShell:

```bash
Add-AppxPackage -Register build-uwp\uwp_layout\pireneus-editor\AppxManifest.xml
```

Details and limitations: [docs/UWP.md](docs/UWP.md).

### Linux build

With GCC or Clang, CMake 3.25+ and Git (plus the Wayland/X11/audio development headers SDL3 uses, see
[docs/Linux.md](docs/Linux.md)):

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
```

```bash
cmake --build build -j
```

```bash
build/bin/Debug/pireneus-editor
```

### SteamOS / Steam Deck build (Steam Linux Runtime 4.0)

For anything shipped through Steam, build inside Valve's Steam Linux Runtime 4.0 SDK (needs Docker or
Podman):

```bash
cmake/steamrt/build-steamrt4.sh Release
```

The tools are in `build-steamrt4/bin/Release/`: the games they make are what goes into the Linux depot. Select "Steam Linux Runtime 4.0" as
the app's Linux runtime in Steamworks. Details: [docs/Linux.md](docs/Linux.md).

### macOS build

With Xcode or its Command Line Tools (`xcode-select --install`), CMake 3.25+ and Git, on macOS 13 or
later (Apple silicon or Intel):

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
```

```bash
cmake --build build -j
```

```bash
build/bin/Release/pireneus-editor
```

The Metal backend is used, with no dialog. Details and limitations: [docs/macOS.md](docs/macOS.md).

## Repository layout

```
cmake/            Shader compilation, resource copy, UWP manifest and logos, Steam Linux Runtime build
demos/            Demo projects (their large assets are downloaded separately)
docs/             Documentation (GitHub Wiki format)
editor/           Everything that makes games: importers and baker (authoring/), asset compiler (build-tool/), editor (app/)
examples/         Small programs using the engine directly
resources/        Example assets, logos
runtime/          The standalone runtime: a game's main()
src/              The engine: what games are made of ("pireneus" static library)
third-parties/    Dependency declarations (FetchContent) and miniz
```

## License

The Pireneus source code is released under the MIT license, see [LICENSE](LICENSE).

The **Isabit Studio name and logos** (`resources/logo_light.png`, `resources/logo_dark.png`) are
**not** covered by the MIT license. They are the intellectual property of Isabit Studio, all rights
reserved.

Third-party libraries and assets keep their own licenses, listed in [third-parties.md](third-parties.md).

<p align="center">Copyright © 2025-2026 Isabit Studio</p>
