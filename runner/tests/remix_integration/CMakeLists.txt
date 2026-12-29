cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(snes_remix_integration_tests C CXX)
    enable_testing()
endif()

set(SNESRECOMP_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../..")
set(RECOMP_REMIX_API_DIR "${SNESRECOMP_ROOT}/external/shared-cores/recomp-remix-api"
    CACHE PATH "Path to recomp-remix-api submodule")
set(RECOMP_REMIX_CORE_DIR ""
    CACHE PATH "Optional path to private recomp-remix-core (for private official workflow tests)")

if(NOT TARGET recomp-remix-api::headers)
    set(_saved_testing ${BUILD_TESTING})
    set(BUILD_TESTING OFF)
    set(RECOMP_REMIX_API_BUILD_SAMPLE ON CACHE BOOL "" FORCE)
    add_subdirectory("${RECOMP_REMIX_API_DIR}"
        "${CMAKE_CURRENT_BINARY_DIR}/recomp-remix-api" EXCLUDE_FROM_ALL)
    set(BUILD_TESTING ${_saved_testing})
endif()

set(_ppu_sources
    ../../src/snes/ppu.c
    ../../src/snes/ppu_legacy.c
    ../../src/snes/hd_jobs.c
    ../../src/execution_mode.c
    ../../src/desktop/snes_remix.c
)

function(_configure_remix_test target)
    target_compile_definitions(${target} PRIVATE
        SNESRECOMP_REVERSE_DEBUG=0
        SNESRECOMP_ENABLE_MODS=0
        RRMX_TEST_EXAMPLES_DIR="${RECOMP_REMIX_API_DIR}/examples")
    target_include_directories(${target} PRIVATE
        ../../src
        ../../src/snes
        ../../src/desktop)
    target_compile_features(${target} PRIVATE c_std_11)
    if(MSVC)
        target_compile_options(${target} PRIVATE /UNDEBUG /W3)
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(${target} PRIVATE -UNDEBUG -Wall -Wextra)
        target_link_libraries(${target} PRIVATE m)
    endif()
endfunction()

# 1. Public stub build test (core absent: builds, passes, frame-hash parity vs main)
add_executable(snes_remix_stub_test
    remix_integration_test.c
    ${_ppu_sources})
_configure_remix_test(snes_remix_stub_test)
target_compile_definitions(snes_remix_stub_test PRIVATE RRMX_TEST_MODE=0)
target_link_libraries(snes_remix_stub_test PRIVATE recomp-remix-api::stub)
add_test(NAME snes_remix_stub COMMAND snes_remix_stub_test)

# 2. Public sample core test (no private core required: parity + malformed pack fail-closed)
add_executable(snes_remix_sample_core_test
    remix_integration_test.c
    ${_ppu_sources})
_configure_remix_test(snes_remix_sample_core_test)
target_compile_definitions(snes_remix_sample_core_test PRIVATE RRMX_TEST_MODE=1)
target_link_libraries(snes_remix_sample_core_test PRIVATE recomp-remix-api::sample_core)
add_test(NAME snes_remix_sample_core COMMAND snes_remix_sample_core_test)

# 3. Host-side Part 3 regression tests (sprite Y, 512-wide doubling, pixel-only hash64,
#    destroy-before-free shutdown, run-ahead pre-rewind capture, non-HUD kDefaultZ, 16x32 vflip)
add_executable(snes_remix_host_fixes_test
    remix_host_fixes_test.c
    ${_ppu_sources})
_configure_remix_test(snes_remix_host_fixes_test)
target_link_libraries(snes_remix_host_fixes_test PRIVATE recomp-remix-api::headers)
add_test(NAME snes_remix_host_fixes COMMAND snes_remix_host_fixes_test)

# 4. End-to-end .snesmod + mod_runtime test (stub AND sample core)
set(_mod_runtime_sources
    ../../src/mod_runtime.cpp
    ../../src/sha256.c
    ../../src/sha1.c
    ../../src/crc32.c
    ../../src/rom_identity.c
    ../../src/snes/tier2_capture.c
    ../../../tests/mod_resources/no_native_program.cpp
    ../../../external/shared-cores/recomp-mod-core/src/runtime.cpp
    ../../../external/shared-cores/recomp-mod-core/src/rmod_crc32.c
    ../../../external/shared-cores/recomp-mod-core/src/rmod_sha256.c
)
foreach(_mod_variant stub sample_core)
    add_executable(snes_remix_mod_${_mod_variant}_test
        remix_mod_runtime_test.cpp
        ${_ppu_sources}
        ${_mod_runtime_sources})
    target_compile_definitions(snes_remix_mod_${_mod_variant}_test PRIVATE
        SNESRECOMP_REVERSE_DEBUG=0
        SNESRECOMP_ENABLE_MODS=1)
    target_include_directories(snes_remix_mod_${_mod_variant}_test PRIVATE
        ../../src
        ../../src/snes
        ../../src/desktop
        ../../../external/shared-cores/recomp-mod-core/include)
    target_compile_features(snes_remix_mod_${_mod_variant}_test PRIVATE c_std_11 cxx_std_17)
    target_link_libraries(snes_remix_mod_${_mod_variant}_test PRIVATE recomp-remix-api::${_mod_variant})
    if(MSVC)
        target_compile_definitions(snes_remix_mod_${_mod_variant}_test PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_link_libraries(snes_remix_mod_${_mod_variant}_test PRIVATE m)
    endif()
    add_test(NAME snes_remix_mod_${_mod_variant} COMMAND snes_remix_mod_${_mod_variant}_test)
endforeach()

# 5. Private official workflow test: core compiled in, no package installed ->
#    presented frames equal main; version string reports core presence.
if(RECOMP_REMIX_CORE_DIR AND EXISTS "${RECOMP_REMIX_CORE_DIR}/CMakeLists.txt")
    if(NOT TARGET recomp-remix-core::core)
        set(_saved_testing ${BUILD_TESTING})
        set(BUILD_TESTING OFF)
        set(RECOMP_REMIX_ENABLE_DEV_TOOLS OFF CACHE BOOL "" FORCE)
        add_subdirectory("${RECOMP_REMIX_CORE_DIR}"
            "${CMAKE_CURRENT_BINARY_DIR}/recomp-remix-core" EXCLUDE_FROM_ALL)
        set(BUILD_TESTING ${_saved_testing})
    endif()
    add_executable(snes_remix_private_core_test
        remix_integration_test.c
        ${_ppu_sources})
    _configure_remix_test(snes_remix_private_core_test)
    target_compile_definitions(snes_remix_private_core_test PRIVATE RRMX_TEST_MODE=2)
    target_link_libraries(snes_remix_private_core_test PRIVATE recomp-remix-core::core)
    add_test(NAME snes_remix_private_core COMMAND snes_remix_private_core_test)
endif()
