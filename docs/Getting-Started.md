# Building and running

## Requirements

The engine builds on **Windows** (below), on **Linux**, natively or for SteamOS / the Steam Deck (see
[Linux and SteamOS](Linux)), and on **macOS** with Metal (see [macOS](macOS)).

On Windows:

- **CMake 3.25** or later.
- **Visual Studio** with the "Desktop development with C++" workload (tested with Visual Studio 2026).
  MSVC compiles both the C and the C++.
- A recent **Windows SDK** (tested with 10.0.26100), for the Direct3D 12 headers and `dxc.exe`, which
  compiles the DX12 shaders. CMake looks for `dxc.exe` in the SDK and stops with an error if it can't
  find it.
- **Git**, for `FetchContent`.
- **Ninja** (optional, required for UWP).

No Vulkan SDK is needed: the headers are downloaded, and the driver's Vulkan loader is found at
runtime. Without the SDK there are no validation layers.

## Dependencies

The first configure downloads every dependency (SDL3, SDL_image, SDL_mixer, Dear ImGui, Box2D, Box3D,
Slang...), which takes a few minutes.

- They are declared in `third-parties/CMakeLists.txt`.
- They are listed with their licenses in `third-parties.md`.

Deleting the build folder means downloading everything again.

## Desktop build

In a terminal with the MSVC environment loaded ("x64 Native Tools Command Prompt", or `vcvars64.bat`):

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

Every program is written to `build/bin/<Config>/` (here `build/bin/Debug/`), next to the compiled `shaders/`, the
`resources/`, and the `sdk/` that projects' scripts are compiled with:

| Program | |
| --- | --- |
| `pireneus-editor` | The [editor](Editor) |
| `pireneus-build` | Makes [standalone games](Standalone-Games), and compiles [scripts](Scripting), from the command line |
| `pireneus-runtime` | The standalone runtime, copied into every game. It needs a pack to run. |
| `pireneus-examples` | The [examples](Examples) |

The configuration works differently depending on the generator:

- **Visual Studio** (no `-G`): pick the configuration at build time
  (`cmake --build build --config Release`).
- **Ninja**: `--config` is ignored, so use one build folder per configuration.

### CMake options

| Option | Default | Effect |
| --- | --- | --- |
| `PIRENEUS_RENDERER` | `dx12` | Backend selected by default at startup (`vulkan` or `dx12`). Both are always compiled on Windows. On macOS, Metal unless this is `vulkan`. |
| `PIRENEUS_BUILD_EDITOR` | `ON` | Off: only the engine and the standalone runtime, with only the dependencies they need. |
| `PIRENEUS_BUILD_TESTS` | `OFF` | The tests (`tests/`), to run with `ctest`. |
| `PIRENEUS_UWP` | `OFF` | UWP build, see [UWP](UWP). |
| `PIRENEUS_SCRIPTS` | | The `Scripts` folder of a project, to link its [scripts](Scripting) into `pireneus-runtime` (UWP). Elsewhere, `pireneus-build` does it. |

In Debug, the `DEBUG` macro is defined for the whole engine, which turns `DEBUG_LOG()` on
(`src/debug.h`).

## Running

```bash
build/bin/Debug/pireneus-editor.exe
```

1. On Windows, a dialog first asks for the graphics backend. Enter, Escape or closing the dialog picks
   the default.
2. The hub opens: create or open a project.

`pireneus-examples` works the same, with a menu of [examples](Examples).

| Argument / variable | Effect |
| --- | --- |
| `pireneus-editor --project <folder>` | Opens this project directly |
| `pireneus-examples --example <id>` or `PIRENEUS_EXAMPLE=<id>` | Starts an example directly |
| `PIRENEUS_RENDERER=vulkan`, `dx12` or `metal` | Picks the backend without the dialog (handy for scripts) |

Files they write:

- Window layouts, next to the executable: `imgui_editor.ini`, `imgui_hub.ini`, and `imgui_<id>.ini` for each example.
- Recent projects are saved to `recent_projects.json`, in the user's data folder
  (`%APPDATA%\Pireneus\Engine\` on Windows, `~/.local/share/Pireneus/Engine/` on Linux).

## UWP build

See [UWP](UWP).

## Linux and SteamOS builds

See [Linux and SteamOS](Linux).
