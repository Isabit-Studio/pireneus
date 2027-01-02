# Compiles the engine's shared Slang shader sources (src/renderer/shaders/*.slang) once, to
# ${CMAKE_BINARY_DIR}/shaders. The editor and the examples get them next to them (pireneus_add_resources(), in
# cmake/pireneus_program.cmake) ; standalone games, in their pack, from there (editor/build-tool).
#
# Each entry point of each source is compiled twice, from the same .slang file :
# - SPIR-V (Vulkan) : Slang's own backend, generated directly from its IR, no extra dependency.
# - DXIL (DX12, Windows only) : Slang transpiles to HLSL text (its own backend, no dxc/dxcompiler.dll involved at
#   this step), then dxc.exe (located from the Windows SDK) compiles that generated HLSL to DXIL —
#   Slang's release doesn't bundle dxcompiler.dll, so its own DXIL backend isn't used.
# - Metal Shading Language (Metal, macOS only) : Slang's own backend, with PIRENEUS_METAL defined (the
#   bindless tables become argument buffers, see render3d_common.slang). Shipped as source and compiled by
#   the driver at runtime (src/renderer/metal/metal_renderer.m), which caches the result : no dependency on
#   Xcode's optional Metal Toolchain, which the offline `metal` compiler needs.

# One shader entry point : "<source>,<entry point>,<stage>,<spv output name>,<dxc profile>,<cso output name>".
# The output names are what vulkan_renderer.c / dx12_renderer.c load at runtime ; metal_renderer.m loads
# <spv output name without .spv>.metal.
set(PIRENEUS_SHADER_ENTRY_POINTS
    "sprite.slang,vertexMain,vertex,sprite.vert.spv,vs_6_0,sprite_vs.cso"
    "sprite.slang,fragmentMain,fragment,sprite.frag.spv,ps_6_0,sprite_ps.cso"
    "render3d.slang,r3ShadowVs,vertex,r3_shadow_vs.spv,vs_6_0,r3_shadow_vs.cso"
    "render3d.slang,r3ShadowMaskedVs,vertex,r3_shadow_masked_vs.spv,vs_6_0,r3_shadow_masked_vs.cso"
    "render3d.slang,r3ShadowMaskedPs,fragment,r3_shadow_masked_ps.spv,ps_6_0,r3_shadow_masked_ps.cso"
    "render3d.slang,r3LocalShadowVs,vertex,r3_local_shadow_vs.spv,vs_6_0,r3_local_shadow_vs.cso"
    "render3d.slang,r3LocalShadowMaskedVs,vertex,r3_local_shadow_masked_vs.spv,vs_6_0,r3_local_shadow_masked_vs.cso"
    "render3d.slang,r3ClearDepthVs,vertex,r3_clear_depth_vs.spv,vs_6_0,r3_clear_depth_vs.cso"
    "render3d.slang,r3GeometryVs,vertex,r3_geometry_vs.spv,vs_6_0,r3_geometry_vs.cso"
    "render3d.slang,r3ScreenVs,vertex,r3_screen_vs.spv,vs_6_0,r3_screen_vs.cso"
    "render3d.slang,r3SkyVs,vertex,r3_sky_vs.spv,vs_6_0,r3_sky_vs.cso"
    "render3d.slang,r3SkyPs,fragment,r3_sky_ps.spv,ps_6_0,r3_sky_ps.cso"
    "render3d.slang,r3ResolveDepthPs,fragment,r3_resolve_depth_ps.spv,ps_6_0,r3_resolve_depth_ps.cso"
    "render3d.slang,r3ResolveColorPs,fragment,r3_resolve_color_ps.spv,ps_6_0,r3_resolve_color_ps.cso"
    "render3d.slang,r3AoPs,fragment,r3_ao_ps.spv,ps_6_0,r3_ao_ps.cso"
    "render3d.slang,r3AoBlurPs,fragment,r3_ao_blur_ps.spv,ps_6_0,r3_ao_blur_ps.cso"
    "render3d.slang,r3BloomDownPs,fragment,r3_bloom_down_ps.spv,ps_6_0,r3_bloom_down_ps.cso"
    "render3d.slang,r3BloomUpPs,fragment,r3_bloom_up_ps.spv,ps_6_0,r3_bloom_up_ps.cso"
    "render3d.slang,r3TonemapPs,fragment,r3_tonemap_ps.spv,ps_6_0,r3_tonemap_ps.cso"
    "render3d.slang,r3FxaaPs,fragment,r3_fxaa_ps.spv,ps_6_0,r3_fxaa_ps.cso"
    "render3d.slang,r3TaaPs,fragment,r3_taa_ps.spv,ps_6_0,r3_taa_ps.cso"
    "render3d.slang,r3VolumetricsPs,fragment,r3_volumetrics_ps.spv,ps_6_0,r3_volumetrics_ps.cso"
    "render3d.slang,r3VolumetricsCompositePs,fragment,r3_volumetrics_composite_ps.spv,ps_6_0,r3_volumetrics_composite_ps.cso"
    "render3d.slang,r3SharpenPs,fragment,r3_sharpen_ps.spv,ps_6_0,r3_sharpen_ps.cso"
    "gpu_culling.slang,r3CullCs,compute,r3_cull_cs.spv,cs_6_0,r3_cull_cs.cso"
    "gpu_culling.slang,r3CullResetCs,compute,r3_cull_reset_cs.spv,cs_6_0,r3_cull_reset_cs.cso"
    "gpu_culling.slang,r3PyramidDepthCs,compute,r3_pyramid_depth_cs.spv,cs_6_0,r3_pyramid_depth_cs.cso"
    "gpu_culling.slang,r3PyramidDepthMsCs,compute,r3_pyramid_depth_ms_cs.spv,cs_6_0,r3_pyramid_depth_ms_cs.cso"
    "gpu_culling.slang,r3PyramidReduceCs,compute,r3_pyramid_reduce_cs.spv,cs_6_0,r3_pyramid_reduce_cs.cso"
    "skinning.slang,r3SkinCs,compute,r3_skin_cs.spv,cs_6_0,r3_skin_cs.cso"
    "lightmapper.slang,lmTexelsCs,compute,lm_texels_cs.spv,cs_6_0,lm_texels_cs.cso"
    "lightmapper.slang,lmPlaceProbesCs,compute,lm_place_probes_cs.spv,cs_6_0,lm_place_probes_cs.cso"
    "lightmapper.slang,lmProbesCs,compute,lm_probes_cs.spv,cs_6_0,lm_probes_cs.cso"
    "lightmapper_rt.slang,lmTexelsCs,compute,lm_texels_rt_cs.spv,cs_6_5,lm_texels_rt_cs.cso"
    "lightmapper_rt.slang,lmPlaceProbesCs,compute,lm_place_probes_rt_cs.spv,cs_6_5,lm_place_probes_rt_cs.cso"
    "lightmapper_rt.slang,lmProbesCs,compute,lm_probes_rt_cs.spv,cs_6_5,lm_probes_rt_cs.cso"
    "realtime_gi.slang,r3GiTracePs,fragment,r3_gi_trace_ps.spv,ps_6_5,r3_gi_trace_ps.cso"
    "realtime_gi.slang,r3GiUpdatePs,fragment,r3_gi_update_ps.spv,ps_6_5,r3_gi_update_ps.cso"
    "forward_plus.slang,fpForwardVs,vertex,fp_forward_vs.spv,vs_6_0,fp_forward_vs.cso"
    "forward_plus.slang,fpDepthMaskedPs,fragment,fp_depth_masked_ps.spv,ps_6_0,fp_depth_masked_ps.cso"
    "forward_plus.slang,fpDepthImpostorPs,fragment,fp_depth_impostor_ps.spv,ps_6_0,fp_depth_impostor_ps.cso"
    "forward_plus.slang,fpForwardImpostorPs,fragment,fp_forward_impostor_ps.spv,ps_6_0,fp_forward_impostor_ps.cso"
    "forward_plus.slang,fpDebugImpostorPs,fragment,fp_debug_impostor_ps.spv,ps_6_0,fp_debug_impostor_ps.cso"
    "forward_plus.slang,fpForwardPs,fragment,fp_forward_ps.spv,ps_6_0,fp_forward_ps.cso"
    "forward_plus.slang,fpDebugPs,fragment,fp_debug_ps.spv,ps_6_0,fp_debug_ps.cso"
    "deferred_plus.slang,dpVisibilityPs,fragment,dp_visibility_ps.spv,ps_6_0,dp_visibility_ps.cso"
    "deferred_plus.slang,dpVisibilityImpostorPs,fragment,dp_visibility_impostor_ps.spv,ps_6_0,dp_visibility_impostor_ps.cso"
    "deferred_plus.slang,dpShadePs,fragment,dp_shade_ps.spv,ps_6_0,dp_shade_ps.cso"
    "deferred_plus.slang,dpDebugPs,fragment,dp_debug_ps.spv,ps_6_0,dp_debug_ps.cso"
    "deferred_plus.slang,dpShadeSurfacePs,fragment,dp_shade_surface_ps.spv,ps_6_0,dp_shade_surface_ps.cso"
    "deferred_plus.slang,dpReflectionsPs,fragment,dp_reflections_ps.spv,ps_6_0,dp_reflections_ps.cso"
    "deferred_plus.slang,dpCompositePs,fragment,dp_composite_ps.spv,ps_6_0,dp_composite_ps.cso"
    "impostor.slang,r3ImpostorVs,vertex,r3_impostor_vs.spv,vs_6_0,r3_impostor_vs.cso"
    "impostor.slang,r3ImpostorShadowVs,vertex,r3_impostor_shadow_vs.spv,vs_6_0,r3_impostor_shadow_vs.cso"
    "impostor.slang,r3ImpostorShadowPs,fragment,r3_impostor_shadow_ps.spv,ps_6_0,r3_impostor_shadow_ps.cso"
    "impostor.slang,r3ImpostorLocalShadowVs,vertex,r3_impostor_local_shadow_vs.spv,vs_6_0,r3_impostor_local_shadow_vs.cso"
    "impostor.slang,r3ImpostorLocalShadowPs,fragment,r3_impostor_local_shadow_ps.spv,ps_6_0,r3_impostor_local_shadow_ps.cso"
    "impostor.slang,ipCaptureVs,vertex,ip_capture_vs.spv,vs_6_0,ip_capture_vs.cso"
    "impostor.slang,ipCapturePs,fragment,ip_capture_ps.spv,ps_6_0,ip_capture_ps.cso"
    "impostor.slang,ipStorePs,fragment,ip_store_ps.spv,ps_6_0,ip_store_ps.cso"
    "impostor.slang,ipStoreEmissivePs,fragment,ip_store_emissive_ps.spv,ps_6_0,ip_store_emissive_ps.cso"
    "debug_overlay.slang,dbgProbeVs,vertex,dbg_probe_vs.spv,vs_6_0,dbg_probe_vs.cso"
    "debug_overlay.slang,dbgProbePs,fragment,dbg_probe_ps.spv,ps_6_0,dbg_probe_ps.cso"
    "debug_overlay.slang,dbgBoxVs,vertex,dbg_box_vs.spv,vs_6_0,dbg_box_vs.cso"
    "debug_overlay.slang,dbgBoxPs,fragment,dbg_box_ps.spv,ps_6_0,dbg_box_ps.cso"
)

function(pireneus_compile_shaders)
    set(shader_binary_dir ${CMAKE_BINARY_DIR}/shaders)
    set(shader_source_dir ${CMAKE_SOURCE_DIR}/src/renderer/shaders)

    # Sources #include each other (render3d_common.slang) : any change rebuilds every entry point.
    file(GLOB shader_sources CONFIGURE_DEPENDS ${shader_source_dir}/*.slang)
    set(generated_dir ${CMAKE_BINARY_DIR}/generated_shaders)
    set(outputs "")

    # Slang is fetched for Windows, Linux and macOS (see third-parties/CMakeLists.txt). SPIR-V is compiled
    # everywhere ; DXIL only on Windows, the one platform with DX12 (and dxc) ; MSL only on macOS.
    if(NOT PIRENEUS_SLANGC_EXECUTABLE)
        message(WARNING "No Slang compiler for this platform (see third-parties/CMakeLists.txt) : the build will have no compiled shaders.")
        add_custom_target(pireneus_shaders COMMAND ${CMAKE_COMMAND} -E make_directory ${shader_binary_dir})
        return()
    endif()

    set(slangc_executable ${PIRENEUS_SLANGC_EXECUTABLE})

    if(WIN32)
        file(GLOB dxc_candidates "$ENV{WindowsSdkDir}bin/*/x64/dxc.exe")
        if(NOT dxc_candidates)
            file(GLOB dxc_candidates "C:/Program Files (x86)/Windows Kits/10/bin/*/x64/dxc.exe")
        endif()
        if(NOT dxc_candidates)
            message(FATAL_ERROR "Could not find dxc.exe (DirectX Shader Compiler) from the Windows SDK.")
        endif()
        list(SORT dxc_candidates)
        list(GET dxc_candidates -1 dxc_executable)
        message(STATUS "Using dxc: ${dxc_executable}")
    endif()

    foreach(entry ${PIRENEUS_SHADER_ENTRY_POINTS})
        string(REPLACE "," ";" entry "${entry}")
        list(GET entry 0 source_name)
        list(GET entry 1 entry_point)
        list(GET entry 2 stage)
        list(GET entry 3 spv_name)
        list(GET entry 4 dxc_profile)
        list(GET entry 5 cso_name)

        set(shader_source ${shader_source_dir}/${source_name})

        # SPIR-V (Vulkan)
        set(spv_output ${shader_binary_dir}/${spv_name})

        add_custom_command(
            OUTPUT ${spv_output}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${shader_binary_dir}
            COMMAND ${slangc_executable} ${shader_source} -entry ${entry_point} -stage ${stage} -target spirv -profile spirv_1_5 -warnings-disable 41012 -o ${spv_output}
            DEPENDS ${shader_sources}
            VERBATIM
        )

        list(APPEND outputs ${spv_output})

        # Metal Shading Language source : Metal, macOS only. Its backend has no compute yet (gpu_driven_supported()).
        if(APPLE AND NOT stage STREQUAL "compute")
            string(REGEX REPLACE "\\.spv$" ".metal" metal_name ${spv_name})
            set(metal_output ${shader_binary_dir}/${metal_name})

            add_custom_command(
                OUTPUT ${metal_output}
                COMMAND ${CMAKE_COMMAND} -E make_directory ${shader_binary_dir}
                COMMAND ${slangc_executable} ${shader_source} -D PIRENEUS_METAL -entry ${entry_point} -stage ${stage} -target metal -o ${metal_output}
                DEPENDS ${shader_sources}
                VERBATIM
            )

            list(APPEND outputs ${metal_output})
        endif()

        # HLSL text (Slang), then DXIL (dxc) : DX12, Windows only.
        if(NOT WIN32)
            continue()
        endif()

        get_filename_component(cso_base ${cso_name} NAME_WE)
        set(generated_hlsl ${generated_dir}/${cso_base}.gen.hlsl)
        set(cso_output ${shader_binary_dir}/${cso_name})

        add_custom_command(
            OUTPUT ${generated_hlsl}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${generated_dir}
            COMMAND ${slangc_executable} ${shader_source} -D PIRENEUS_HLSL -entry ${entry_point} -stage ${stage} -target hlsl -o ${generated_hlsl}
            DEPENDS ${shader_sources}
            VERBATIM
        )

        add_custom_command(
            OUTPUT ${cso_output}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${shader_binary_dir}
            COMMAND ${dxc_executable} -T ${dxc_profile} -E ${entry_point} ${generated_hlsl} -Fo ${cso_output}
            DEPENDS ${generated_hlsl}
            VERBATIM
        )

        list(APPEND outputs ${cso_output})
    endforeach()

    add_custom_target(pireneus_shaders DEPENDS ${outputs})
endfunction()
