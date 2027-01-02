# Everything that makes games, and that games don't have.

# Importing, editing and compiling the content of games : plain C, with no user interface and no need for a GPU. Its
# folders mirror src/'s, and include paths look into both.
add_library(pireneus_authoring STATIC
    authoring/json/json.c
    authoring/project/project.c
    authoring/scene/scene_file.c
    authoring/script/script_project.c
    authoring/terrain/terrain_bake.c
    authoring/terrain/terrain_file.c
    authoring/terrain/terrain_generate.c
    authoring/tiled/tiled_map_file.c
    authoring/assets/asset_database.c
    authoring/assets/asset_thumbnails.c
    authoring/assets/builtin_materials.c
    authoring/assets/hdr_image.c
    authoring/assets/image_file.c
    authoring/assets/material_file.c
    authoring/assets/tinyexr_impl.cpp
    authoring/detail/mesh_detail_build.c
    authoring/detail/mesh_simplify.c
    authoring/model/model.c
    authoring/model/model_material.c
    authoring/model/model_rig.c
    authoring/meshedit/edit_mesh.c
    authoring/meshedit/edit_mesh_geometry.c
    authoring/meshedit/edit_mesh_gpu.c
    authoring/physics/collision_cook.c
    authoring/bake/bake.c
    authoring/bake/bake_gpu.c
    authoring/bake/bake_crowd.c
    authoring/bake/bake_file.c
    authoring/impostor/impostor_build.c
    authoring/impostor/impostor_capture.c
    authoring/render/backend_choice.c
    authoring/render/block_compression.c
    authoring/render/environment_build.c
    authoring/render/pbr_texture.c
    authoring/render/render3d_debug.c
    authoring/render/texture_compiler.c
    authoring/proxy/proxy_bake.c
    authoring/proxy/proxy_export.c
    authoring/proxy/proxy_object.c
    authoring/proxy/proxy_bvh.c
    authoring/proxy/proxy_scene.c
    authoring/proxy/proxy_simplify.c
    authoring/proxy/proxy_terrain.c
    authoring/proxy/proxy_texture.c
    authoring/proxy/proxy_unwrap.c
    authoring/hlod/hlod_build.c
    authoring/hlod/hlod_file.c
    authoring/hlod/hlod_scene.c
    authoring/world/world_build.c
)
target_include_directories(pireneus_authoring PUBLIC authoring)
target_link_libraries(pireneus_authoring PUBLIC pireneus PRIVATE SDL3_image::SDL3_image ufbx cgltf tinyexr miniz stb lz4hc)
target_compile_definitions(pireneus_authoring PRIVATE PIRENEUS_CONFIGURATION="$<CONFIG>")

# Dear ImGui, on the engine's renderer. Shared with the examples.
add_library(pireneus_imgui STATIC imgui/pireneus_imgui.cpp)
target_include_directories(pireneus_imgui PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(pireneus_imgui PUBLIC pireneus imgui)

# The editor itself.
add_executable(pireneus-editor
    app/main.cpp
    app/hub.cpp
    app/editor.cpp
    app/menu_bar.cpp
    app/scene_edit.cpp
    app/scene_files.cpp
    app/picking.cpp
    app/viewport.cpp
    app/play_mode.cpp
    app/hierarchy.cpp
    app/inspector.cpp
    app/environment_panel.cpp
    app/world.cpp
    app/tools_panel.cpp
    app/project_settings_panel.cpp
    app/asset_browser.cpp
    app/asset_editor.cpp
    app/level_editor.cpp
    app/tilemap_editor.cpp
    app/terrain_editor.cpp
    app/impostors.cpp
    app/lighting.cpp
    app/hlod.cpp
    app/bake_selection.cpp
    app/build_game.cpp
    app/script_component.cpp
    app/scripts.cpp
    app/tool_process.cpp
    app/profiler.cpp
    app/render_debug.cpp
)
target_link_libraries(pireneus-editor PRIVATE pireneus_authoring pireneus_imgui imguizmo)
pireneus_program(pireneus-editor)
pireneus_add_resources()
add_dependencies(pireneus-editor pireneus_resources)

# The demo projects (demos/) are opened where they are, in the source tree : their assets are large.
if(NOT PIRENEUS_UWP)
    target_compile_definitions(pireneus-editor PRIVATE PIRENEUS_DEMOS_DIRECTORY="${CMAKE_SOURCE_DIR}/demos/")

    # The asset compiler, that makes standalone games : run by the editor's "Build Game", or by scripts.
    add_executable(pireneus-build
        build-tool/main.c
        build-tool/game_compiler.c
        build-tool/pak_writer.c
        build-tool/script_compiler.c
    )
    target_link_libraries(pireneus-build PRIVATE pireneus_authoring lz4hc)
    pireneus_program(pireneus-build)
    pireneus_add_sdk()
    add_dependencies(pireneus-build pireneus_resources pireneus-runtime pireneus_sdk)

    # What it compiles scripts with : the same tools as the engine's.
    target_compile_definitions(pireneus-build PRIVATE
        PIRENEUS_CONFIGURATION="$<CONFIG>"
        PIRENEUS_CMAKE_COMMAND="${CMAKE_COMMAND}"
        PIRENEUS_CMAKE_GENERATOR="${CMAKE_GENERATOR}"
        PIRENEUS_CMAKE_MAKE_PROGRAM="${CMAKE_MAKE_PROGRAM}"
        PIRENEUS_C_COMPILER="${CMAKE_C_COMPILER}"
        PIRENEUS_CXX_COMPILER="${CMAKE_CXX_COMPILER}"
    )
    add_dependencies(pireneus-editor pireneus-build)
endif()

pireneus_uwp_layout(pireneus-editor Pireneus.Editor "Pireneus Editor" shaders resources)
