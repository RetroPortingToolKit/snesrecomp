cmake_minimum_required(VERSION 3.16)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(snes_ppu_layer_tap_tests C)
    enable_testing()
endif()

add_executable(ppu_layer_tap_test
    ppu_layer_tap_test.c
    ../../src/snes/ppu.c
    ../../src/snes/ppu_legacy.c
    ../../src/snes/hd_jobs.c
    ../../src/execution_mode.c
)
target_compile_definitions(ppu_layer_tap_test PRIVATE SNESRECOMP_REVERSE_DEBUG=0)
target_include_directories(ppu_layer_tap_test PRIVATE ../../src ../../src/snes)
target_compile_features(ppu_layer_tap_test PRIVATE c_std_11)
if(MSVC)
    target_compile_options(ppu_layer_tap_test PRIVATE /UNDEBUG /W3)
else()
    target_compile_options(ppu_layer_tap_test PRIVATE -UNDEBUG -Wall -Wextra)
    target_link_libraries(ppu_layer_tap_test PRIVATE m)
endif()

add_test(NAME snes_ppu_layer_tap COMMAND ppu_layer_tap_test)
