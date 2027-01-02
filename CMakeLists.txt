# 3.25 : the Steam Linux Runtime 4.0 SDK (Debian 13) ships CMake 3.31, see docs/Linux.md. Policies up to 4.0.
cmake_minimum_required(VERSION 3.25...4.0)

# macOS 13 : Metal 3, whose bindless argument buffers (gpuResourceID, gpuAddress) the Metal backend is built
# on (see src/renderer/metal). Set before project(), which reads it.
set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "Oldest macOS the build runs on")

# C++ is only needed for VulkanMemoryAllocator's implementation (vk_mem_alloc.h is a C++ library
# with a C API, see src/renderer/vulkan/vulkan_memory_allocator.cpp) ; the engine itself stays C.
project(pireneus LANGUAGES C CXX)

# On macOS, the Metal backend and the platform glue are Objective-C (src/renderer/metal, src/platforms/apple).
if(APPLE)
    enable_language(OBJC)
endif()

# A Universal Windows Platform build : a CoreWindow application running in an AppContainer, on DirectX 12
# (Vulkan doesn't exist there), packaged as MSIX. Configure it in a build directory of its own :
#     cmake -S . -B build-uwp -G Ninja -DCMAKE_BUILD_TYPE=Release -DPIRENEUS_UWP=ON
option(PIRENEUS_UWP "Build for the Universal Windows Platform" OFF)

if(PIRENEUS_UWP)
    # Static CRT : the package is self-contained, with no dependency on a VCLibs framework package.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    set(CMAKE_CXX_STANDARD 20) # C++/WinRT's coroutines, in src/platforms/uwp only
    add_compile_definitions(PIRENEUS_UWP)
endif()

# Default rendering backend, used at runtime when the PIRENEUS_RENDERER environment variable isn't
# set (both backends are compiled into the same binary on Windows and chosen at runtime via that
# environment variable, see src/renderer/renderer.c ; this CMake variable only feeds the compiled-in
# default). Non-Windows builds only ever compile Vulkan, regardless of this value.
# On macOS, Metal is the default unless this asks for Vulkan (through MoltenVK).
set(PIRENEUS_RENDERER "dx12" CACHE STRING "Default rendering backend: vulkan, dx12 (Windows only), metal (macOS only)")
set_property(CACHE PIRENEUS_RENDERER PROPERTY STRINGS vulkan dx12 metal)

# Off : only the engine and the standalone runtime (runtime/), with only what they need : no importers, no Dear ImGui,
# no shader compiler. Games are made by the editor, or by pireneus-build.
option(PIRENEUS_BUILD_EDITOR "Build the editor, the asset compiler and the examples" ON)

option(PIRENEUS_BUILD_TESTS "Build the tests (tests/), for ctest : they need the editor's importers" OFF)

# A project's scripts, linked into pireneus-runtime itself : for the platforms that games aren't made on (UWP). On the
# others, pireneus-build compiles them, see docs/Scripting.md.
set(PIRENEUS_SCRIPTS "" CACHE PATH "The Scripts folder of a project, to link into pireneus-runtime")

# Export compile commands for tools like clangd
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Every program goes to the same folder, with the shaders and resources they share. The editor finds the runtime there.
set(PIRENEUS_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin/$<CONFIG>)

include(cmake/pireneus_shaders.cmake)
include(cmake/pireneus_program.cmake)
include(cmake/pireneus_scripts.cmake)
include(cmake/pireneus_sdk.cmake)

# Include third-party libraries
add_subdirectory(third-parties)

# The engine's runtime : everything a standalone game needs, and nothing else. It knows no file format but its own
# packs' (src/assets/pak.h) : importing, baking and editing are editor/authoring's.
add_library(pireneus STATIC
    src/renderer/renderer.c
    src/renderer/sprite_batch.c
    src/renderer/render3d/render3d.c
    src/renderer/render3d/forward_plus.c
    src/renderer/render3d/deferred_plus.c
    src/renderer/render3d/render3d_lights.c
    src/renderer/render3d/render3d_gi.c
    src/renderer/render3d/render3d_crowd.c
    src/renderer/render3d/render3d_culling.c
    src/renderer/render3d/render3d_skinning.c
    src/renderer/render3d/environment.c
    src/renderer/render2d/render2d.c
    src/bake/bake_data.c
    src/hlod/hlod_data.c
    src/impostor/impostor.c
    src/assets/assets.c
    src/assets/pak.c
    src/assets/pak_stream.c
    src/audio/audio.c
    src/physics/physics.c
    src/physics/physics_terrain.c
    src/project/project_settings.c
    src/scene/scene.c
    src/scene/scene_view.c
    src/scene/scene_render.c
    src/scene/scene_lighting.c
    src/scene/scene_hlod.c
    src/scene/scene_detail.c
    src/scene/scene_tilemap.c
    src/scene/scene_vegetation.c
    src/scene/scene_terrain.c
    src/scene/scene_impostor.c
    src/scene/scene_runtime.c
    src/scene/scene_streaming.c
    src/scene/scene_animation.c
    src/script/script_registry.c
    src/script/script_runtime.c
    src/script/script_engine.c
    src/script/builtin/character_controller.c
    src/streaming/asset_streaming.c
    src/streaming/stream_plan.c
    src/terrain/terrain.c
    src/terrain/terrain_mesh.c
    src/terrain/terrain_plants.c
    src/world/world_partition.c
    src/tiled/tiled_map.c
    src/tiled/tiled_map_render.c
    src/animation/animation.c
    src/jobs/jobs.c
    src/platforms/platforms_system.c
)

target_include_directories(pireneus PUBLIC ${PIRENEUS_THIRDPARTIES_INCLUDES} src)
target_link_libraries(pireneus PUBLIC SDL3-static SDL3_mixer::SDL3_mixer box2d box3d PRIVATE lz4)

# The engine's own scripts are written like a project's.
set_source_files_properties(src/script/builtin/character_controller.c PROPERTIES INCLUDE_DIRECTORIES ${CMAKE_SOURCE_DIR}/src/script)

# Enables DEBUG_LOG() (see src/debug.h) throughout the engine and the examples, in Debug builds only.
target_compile_definitions(pireneus PUBLIC $<$<CONFIG:Debug>:DEBUG>)

# Vulkan compiles everywhere but UWP (source-only headers, functions loaded at runtime by volk, memory
# managed by VMA, see src/renderer/vulkan ; on macOS, it needs MoltenVK at runtime). DX12 only compiles on
# Windows, where d3d12.h/dxgi1_6.h and the d3d12/dxgi/dxguid import libs exist, and Metal only on macOS.
# They, plus src/renderer/renderer.c (the runtime dispatch layer), are compiled into the same binary :
# PIRENEUS_RENDERER above only picks the default.

if(PIRENEUS_UWP)
    target_sources(pireneus PRIVATE src/platforms/uwp/uwp_platform.cpp src/platforms/uwp/uwp_audio.cpp)
    target_link_libraries(pireneus PUBLIC WindowsApp xaudio2)
    set_source_files_properties(src/platforms/uwp/uwp_platform.cpp PROPERTIES COMPILE_OPTIONS "/EHsc;/await:strict")
else()
    target_sources(pireneus PRIVATE
        src/platforms/sdl/sdl_platform_window.c
        src/platforms/sdl/sdl_platform_input.c
        src/platforms/sdl/sdl_platform_paths.c
        src/renderer/vulkan/vulkan_renderer.c
        src/renderer/vulkan/vulkan_memory_allocator.cpp
    )
    target_link_libraries(pireneus PUBLIC Vulkan-Headers PRIVATE volk vma)
endif()

if(WIN32)
    target_sources(pireneus PRIVATE src/renderer/dx12/dx12_renderer.c src/renderer/dx12/dx12_pool.c)
    target_link_libraries(pireneus PUBLIC d3d12 dxgi dxguid)
elseif(APPLE)
    # Metal (macOS only), in Objective-C without ARC : Metal objects are held in C structs and released
    # explicitly, as the other backends do with their handles.
    target_sources(pireneus PRIVATE src/renderer/metal/metal_renderer.m src/platforms/apple/apple_platform.m)
    set_source_files_properties(src/renderer/metal/metal_renderer.m src/platforms/apple/apple_platform.m
        PROPERTIES COMPILE_OPTIONS "-fno-objc-arc")
    target_link_libraries(pireneus PUBLIC "-framework Metal" "-framework QuartzCore" "-framework Foundation")
elseif(PIRENEUS_RENDERER STREQUAL "dx12")
    message(WARNING "PIRENEUS_RENDERER default is 'dx12' but DX12 isn't available on this platform; the runtime default will fall back to Vulkan.")
endif()

if(WIN32)
    target_compile_definitions(pireneus PRIVATE PIRENEUS_DEFAULT_RENDERER="${PIRENEUS_RENDERER}")
elseif(APPLE AND PIRENEUS_RENDERER STREQUAL "vulkan")
    target_compile_definitions(pireneus PRIVATE PIRENEUS_DEFAULT_RENDERER="vulkan")
elseif(APPLE)
    target_compile_definitions(pireneus PRIVATE PIRENEUS_DEFAULT_RENDERER="metal")
else()
    target_compile_definitions(pireneus PRIVATE PIRENEUS_DEFAULT_RENDERER="vulkan")
endif()

# What standalone games are made of : this program, and a pack.
add_subdirectory(runtime)

if(PIRENEUS_BUILD_EDITOR)
    pireneus_compile_shaders()
    add_subdirectory(editor)
    add_subdirectory(examples)

    if(PIRENEUS_BUILD_TESTS)
        enable_testing()
        add_subdirectory(tests)
    endif()
endif()
