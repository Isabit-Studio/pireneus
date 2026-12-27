# Every example in one executable, picked from a Dear ImGui menu (launcher/main.cpp). Each example
# stays in its own folder, exposing an Example descriptor (example.h).
add_executable(pireneus-examples
    launcher/main.cpp
    hello-triangle/main.c
    2d-test/main.c
    pixel-perfect/main.c
    render3d/main.c
    skinned-animation/main.cpp
)
target_include_directories(pireneus-examples PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(pireneus-examples PRIVATE pireneus_authoring pireneus_imgui)
pireneus_program(pireneus-examples)
add_dependencies(pireneus-examples pireneus_resources)
pireneus_uwp_layout(pireneus-examples Pireneus.Examples "Pireneus Examples" shaders resources)
