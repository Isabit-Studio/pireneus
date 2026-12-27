# The standalone runtime : the engine, and a main() that plays a pack (game.pak, next to it).
add_executable(pireneus-runtime main.c)
target_link_libraries(pireneus-runtime PRIVATE pireneus)
pireneus_program(pireneus-runtime)

# A game has no console, except in Debug builds.
if(MSVC AND NOT PIRENEUS_UWP)
    target_link_options(pireneus-runtime PRIVATE $<$<NOT:$<CONFIG:Debug>>:/SUBSYSTEM:WINDOWS> $<$<NOT:$<CONFIG:Debug>>:/ENTRY:mainCRTStartup>)
endif()

# Nothing the linker doesn't have to keep.
if(NOT MSVC)
    target_link_options(pireneus-runtime PRIVATE $<$<NOT:$<CONFIG:Debug>>:$<IF:$<BOOL:${APPLE}>,-Wl$<COMMA>-dead_strip,-Wl$<COMMA>--gc-sections>>)
    target_compile_options(pireneus PRIVATE -ffunction-sections -fdata-sections)
endif()

if(PIRENEUS_SCRIPTS)
    pireneus_add_scripts(pireneus-runtime ${PIRENEUS_SCRIPTS})
    target_include_directories(pireneus-runtime PRIVATE ${CMAKE_SOURCE_DIR}/src/script)
    target_compile_definitions(pireneus-runtime PRIVATE PIRENEUS_STATIC_SCRIPTS)
endif()

# The same without its scripts, for pireneus-build to link with a project's : part of the SDK (cmake/pireneus_sdk.cmake).
add_library(pireneus_game STATIC EXCLUDE_FROM_ALL main.c)
target_compile_definitions(pireneus_game PRIVATE PIRENEUS_STATIC_SCRIPTS)
target_link_libraries(pireneus_game PUBLIC pireneus)

pireneus_uwp_layout(pireneus-runtime Pireneus.Runtime "Pireneus Game")
