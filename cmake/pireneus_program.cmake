# What every program of the project has in common : where it goes, and how each platform wants it packaged.

set(PIRENEUS_UWP_PUBLISHER "CN=Pireneus" CACHE STRING "The UWP packages' publisher : the subject of the certificate that signs them")

function(pireneus_program TARGET)
    set_target_properties(${TARGET} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PIRENEUS_OUTPUT_DIRECTORY})

    # On macOS : an Info.plist embedded in the executable, mostly so that SDL_GetBasePath() is its folder (see
    # cmake/macos/Info.plist).
    if(APPLE)
        set(PIRENEUS_PROGRAM ${TARGET})
        set(plist ${CMAKE_BINARY_DIR}/generated/${TARGET}-Info.plist)
        configure_file(${CMAKE_SOURCE_DIR}/cmake/macos/Info.plist ${plist} @ONLY)
        target_link_options(${TARGET} PRIVATE -sectcreate __TEXT __info_plist ${plist})
        set_property(TARGET ${TARGET} APPEND PROPERTY LINK_DEPENDS ${plist})
    endif()

    # On UWP : an AppContainer executable.
    if(PIRENEUS_UWP)
        set_target_properties(${TARGET} PROPERTIES WIN32_EXECUTABLE TRUE)
        target_link_options(${TARGET} PRIVATE /APPCONTAINER /ENTRY:wWinMainCRTStartup)
    endif()
endfunction()

# The shaders and resources that the editor, its tools and the examples load at runtime, next to them : once for all, they
# share a folder. Also the Lucide icon font (+ its ISC license notice).
function(pireneus_add_resources)
    add_custom_target(pireneus_resources ALL
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_BINARY_DIR}/shaders ${PIRENEUS_OUTPUT_DIRECTORY}/shaders
        COMMAND ${CMAKE_COMMAND} -DSOURCE=${CMAKE_SOURCE_DIR}/resources -DDESTINATION=${PIRENEUS_OUTPUT_DIRECTORY}/resources
            -P ${CMAKE_SOURCE_DIR}/cmake/copy_resources.cmake
        COMMAND ${CMAKE_COMMAND} -E make_directory ${PIRENEUS_OUTPUT_DIRECTORY}/resources/fonts
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${PIRENEUS_LUCIDE_FONT} ${PIRENEUS_OUTPUT_DIRECTORY}/resources/fonts/lucide.ttf
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${PIRENEUS_LUCIDE_LICENSE} ${PIRENEUS_OUTPUT_DIRECTORY}/resources/fonts/lucide-LICENSE.txt
        VERBATIM
    )
    add_dependencies(pireneus_resources pireneus_shaders)
endfunction()

# On UWP : a program's package layout, in uwp_layout/<target>, with the folders named after it. Deploy it with
# Add-AppxPackage -Register (developer mode), or pack it with makeappx and sign it for distribution.
function(pireneus_uwp_layout TARGET IDENTITY DISPLAY_NAME)
    if(NOT PIRENEUS_UWP)
        return()
    endif()

    set(PIRENEUS_UWP_EXECUTABLE ${TARGET})
    set(PIRENEUS_UWP_IDENTITY ${IDENTITY})
    set(PIRENEUS_UWP_DISPLAY_NAME ${DISPLAY_NAME})
    set(layout ${CMAKE_BINARY_DIR}/uwp_layout/${TARGET})
    configure_file(${CMAKE_SOURCE_DIR}/cmake/uwp/AppxManifest.xml.in ${layout}/AppxManifest.xml @ONLY)

    add_custom_command(TARGET ${TARGET} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${TARGET}> ${layout}/
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/cmake/uwp/Logos ${layout}/Logos
    )

    foreach(folder ${ARGN})
        add_custom_command(TARGET ${TARGET} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory ${PIRENEUS_OUTPUT_DIRECTORY}/${folder} ${layout}/${folder})
    endforeach()
endfunction()
