# What can be tested without a window nor a GPU : `ctest`, once built with PIRENEUS_BUILD_TESTS.
add_executable(pireneus-world-test world_test.c)
target_link_libraries(pireneus-world-test PRIVATE pireneus_authoring)
pireneus_program(pireneus-world-test)
add_test(NAME world COMMAND pireneus-world-test WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

add_executable(pireneus-hlod-test hlod_test.c)
target_link_libraries(pireneus-hlod-test PRIVATE pireneus_authoring)
pireneus_program(pireneus-hlod-test)
add_test(NAME hlod COMMAND pireneus-hlod-test WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

add_executable(pireneus-streaming-test streaming_test.c)
target_link_libraries(pireneus-streaming-test PRIVATE pireneus_authoring)
pireneus_program(pireneus-streaming-test)
add_test(NAME streaming COMMAND pireneus-streaming-test WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

add_executable(pireneus-vegetation-test vegetation_test.c)
target_link_libraries(pireneus-vegetation-test PRIVATE pireneus_authoring)
pireneus_program(pireneus-vegetation-test)
add_test(NAME vegetation COMMAND pireneus-vegetation-test WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

add_executable(pireneus-bake-test bake_test.c)
target_link_libraries(pireneus-bake-test PRIVATE pireneus_authoring)
pireneus_program(pireneus-bake-test)
add_test(NAME bake COMMAND pireneus-bake-test WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
