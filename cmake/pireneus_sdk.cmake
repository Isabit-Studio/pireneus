# The SDK : what compiles a project's scripts (cmake/sdk), in a folder of its own next to the tools. Headers for their
# library, and the engine's own libraries for games that have their scripts linked in. It stands on its own : it can
# be moved with the tools, away from the engine's sources and build.

# Everything TARGET links with, recursively, itself included : the names of static libraries' targets, then what the
# system has.
function(pireneus_link_closure TARGET OUT_TARGETS OUT_SYSTEM)
    set(pending ${TARGET})
    set(targets "")
    set(system "")
    set(seen "")

    while(pending)
        list(POP_FRONT pending item)

        # What tells apart how it's used, around a name.
        while(item MATCHES "^\\$<(LINK_ONLY|TARGET_NAME|BUILD_INTERFACE|BUILD_LOCAL_INTERFACE):(.*)>$")
            set(item "${CMAKE_MATCH_2}")
        endwhile()

        if(item MATCHES "^\\$<LINK_LIBRARY:(WEAK_)?FRAMEWORK,(.*)>$")
            string(TOLOWER "${CMAKE_MATCH_1}" weak)
            list(APPEND system "-Wl,-${weak}framework,${CMAKE_MATCH_2}")
        elseif(TARGET ${item})
            get_target_property(aliased ${item} ALIASED_TARGET)

            if(aliased)
                set(item ${aliased})
            endif()

            if(item IN_LIST seen)
                continue()
            endif()

            get_target_property(type ${item} TYPE)
            get_target_property(libraries ${item} INTERFACE_LINK_LIBRARIES)
            get_target_property(options ${item} INTERFACE_LINK_OPTIONS)
            list(APPEND seen ${item})

            if(type STREQUAL "STATIC_LIBRARY")
                list(APPEND targets ${item})
            elseif(NOT type STREQUAL "INTERFACE_LIBRARY")
                list(APPEND system "$<TARGET_LINKER_FILE:${item}>")
            endif()

            if(libraries)
                list(APPEND pending ${libraries})
            endif()

            if(options)
                list(APPEND system ${options})
            endif()
        elseif(NOT item MATCHES "^::@" AND NOT item MATCHES "^\\$<INSTALL_INTERFACE:")
            list(APPEND system "${item}")
        endif()
    endwhile()

    list(REMOVE_DUPLICATES system)
    set(${OUT_TARGETS} "${targets}" PARENT_SCOPE)
    set(${OUT_SYSTEM} "${system}" PARENT_SCOPE)
endfunction()

function(pireneus_add_sdk)
    set(sdk ${PIRENEUS_OUTPUT_DIRECTORY}/sdk)
    pireneus_link_closure(pireneus_game targets system)
    set(files "")
    set(libraries "")

    foreach(target ${targets})
        list(APPEND files $<TARGET_FILE:${target}>)
        string(APPEND libraries "    \"\${CMAKE_CURRENT_LIST_DIR}/lib/$<TARGET_FILE_NAME:${target}>\"\n")
    endforeach()

    # They need each other, in no particular order : GNU's linker has to be told.
    if(UNIX AND NOT APPLE)
        set(libraries "    -Wl,--start-group\n${libraries}    -Wl,--end-group\n")
    endif()

    foreach(library ${system})
        string(APPEND libraries "    \"${library}\"\n")
    endforeach()

    # As for pireneus-runtime (runtime/CMakeLists.txt, cmake/pireneus_program.cmake).
    set(options "")

    if(MSVC)
        # The engine's libraries don't come with their debug information.
        set(options "/IGNORE:4099 $<$<NOT:$<CONFIG:Debug>>:/SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup>")
    elseif(APPLE)
        set(options "-Wl,-sectcreate,__TEXT,__info_plist,\${CMAKE_CURRENT_LIST_DIR}/Info.plist $<$<NOT:$<CONFIG:Debug>>:-Wl,-dead_strip>")
    else()
        set(options "$<$<NOT:$<CONFIG:Debug>>:-Wl,--gc-sections>")
    endif()

    file(GENERATE OUTPUT ${sdk}/sdk_config.cmake CONTENT "# Written by cmake/pireneus_sdk.cmake : what the engine was built with.

set(PIRENEUS_SDK_LIBRARIES
${libraries})

set(PIRENEUS_SDK_LINK_OPTIONS ${options})
")

    set(headers
        script/pireneus_script.h
        math/math3d.h
        math/world_position.h
        physics/physics_body.h
        platforms/platforms_scancodes.h
        scene/scene.h
        scene/scene_view.h
        terrain/terrain.h
    )
    set(copies "")

    foreach(header ${headers})
        get_filename_component(folder ${header} DIRECTORY)
        list(APPEND copies COMMAND ${CMAKE_COMMAND} -E make_directory ${sdk}/include/${folder})
        list(APPEND copies COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_SOURCE_DIR}/src/${header} ${sdk}/include/${folder}/)
    endforeach()

    if(APPLE)
        set(PIRENEUS_PROGRAM game)
        configure_file(${CMAKE_SOURCE_DIR}/cmake/macos/Info.plist ${CMAKE_BINARY_DIR}/generated/game-Info.plist @ONLY)
        list(APPEND copies COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_BINARY_DIR}/generated/game-Info.plist ${sdk}/Info.plist)
    endif()

    # The character controller is a template as well : the one the engine has built in.
    file(GLOB templates CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/cmake/sdk/templates/*)
    list(APPEND templates ${CMAKE_SOURCE_DIR}/src/script/builtin/character_controller.c)

    add_custom_target(pireneus_sdk ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory ${sdk}/lib ${sdk}/templates
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${files} ${sdk}/lib/
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${templates} ${sdk}/templates/
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_SOURCE_DIR}/cmake/sdk/CMakeLists.txt ${CMAKE_SOURCE_DIR}/cmake/pireneus_scripts.cmake ${sdk}/
        ${copies}
        COMMENT "Preparing the scripts' SDK"
        VERBATIM
    )
    add_dependencies(pireneus_sdk ${targets})
endfunction()
