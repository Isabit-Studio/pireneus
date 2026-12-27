# Compiles a project's scripts, apart from the engine's own build : pireneus-build (that the editor runs too) configures
# this folder, copied next to it as "sdk", for each project, in the project's .pireneus folder. See docs/Scripting.md.
#
#     cmake -S <sdk> -B <build folder> -DPIRENEUS_SCRIPTS=<project>/Scripts -DPIRENEUS_SCRIPTS_LINK=dynamic
#
# The result is in <build folder>/out : the scripts' library (dynamic), or the whole game's program (static).

cmake_minimum_required(VERSION 3.25...4.0)

# What the engine was built with : its libraries, its configuration.
include(${CMAKE_CURRENT_LIST_DIR}/sdk_config.cmake)

set(PIRENEUS_SCRIPTS "" CACHE PATH "The folder of the scripts")
set(PIRENEUS_SCRIPTS_LINK "dynamic" CACHE STRING "dynamic : a library ; static : the game's program, with them in it")
set_property(CACHE PIRENEUS_SCRIPTS_LINK PROPERTY STRINGS dynamic static)
set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "Oldest macOS the scripts run on")

project(Scripts LANGUAGES C CXX)
set(configuration "${CMAKE_BUILD_TYPE}") # always given ; some generators don't use it, and CMake would say so
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
include(${CMAKE_CURRENT_LIST_DIR}/pireneus_scripts.cmake)

if(PIRENEUS_SCRIPTS_LINK STREQUAL "static")
    set(target game)
    add_executable(game)
    target_compile_definitions(game PRIVATE PIRENEUS_STATIC_SCRIPTS)
    target_link_libraries(game PRIVATE ${PIRENEUS_SDK_LIBRARIES})
    target_link_options(game PRIVATE ${PIRENEUS_SDK_LINK_OPTIONS})
    set_target_properties(game PROPERTIES LINKER_LANGUAGE CXX) # the engine has some
else()
    set(target scripts)
    add_library(scripts SHARED)
    set_target_properties(scripts PROPERTIES PREFIX "")

    if(UNIX)
        target_link_libraries(scripts PRIVATE m)
    endif()

    if(UNIX AND NOT APPLE)
        target_link_options(scripts PRIVATE -Wl,--no-undefined)
    endif()
endif()

target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_LIST_DIR}/include ${CMAKE_CURRENT_LIST_DIR}/include/script)
pireneus_add_scripts(${target} ${PIRENEUS_SCRIPTS})

if(MSVC)
    target_compile_options(${target} PRIVATE /utf-8)
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(${target} PRIVATE -Wall)
endif()

# The same place whatever the configuration, or the generator.
set_target_properties(${target} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<1:out>
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<1:out>
)
