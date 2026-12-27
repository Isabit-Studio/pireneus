# Linux and SteamOS

On Linux, the engine runs on SDL3 and Vulkan, like on Windows minus DirectX 12. There are two ways to
build it:

- a **native build** with the distribution's own compiler, for working on the engine;
- a **Steam Linux Runtime 4.0** build, for anything shipped through Steam (desktop Linux, SteamOS,
  Steam Deck).

Tested on CachyOS (GCC 15 and Clang, Wayland, AMD RADV) and inside Steam Linux Runtime 4.0.

## Native build

Requirements:

- **CMake 3.25** or later, and **Git** (`FetchContent`).
- **GCC** or **Clang**.
- **Make** or **Ninja**.
- To build SDL3 with every backend: the development headers of Wayland (`wayland-client`,
  `wayland-protocols`, `xkbcommon`), X11 (`libx11`, `libxext`, `libxrandr`, `libxcursor`, `libxi`...),
  PipeWire, PulseAudio, ALSA, D-Bus and libudev. SDL only loads them at runtime, but a backend whose
  headers are missing at configure time is left out of the build. Most desktop distributions already
  have them; CMake prints the list of video and audio drivers it found.
- A Vulkan 1.3 driver (Mesa RADV/ANV, NVIDIA). No Vulkan SDK is needed.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
```

```bash
cmake --build build -j
```

```bash
build/bin/Debug/pireneus-editor
```

There is no backend dialog on Linux: Vulkan is the only backend.

Slang is downloaded as a prebuilt binary, its glibc 2.27 build, so that it runs on any recent
distribution and inside the SDK container below. There is no DX12 here, so only SPIR-V is compiled.

## Steam Linux Runtime 4.0 (SteamOS, Steam Deck)

Steam runs native Linux games in a container, the **Steam Linux Runtime**: the same libraries on every
distribution, SteamOS included. **Steam Linux Runtime 4.0** (`steamrt4`, based on Debian 13) is the
one Valve recommends for new native games.

A game must be built against that runtime, inside Valve's SDK image:

- a binary built on a recent distribution may require a newer glibc or libstdc++ than the runtime's,
  and fail to start under Steam;
- the SDK has the headers of everything SDL3 can use (Wayland, X11, PipeWire...), so the build gets
  every backend.

### Building

With Docker or Podman installed:

```bash
cmake/steamrt/build-steamrt4.sh Release
```

The script:

1. runs the official image `registry.gitlab.steamos.cloud/steamrt/steamrt4/sdk` (pulled on first use);
2. configures and builds with Ninja into `build-steamrt4/`, with the files owned by the calling user.

Arguments: the configuration (`Release`, `Debug`, `RelWithDebInfo`) and, optionally, the build folder.
The `PIRENEUS_STEAMRT_IMAGE` environment variable selects another image (a pinned version, for
example `.../steamrt4/sdk:4.0.20261021.265997`).

The result is in `build-steamrt4/bin/Release/`: the programs, `shaders/` and `resources/`.

### Testing without Steam

If Steam has installed *Steam Linux Runtime 4.0* (it does so for any game that needs it, or install it
from the Library, "Tools" section), its container can run the build directly:

```bash
cd build-steamrt4/bin/Release
~/.local/share/Steam/steamapps/common/SteamLinuxRuntime_4/run -- ./pireneus-editor
```

### Shipping on Steam

1. Make the game with this build's tools (`build-steamrt4/bin/Release/pireneus-build <project>`, or the editor), and
   upload the [two files](Standalone-Games) as the Linux depot.
2. In Steamworks, add a launch option for Linux running the game's program.
3. Under *Installation > Linux Runtime*, select **Steam Linux Runtime 4.0**.

On the Steam Deck, Gamescope provides the window, and SDL picks the Wayland or X11 driver itself.

## Linux specifics

- **Paths**: user data in `~/.local/share/Pireneus/Engine/` (`SDL_GetPrefPath`), new projects in
  `~/Documents/Pireneus Projects/` (XDG `DOCUMENTS` folder).
- **Models made on Windows**: their texture paths use backslashes (`Textures\Wood.dds`) and sometimes a
  different case than the files. The model loader converts the separators, then looks up the file name
  without regard to case if it doesn't exist as written (`editor/authoring/model/model.c`).
- **Trash**: deleting an asset moves it to the
  [freedesktop.org trash](https://specifications.freedesktop.org/trash-spec/) (the one KDE Plasma,
  GNOME and the SteamOS desktop use): `~/.local/share/Trash`, or `.Trash-<uid>` at the top of another
  volume (second disk, SD card).
- **Process statistics** (profiler): `/proc/self/statm` and `getrusage`. Committed memory isn't
  reported (0).
- **File dialogs**: SDL3 uses the desktop portal (`xdg-desktop-portal`) or Zenity.
