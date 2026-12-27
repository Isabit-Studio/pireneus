# Compiling a project's scripts (docs/Scripting.md) : every C and C++ source of a folder, and one more that this writes,
# with the list of what they declare. It's found by reading them : each PIRENEUS_SCRIPT(), PIRENEUS_BUILD_SCRIPT() and
# PIRENEUS_COMMAND() that starts a line.
#
#     pireneus_add_scripts(<target> <folder>)
#
# The target is either a shared library, that the engine opens, or a program that has the engine linked in (compiled
# with PIRENEUS_STATIC_SCRIPTS). A scripts.cmake in the folder, if there's one, is included then : it can link other
# libraries to ${PIRENEUS_SCRIPTS_TARGET}.
#
# Used by the SDK the editor compiles scripts with (cmake/sdk), and by the engine's own build (PIRENEUS_SCRIPTS).

# --- Run as a script, by the build : writes the list ----------------------------------------------------------------

if(CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
    file(GLOB_RECURSE sources ${FOLDER}/*.c ${FOLDER}/*.cpp ${FOLDER}/*.cc ${FOLDER}/*.cxx)
    list(SORT sources)
    set(declarations "")
    set(SCRIPT "")
    set(BUILD_SCRIPT "")
    set(COMMAND "")
    set(SCRIPT_symbol "const ScriptClass pireneus_script_")
    set(BUILD_SCRIPT_symbol "const ScriptBuildHooks pireneus_build_script_")
    set(COMMAND_symbol "const ScriptCommand pireneus_command_")

    foreach(source ${sources})
        file(STRINGS ${source} lines REGEX "^[ \t]*PIRENEUS_(SCRIPT|BUILD_SCRIPT|COMMAND)[ \t]*\\(")

        foreach(line ${lines})
            if(NOT line MATCHES "^[ \t]*PIRENEUS_(SCRIPT|BUILD_SCRIPT|COMMAND)[ \t]*\\([ \t]*([A-Za-z_][A-Za-z0-9_]*)[ \t]*\\)")
                message(FATAL_ERROR "${source} : '${line}' needs an identifier between its parentheses.")
            endif()

            set(kind ${CMAKE_MATCH_1})
            set(name ${CMAKE_MATCH_2})

            if(DEFINED ${kind}_${name}_source)
                message(FATAL_ERROR "PIRENEUS_${kind}(${name}) is both in ${${kind}_${name}_source} and in ${source} : give one another name.")
            endif()

            set(${kind}_${name}_source ${source})
            string(REGEX REPLACE "^.* " "" prefix "${${kind}_symbol}")
            string(APPEND declarations "extern ${${kind}_symbol}${name};\n")
            string(APPEND ${kind} "    &${prefix}${name},\n")
        endforeach()
    endforeach()

    file(WRITE ${OUTPUT} "// Written by cmake/pireneus_scripts.cmake, from the scripts of
// ${FOLDER}

#include \"pireneus_script.h\"

#if defined(PIRENEUS_STATIC_SCRIPTS)
#define EXPORTED // this is part of the program, `engine` too
#elif defined(_WIN32)
#define EXPORTED __declspec(dllexport)
#else
#define EXPORTED __attribute__((visibility(\"default\")))
#endif

#ifndef PIRENEUS_STATIC_SCRIPTS
const ScriptEngine* engine;
#endif

${declarations}
static const ScriptClass* const classes[] = {
${SCRIPT}    NULL
};

static const ScriptBuildHooks* const build_scripts[] = {
${BUILD_SCRIPT}    NULL
};

static const ScriptCommand* const commands[] = {
${COMMAND}    NULL
};

static const ScriptLibrary library = { PIRENEUS_SCRIPT_VERSION, PIRENEUS_SCRIPT_LAYOUT, classes, build_scripts, commands };

EXPORTED const ScriptLibrary* pireneus_scripts_main(const ScriptEngine* the_engine);

const ScriptLibrary* pireneus_scripts_main(const ScriptEngine* the_engine)
{
#ifndef PIRENEUS_STATIC_SCRIPTS
    engine = the_engine;
#else
    (void)the_engine;
#endif
    return &library;
}
")
    return()
endif()

# --- Included ---------------------------------------------------------------------------------------------------------

set(PIRENEUS_SCRIPTS_MODULE ${CMAKE_CURRENT_LIST_FILE})

function(pireneus_add_scripts TARGET FOLDER)
    file(GLOB_RECURSE sources CONFIGURE_DEPENDS ${FOLDER}/*.c ${FOLDER}/*.cpp ${FOLDER}/*.cc ${FOLDER}/*.cxx)
    set(list ${CMAKE_CURRENT_BINARY_DIR}/${TARGET}_list.c)

    # The files' names are part of the command : without one of them, it has to run again.
    string(MD5 names "${sources}")
    add_custom_command(OUTPUT ${list}
        COMMAND ${CMAKE_COMMAND} -DFOLDER=${FOLDER} -DOUTPUT=${list} -DNAMES=${names} -P ${PIRENEUS_SCRIPTS_MODULE}
        DEPENDS ${sources} ${PIRENEUS_SCRIPTS_MODULE}
        COMMENT "Listing the scripts"
        VERBATIM
    )

    target_sources(${TARGET} PRIVATE ${sources} ${list})
    target_include_directories(${TARGET} PRIVATE ${FOLDER})

    # C++ : designated initializers, as in C.
    set_target_properties(${TARGET} PROPERTIES C_STANDARD 11 CXX_STANDARD 20 CXX_SCAN_FOR_MODULES OFF C_VISIBILITY_PRESET hidden CXX_VISIBILITY_PRESET hidden)

    if(EXISTS ${FOLDER}/scripts.cmake)
        set(PIRENEUS_SCRIPTS_TARGET ${TARGET})
        include(${FOLDER}/scripts.cmake)
    endif()
endfunction()
