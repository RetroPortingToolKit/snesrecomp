# Native HLE is the default on every host. An explicit reference selection
# remains available for accuracy work; never choose it just from the host ABI.
set(_SNESRECOMP_FRAME_DEFAULT "HLE")
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _SNESRECOMP_FRAME_PROCESSOR)
set(SNESRECOMP_FRAME_IMPL "${_SNESRECOMP_FRAME_DEFAULT}" CACHE STRING
    "Desktop frame composition (LLE or HLE; defaults to HLE)")
set_property(CACHE SNESRECOMP_FRAME_IMPL PROPERTY STRINGS LLE HLE)
if(NOT SNESRECOMP_FRAME_IMPL MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "SNESRECOMP_FRAME_IMPL must be LLE or HLE")
endif()
set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/src/desktop/host_main.c"
    APPEND PROPERTY COMPILE_DEFINITIONS
    SNESRECOMP_FRAME_STAGING_HLE=$<STREQUAL:${SNESRECOMP_FRAME_IMPL},HLE>)
message(STATUS "SNES desktop frame composition: ${SNESRECOMP_FRAME_IMPL}")
# Portable native audio is independent of the host-specific CRC choice.
set(_SNESRECOMP_APU_DEFAULT "NATIVE")
set(_SNESRECOMP_CRC_DEFAULT "BYTE")
if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND
   _SNESRECOMP_FRAME_PROCESSOR MATCHES "^(amd64|x86_64|x64)$")
    set(_SNESRECOMP_CRC_DEFAULT "SLICE8")
endif()
set(SNESRECOMP_APU_TIME_IMPL "${_SNESRECOMP_APU_DEFAULT}" CACHE STRING
    "Audio time advancement (LLE or NATIVE)")
set_property(CACHE SNESRECOMP_APU_TIME_IMPL PROPERTY STRINGS LLE NATIVE)
if(NOT SNESRECOMP_APU_TIME_IMPL MATCHES "^(LLE|NATIVE)$")
    message(FATAL_ERROR "SNESRECOMP_APU_TIME_IMPL must be LLE or NATIVE")
endif()
set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/src/snes/apu.c"
    APPEND PROPERTY COMPILE_DEFINITIONS
    SNESRECOMP_APU_NATIVE=$<STREQUAL:${SNESRECOMP_APU_TIME_IMPL},NATIVE>)
message(STATUS "SNES audio time advancement: ${SNESRECOMP_APU_TIME_IMPL}")
set(SNESRECOMP_DSP_MIX_IMPL "NATIVE" CACHE STRING "DSP voice mixing (LLE or NATIVE)")
set_property(CACHE SNESRECOMP_DSP_MIX_IMPL PROPERTY STRINGS LLE NATIVE)
if(NOT SNESRECOMP_DSP_MIX_IMPL MATCHES "^(LLE|NATIVE)$")
    message(FATAL_ERROR "SNESRECOMP_DSP_MIX_IMPL must be LLE or NATIVE")
endif()
set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/src/snes/dsp.c"
    APPEND PROPERTY COMPILE_DEFINITIONS
    SNESRECOMP_DSP_NATIVE_MIX=$<STREQUAL:${SNESRECOMP_DSP_MIX_IMPL},NATIVE>)
message(STATUS "SNES DSP voice mixing: ${SNESRECOMP_DSP_MIX_IMPL}")
set(SNESRECOMP_INTERP_READ_IMPL "REFERENCE" CACHE STRING
    "Interpreter ROM read decoding (REFERENCE or FUSED)")
set_property(CACHE SNESRECOMP_INTERP_READ_IMPL PROPERTY STRINGS REFERENCE FUSED)
if(NOT SNESRECOMP_INTERP_READ_IMPL MATCHES "^(REFERENCE|FUSED)$")
    message(FATAL_ERROR "SNESRECOMP_INTERP_READ_IMPL must be REFERENCE or FUSED")
endif()
set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/src/snes/interp_bridge.c"
    APPEND PROPERTY COMPILE_DEFINITIONS
    SNESRECOMP_INTERP_FUSED_ROM_READ=$<STREQUAL:${SNESRECOMP_INTERP_READ_IMPL},FUSED>)
message(STATUS "SNES interpreter ROM read decoding: ${SNESRECOMP_INTERP_READ_IMPL}")
set(SNESRECOMP_LEGACY_MODE7_IMPL "REFERENCE" CACHE STRING
    "Legacy Mode 7 line image service (REFERENCE or NATIVE)")
set_property(CACHE SNESRECOMP_LEGACY_MODE7_IMPL PROPERTY STRINGS REFERENCE NATIVE)
if(NOT SNESRECOMP_LEGACY_MODE7_IMPL MATCHES "^(REFERENCE|NATIVE)$")
    message(FATAL_ERROR "SNESRECOMP_LEGACY_MODE7_IMPL must be REFERENCE or NATIVE")
endif()
set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/src/snes/ppu_legacy.c"
    APPEND PROPERTY COMPILE_DEFINITIONS
    SNESRECOMP_LEGACY_MODE7_NATIVE=$<STREQUAL:${SNESRECOMP_LEGACY_MODE7_IMPL},NATIVE>)
message(STATUS "SNES legacy Mode 7 line image: ${SNESRECOMP_LEGACY_MODE7_IMPL}")
set(SNESRECOMP_SA1_TIMER_IMPL "REFERENCE" CACHE STRING
    "SA-1 timer advancement (REFERENCE or NATIVE event spans)")
set_property(CACHE SNESRECOMP_SA1_TIMER_IMPL PROPERTY STRINGS REFERENCE NATIVE)
if(NOT SNESRECOMP_SA1_TIMER_IMPL MATCHES "^(REFERENCE|NATIVE)$")
    message(FATAL_ERROR "SNESRECOMP_SA1_TIMER_IMPL must be REFERENCE or NATIVE")
endif()
set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/src/snes/sa1.c"
    APPEND PROPERTY COMPILE_DEFINITIONS
    SNESRECOMP_SA1_TIMER_NATIVE=$<STREQUAL:${SNESRECOMP_SA1_TIMER_IMPL},NATIVE>)
message(STATUS "SA-1 timer advancement: ${SNESRECOMP_SA1_TIMER_IMPL}")
set(SNESRECOMP_SUPERFX_IDLE_IMPL "LLE" CACHE STRING
    "Super FX halted clock advancement (LLE or NATIVE)")
set_property(CACHE SNESRECOMP_SUPERFX_IDLE_IMPL PROPERTY STRINGS LLE NATIVE)
if(NOT SNESRECOMP_SUPERFX_IDLE_IMPL MATCHES "^(LLE|NATIVE)$")
    message(FATAL_ERROR "SNESRECOMP_SUPERFX_IDLE_IMPL must be LLE or NATIVE")
endif()
set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/src/snes/superfx.c"
    APPEND PROPERTY COMPILE_DEFINITIONS
    SNESRECOMP_SUPERFX_IDLE_NATIVE=$<STREQUAL:${SNESRECOMP_SUPERFX_IDLE_IMPL},NATIVE>)
message(STATUS "SNES Super FX halted clocks: ${SNESRECOMP_SUPERFX_IDLE_IMPL}")
option(SNESRECOMP_EXPOSE_COVERAGE_MOD "Show the default-off Coverage Capture mod" OFF)
add_compile_definitions(SNESRECOMP_EXPOSE_COVERAGE_MOD=$<BOOL:${SNESRECOMP_EXPOSE_COVERAGE_MOD}>)
include(${CMAKE_CURRENT_LIST_DIR}/ppu_8bpp_backend.cmake)

# runner.cmake â€” shared source list for snesrecomp game projects.
#
# Usage from a game project's CMakeLists.txt:
#   set(SNESRECOMP_ROOT ${CMAKE_SOURCE_DIR}/snesrecomp)
#   include(${SNESRECOMP_ROOT}/runner/runner.cmake)
#   add_executable(MyGame ${SNESRECOMP_RUNNER_SOURCES} <game sources> <generated sources>)
#   target_include_directories(MyGame PRIVATE ${SNESRECOMP_RUNNER_INCLUDE_DIRS} ...)
#
# Mirrors the file list in the MSVC .vcxproj so the same sources build on
# Windows (MSVC) and on macOS/Linux (clang/gcc + CMake). The snes9x emulator
# oracle (snes9x_bridge.cpp / ENABLE_ORACLE_BACKEND) is intentionally NOT part
# of this list â€” it is a developer-only verify backend, off for normal builds.

set(SNESRECOMP_RUNNER_ROOT ${CMAKE_CURRENT_LIST_DIR})
set(SNESRECOMP_CRC32_IMPL "${_SNESRECOMP_CRC_DEFAULT}" CACHE STRING "IEEE CRC implementation (BYTE or SLICE8)")
set_property(CACHE SNESRECOMP_CRC32_IMPL PROPERTY STRINGS BYTE SLICE8)
if(SNESRECOMP_CRC32_IMPL STREQUAL "SLICE8")
    set(_SNESRECOMP_CRC32_SLICES 8)
elseif(SNESRECOMP_CRC32_IMPL STREQUAL "BYTE")
    set(_SNESRECOMP_CRC32_SLICES 1)
else()
    message(FATAL_ERROR "SNESRECOMP_CRC32_IMPL must be BYTE or SLICE8")
endif()
set_property(SOURCE "${SNESRECOMP_RUNNER_ROOT}/src/crc32.c" APPEND PROPERTY
    COMPILE_DEFINITIONS SNESRECOMP_CRC32_SLICES=${_SNESRECOMP_CRC32_SLICES})
message(STATUS "SNES IEEE CRC: ${SNESRECOMP_CRC32_IMPL}")
unset(_SNESRECOMP_CRC32_SLICES)
include(${SNESRECOMP_RUNNER_ROOT}/dsp1_backend.cmake)
# The framework checkout itself (runner/..). Derived, not taken from the
# caller's SNESRECOMP_ROOT: that one is the includer's own spelling and a
# project is free not to define it at all.
get_filename_component(SNESRECOMP_FRAMEWORK_ROOT
    "${SNESRECOMP_RUNNER_ROOT}/.." ABSOLUTE)

# Portable toolchain packs (retcomm-toolchains cmake-clang-v1) compile and link
# against a bundled sysroot -- clang.cfg passes --sysroot itself -- and their
# env.sh exports CMAKE_SYSROOT for the same directory. CMake does not read that
# variable from the environment, only from a -D or a toolchain file, so every
# find_* still searched the HOST: on a bare CI runner find_package(OpenGL) then
# failed even though the sysroot ships GL/gl.h and libGL.so, and on a developer
# machine it silently linked the host's GL instead of the sysroot's. A player's
# rebuild from a setup pack is the bare-machine case. Honour the pack's word.
if(NOT CMAKE_SYSROOT AND DEFINED ENV{CMAKE_SYSROOT} AND IS_DIRECTORY "$ENV{CMAKE_SYSROOT}")
    set(CMAKE_SYSROOT "$ENV{CMAKE_SYSROOT}")
    message(STATUS "snesrecomp: CMAKE_SYSROOT from environment: ${CMAKE_SYSROOT}")
    # The pack's sysroot carries legacy libGL.so (+ headers), not GLVND's
    # libOpenGL.so / libGLX.so dev links. FindOpenGL prefers GLVND and, not
    # finding it in the sysroot, falls through to the host -- which on a bare
    # runner has nothing, and on a developer box has a different distro's GL.
    # Legacy preference makes the sysroot the answer on every machine; the
    # binary still loads the player's own libGL.so.1 at runtime.
    if(NOT DEFINED OpenGL_GL_PREFERENCE)
        set(OpenGL_GL_PREFERENCE LEGACY)
    endif()
endif()

# Desktop SDL selection is shared by every game host. SDL3 is the default;
# SDL2 remains available as an explicit compatibility fallback:
#
#   cmake -S . -B build                         # SDL3
#   cmake -S . -B build-sdl2 -DSNESRECOMP_SDL_BACKEND=SDL2
#
# Keep discovery and target wiring in one helper so games do not grow their
# own subtly different SDL package/link rules.
option(SNESRECOMP_SDL_GLES2_ONLY
    "Use SDL2's native OpenGL ES 2 renderer without the desktop OpenGL presenter" OFF)
if(SNESRECOMP_SDL_GLES2_ONLY)
    set(SNESRECOMP_SDL_BACKEND "SDL2" CACHE STRING
        "Desktop SDL backend (SDL3 or SDL2)" FORCE)
endif()
set(SNESRECOMP_SDL_BACKEND "SDL3" CACHE STRING
    "Desktop SDL backend (SDL3 or SDL2)")
set_property(CACHE SNESRECOMP_SDL_BACKEND PROPERTY STRINGS SDL3 SDL2)
string(TOUPPER "${SNESRECOMP_SDL_BACKEND}" _SNESRECOMP_SDL_BACKEND)
if(NOT _SNESRECOMP_SDL_BACKEND STREQUAL "SDL3" AND
   NOT _SNESRECOMP_SDL_BACKEND STREQUAL "SDL2")
    message(FATAL_ERROR
        "SNESRECOMP_SDL_BACKEND must be SDL3 or SDL2 "
        "(got '${SNESRECOMP_SDL_BACKEND}')")
endif()
set(SNESRECOMP_SDL_BACKEND "${_SNESRECOMP_SDL_BACKEND}" CACHE STRING
    "Desktop SDL backend (SDL3 or SDL2)" FORCE)

option(SNESRECOMP_STATIC_RUNTIME
    "On MinGW, link the C/C++ runtime statically so the executable is self-contained" ON)

option(SNESRECOMP_SDL3_FETCH
    "When no SDL3 package is found, build the pinned SDL3 release from source" ON)
set(SNESRECOMP_SDL3_FETCH_VERSION "3.4.10" CACHE STRING
    "SDL3 release built when SNESRECOMP_SDL3_FETCH kicks in")
set(SNESRECOMP_SDL3_FETCH_SHA256
    "12b34280415ec8418c864408b93d008a20a6530687ee613d60bfbd20411f2785"
    CACHE STRING "sha256 of the SDL3 release tarball")

function(snesrecomp_target_sdl target)
    if(_SNESRECOMP_SDL_BACKEND STREQUAL "SDL3")
        find_package(SDL3 CONFIG QUIET)
        if(NOT TARGET SDL3::SDL3 AND SNESRECOMP_SDL3_FETCH)
            message(STATUS
                "${target}: no SDL3 package found; building SDL3 "
                "${SNESRECOMP_SDL3_FETCH_VERSION} from source "
                "(-DSNESRECOMP_SDL3_FETCH=OFF to require an installed one)")
            include(FetchContent)
            # Static, so the finished executable carries its SDL and a
            # release zip does not have to ship a shared library beside it.
            set(SDL_SHARED OFF CACHE BOOL "" FORCE)
            set(SDL_STATIC ON CACHE BOOL "" FORCE)
            set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
            set(SDL_TESTS OFF CACHE BOOL "" FORCE)
            set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
            set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
            set(_snesrecomp_sdl3_url
                "https://github.com/libsdl-org/SDL/releases/download/release-${SNESRECOMP_SDL3_FETCH_VERSION}/SDL3-${SNESRECOMP_SDL3_FETCH_VERSION}.tar.gz")
            if(DEFINED SNESRECOMP_SDL3_SOURCE_DIR AND
               EXISTS "${SNESRECOMP_SDL3_SOURCE_DIR}/CMakeLists.txt")
                # A pre-fetched tree (CI caches one; curl --http1.1 is more
                # reliable against GitHub release assets than CMake's downloader).
                FetchContent_Declare(SDL3 SOURCE_DIR "${SNESRECOMP_SDL3_SOURCE_DIR}")
            else()
                FetchContent_Declare(SDL3
                    URL "${_snesrecomp_sdl3_url}"
                    URL_HASH "SHA256=${SNESRECOMP_SDL3_FETCH_SHA256}"
                    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
            endif()
            FetchContent_MakeAvailable(SDL3)
            unset(_snesrecomp_sdl3_url)
        endif()
        if(NOT TARGET SDL3::SDL3)
            message(FATAL_ERROR
                "${target}: SDL3 was not found. Install an SDL3 development "
                "package, pass -DSDL3_DIR=<dir with SDL3Config.cmake>, or leave "
                "SNESRECOMP_SDL3_FETCH=ON to build it from source.")
        endif()
        target_link_libraries(${target} PRIVATE SDL3::SDL3)
        target_compile_definitions(${target} PRIVATE
            SNESRECOMP_SDL3=1
            SNESRECOMP_SDL_GLES2_ONLY=0
            LNG_SDL3=1
            SDL_MAIN_HANDLED)
        if(WIN32 AND TARGET SDL3::SDL3-shared)
            add_custom_command(TARGET ${target} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:SDL3::SDL3-shared>
                    $<TARGET_FILE_DIR:${target}>)
        endif()
        message(STATUS "${target}: SDL3 desktop backend")
    else()
        if(NOT TARGET SDL2::SDL2)
            find_package(SDL2 REQUIRED)
        endif()
        target_compile_definitions(${target} PRIVATE
            SNESRECOMP_SDL3=0
            SNESRECOMP_SDL_GLES2_ONLY=$<BOOL:${SNESRECOMP_SDL_GLES2_ONLY}>
            SDL_MAIN_HANDLED)
        if(TARGET SDL2::SDL2)
            target_link_libraries(${target} PRIVATE SDL2::SDL2)
            if(WIN32)
                get_target_property(_snesrecomp_sdl2_type SDL2::SDL2 TYPE)
                if(_snesrecomp_sdl2_type STREQUAL "SHARED_LIBRARY")
                    add_custom_command(TARGET ${target} POST_BUILD
                        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                            $<TARGET_FILE:SDL2::SDL2>
                            $<TARGET_FILE_DIR:${target}>)
                endif()
            endif()
        else()
            target_include_directories(${target} PRIVATE ${SDL2_INCLUDE_DIRS})
            set(_snesrecomp_sdl2_libraries ${SDL2_LIBRARIES})
            if(WIN32)
                list(FILTER _snesrecomp_sdl2_libraries
                    EXCLUDE REGEX "SDL2main")
            endif()
            target_link_libraries(${target} PRIVATE
                ${_snesrecomp_sdl2_libraries})
        endif()
        message(STATUS "${target}: SDL2 compatibility backend")
    endif()
    # MinGW (gcc or llvm-mingw clang) links libgcc/libstdc++ -- or libc++,
    # libunwind -- and winpthread as DLLs that live beside the COMPILER, not
    # beside the game. An executable that works in the build tree and fails to
    # start on a player's PC is the default outcome, and it is also what a
    # setup zip's own rebuild would produce: the relaunched binary lands in
    # build/, nowhere near any DLL the zip carried. Static linking makes the
    # executable self-contained on every path that produces one.
    if(WIN32 AND MINGW AND SNESRECOMP_STATIC_RUNTIME)
        target_link_options(${target} PRIVATE -static)
        message(STATUS "${target}: static MinGW runtime (-static)")
    endif()
endfunction()

set(SNESRECOMP_RUNNER_SOURCES
    ${SNESRECOMP_RUNNER_ROOT}/src/common_cpu_infra.c
    ${SNESRECOMP_RUNNER_ROOT}/src/common_rtl.c
    ${SNESRECOMP_RUNNER_ROOT}/src/widescreen.c
    ${SNESRECOMP_RUNNER_ROOT}/src/recomp_hw.c
    ${SNESRECOMP_RUNNER_ROOT}/src/framedump.c
    ${SNESRECOMP_RUNNER_ROOT}/src/state_dump.c
    ${SNESRECOMP_RUNNER_ROOT}/src/host_paths.c
    ${SNESRECOMP_RUNNER_ROOT}/src/diagnostics/trace_writer.c
    ${SNESRECOMP_RUNNER_ROOT}/src/diagnostics/replay_writer.c
    ${SNESRECOMP_RUNNER_ROOT}/src/diagnostics/replay_session.c
    ${SNESRECOMP_RUNNER_ROOT}/src/host_args.c
    ${SNESRECOMP_RUNNER_ROOT}/src/desktop/headless_capture.c
    ${SNESRECOMP_RUNNER_ROOT}/src/launcher.c
    ${SNESRECOMP_RUNNER_ROOT}/src/launcher_cache.c
    ${SNESRECOMP_RUNNER_ROOT}/src/launcher_picker.c
    ${SNESRECOMP_RUNNER_ROOT}/src/rom_image_verify.c
    ${SNESRECOMP_RUNNER_ROOT}/src/rom_identity.c
    ${SNESRECOMP_RUNNER_ROOT}/src/sha1.c
    ${SNESRECOMP_RUNNER_ROOT}/src/crc32.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snapshot_guard.c
    ${SNESRECOMP_RUNNER_ROOT}/src/sha256.c
    ${SNESRECOMP_RUNNER_ROOT}/src/keybinds.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes_overlay_draw.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes_runahead.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes_savestate_menu.c
    # The facade supplies offline stubs unless this target enables netplay.
    # Shared menus must link even without snesrecomp_enable_recomp_net().
    ${SNESRECOMP_RUNNER_ROOT}/src/netplay/snes_netplay.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes_osd.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes_rewind.c
    ${SNESRECOMP_RUNNER_ROOT}/src/cpu_state.c
    ${SNESRECOMP_RUNNER_ROOT}/src/program_module.c
    ${SNESRECOMP_RUNNER_ROOT}/src/rom_patch.c
    ${SNESRECOMP_RUNNER_ROOT}/src/generic_frame_driver.c
    ${SNESRECOMP_RUNNER_ROOT}/src/beam_frame_driver.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/aot_oracle.c
    ${SNESRECOMP_RUNNER_ROOT}/src/beam_frame_driver_state.c
    ${SNESRECOMP_RUNNER_ROOT}/src/content_variant.c
    ${SNESRECOMP_RUNNER_ROOT}/src/variant_selector.c
    ${SNESRECOMP_RUNNER_ROOT}/src/cpu_trace.c
    ${SNESRECOMP_RUNNER_ROOT}/src/audio_trace.c
    ${SNESRECOMP_RUNNER_ROOT}/src/ppu_dma_trace.c
    ${SNESRECOMP_RUNNER_ROOT}/src/host_report.c
    ${SNESRECOMP_RUNNER_ROOT}/src/audio_report.c
    ${SNESRECOMP_RUNNER_ROOT}/src/execution_mode.c
    ${SNESRECOMP_RUNNER_ROOT}/src/mod_audio.c
    ${SNESRECOMP_RUNNER_ROOT}/src/mod_hook.c
    ${SNESRECOMP_RUNNER_ROOT}/src/mod_provider_compose.c
    ${SNESRECOMP_RUNNER_ROOT}/src/mod_operand.c
    ${SNESRECOMP_RUNNER_ROOT}/src/host_mesh.c
    ${SNESRECOMP_RUNNER_ROOT}/src/host_mesh_builder.c
    ${SNESRECOMP_RUNNER_ROOT}/src/guarded_patch.c
    ${SNESRECOMP_RUNNER_ROOT}/src/util.c
    # SNES hardware model
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/apu.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/cart.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/cpu.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/dma.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/last_cycle.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/dsp.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/dsp_clock.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/dsp1.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/dsp1_hle.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/joypad.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/audio_shadow.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/dsp_shadow.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/msu1.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/color_lut.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/ppu.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/hd_jobs.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/ppu_legacy.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/sa1.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/sdd1.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/ws_shadow.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/snes.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/snes_other.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/spc.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/superfx.c
    # Interpreter-fallback tier (docs/MULTI_TIER.md): LakeSnes core + bridge.
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/interp816.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/tier2_capture.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/interp_bridge.c
)

# â”€â”€ Capcom Cx4 coprocessor (Mega Man X2 / X3 only) â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
# cx4.c is an instruction-level Hitachi HG51B S169 core ported from ares
# (ISC licence â€” permissive, notice-only). It is the faithful LLE floor; any
# future host-side Cx4 shortcut must be a gated optimization layered ON TOP of
# it, authored from this core's observed behavior.
#
list(APPEND SNESRECOMP_RUNNER_SOURCES
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/cx4.c
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/mmx23_background.c)
message(STATUS "Cx4: instruction-level HG51B S169 core (ares, ISC)")

# â”€â”€ Windows: UTF-8 process code page â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
# Paths cross the host as narrow strings: GetModuleFileNameA, fopen and the
# command line on the C side; std::filesystem, SDL and the launcher's pickers
# on the other. On Windows those disagreed (ANSI vs UTF-8), and an install
# folder such as "Mega Man X RecompilÃ©" aborted at startup. The manifest makes
# the process code page UTF-8 (Windows 10 1903+), so every narrow path is
# UTF-8 on both sides. It rides in the runner sources so every host
# executable carries it (resources in a static library would be dropped).
if(WIN32)
    set(_snes_utf8_manifest "${SNESRECOMP_RUNNER_ROOT}/windows/snesrecomp_utf8.manifest")
    if(MSVC)
        list(APPEND SNESRECOMP_RUNNER_SOURCES "${_snes_utf8_manifest}")
    else()
        enable_language(RC)
        set(_snes_utf8_rc "${CMAKE_BINARY_DIR}/snesrecomp_utf8_manifest.rc")
        file(WRITE "${_snes_utf8_rc}.in"
            "1 24 \"${_snes_utf8_manifest}\"\n")
        configure_file("${_snes_utf8_rc}.in" "${_snes_utf8_rc}" COPYONLY)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_snes_utf8_manifest}")
        list(APPEND SNESRECOMP_RUNNER_SOURCES "${_snes_utf8_rc}")
    endif()
endif()

# Execution policy DEFAULT for optimized (HLE) replacements over the faithful
# LLE floor. This chooses the default only â€” the policy itself is resolved at
# runtime by snesrecomp_execution_mode() and can always be overridden with
# SNESRECOMP_EXECUTION_MODE, or forced back to the floor with
# SNESRECOMP_FORCE_FLOOR=1.
#
# It is deliberately NOT a compile-time split of which paths get built.
# PRINCIPLES.md requires the faithful mode to stay "buildable, forceable, and
# authoritative" in the shipped product; a release binary with the floor
# compiled out has nothing to fall back to on a miss and nothing to force when
# reproducing a player's bug report.
#
# Vocabulary is recomp-ai-rules/OPTIMIZATION.md Â§2: off|on|force|verify|auto.
# Development and release builds use native HLE by default. Required
# provider gaps must be reported and fixed, not hidden by an old default.
set(SNESRECOMP_EXECUTION_DEFAULT "on" CACHE STRING
    "Default execution policy: off|on|force|verify|auto (runtime-overridable)")
set_property(CACHE SNESRECOMP_EXECUTION_DEFAULT PROPERTY STRINGS
    off on force verify auto)
string(TOLOWER "${SNESRECOMP_EXECUTION_DEFAULT}" _SNESRECOMP_EXEC_DEFAULT)
if(_SNESRECOMP_EXEC_DEFAULT STREQUAL "lle")
    set(_SNESRECOMP_EXEC_DEFAULT "off")
elseif(_SNESRECOMP_EXEC_DEFAULT STREQUAL "hle")
    set(_SNESRECOMP_EXEC_DEFAULT "on")
endif()
if(NOT _SNESRECOMP_EXEC_DEFAULT MATCHES "^(off|on|force|verify|auto)$")
    message(FATAL_ERROR
        "SNESRECOMP_EXECUTION_DEFAULT='${SNESRECOMP_EXECUTION_DEFAULT}' is not "
        "one of off|on|force|verify|auto (lle|hle accepted as legacy spellings).")
endif()
if(_SNESRECOMP_EXEC_DEFAULT STREQUAL "force")
    # FORCE makes a fallback fatal. That is a gate-run policy; shipping it
    # turns any unsupported input into a hard failure for the player.
    message(WARNING
        "SNESRECOMP_EXECUTION_DEFAULT=force builds a binary whose default "
        "policy treats a fallback to the floor as a failure. Use it for gate "
        "runs, not for a release build.")
endif()
string(TOUPPER "${_SNESRECOMP_EXEC_DEFAULT}" _SNESRECOMP_EXEC_DEFAULT_ENUM)
add_compile_definitions(
    SNESRECOMP_EXECUTION_DEFAULT_MODE=SNESRECOMP_EXECUTION_MODE_${_SNESRECOMP_EXEC_DEFAULT_ENUM})
message(STATUS
    "snesrecomp: execution policy default = ${_SNESRECOMP_EXEC_DEFAULT} "
    "(runtime override: SNESRECOMP_EXECUTION_MODE / SNESRECOMP_FORCE_FLOOR)")

# The TCP debug server + emulator-oracle command handlers are a developer-only
# feature. debug_server.h provides static-inline no-op stubs when SNESRECOMP_TRACE
# is 0 (the default), so debug_server.c must only be compiled when tracing is on â€”
# otherwise the real definitions collide with the header stubs. Off by default for
# a normal playable build; opt in with -DSNESRECOMP_ENABLE_TRACE=ON.
option(SNESRECOMP_ENABLE_TRACE "Build the TCP debug server / observability rings" OFF)
if(SNESRECOMP_ENABLE_TRACE)
    add_compile_definitions(SNESRECOMP_TRACE=1)
    # Compiling debug_server.c is only half of turning tracing on. The header
    # keys off SNESRECOMP_TRACE, not off the option, and defaults it to 0 â€” so
    # without this define every translation unit (debug_server.c included) sees
    # the no-op stubs, and debug_server.c's real definitions collide with the
    # stubs it just pulled in from its own header. The option was inert before
    # this: -DSNESRECOMP_ENABLE_TRACE=ON did not build, it only failed.
    add_compile_definitions(SNESRECOMP_TRACE=1)
    list(APPEND SNESRECOMP_RUNNER_SOURCES
        ${SNESRECOMP_RUNNER_ROOT}/src/debug_server.c
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop/post_mortem.c
        # debug_server.c's on-demand dump calls recomp_post_mortem_dump(), and
        # this is the only translation unit that defines it. It is not in the
        # base source list, so a trace build does not link without it.
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop/post_mortem.c
    )
    if(EXISTS ${SNESRECOMP_RUNNER_ROOT}/src/emu_oracle_cmds.c)
        list(APPEND SNESRECOMP_RUNNER_SOURCES
            ${SNESRECOMP_RUNNER_ROOT}/src/emu_oracle_cmds.c
        )
    endif()
endif()

# Schema-driven mod packages and trusted static plugins. This is deliberately
# opt-in: ordinary games do not compile the loader, expose a Mods navigation
# item, create a mods directory, or change any runtime behavior. A game that
# opts in owns its recomp-ui pin, package catalog, and statically linked plugin
# implementations.
option(SNESRECOMP_ENABLE_MODS
    "Build the SNES mod package loader and trusted-plugin runtime"
    OFF)
if(SNESRECOMP_ENABLE_MODS)
    list(APPEND SNESRECOMP_RUNNER_SOURCES
        ${SNESRECOMP_RUNNER_ROOT}/src/mod_runtime.cpp
        ${SNESRECOMP_RUNNER_ROOT}/src/snes_text_xlate.cpp
    )
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    add_compile_definitions(SNESRECOMP_ENABLE_MODS=1)
    # recomp-ui still requires a non-null provider at runtime. This enables
    # only the UI half of that double gate for the explicitly opting-in game.
    set(RECOMP_UI_ENABLE_MODS ON CACHE BOOL
        "Enable recomp-ui Mods view for this SNES mod-enabled game" FORCE)
    message(STATUS
        "SNES mods: package loader + trusted static plugins enabled")
else()
    add_compile_definitions(SNESRECOMP_ENABLE_MODS=0)
endif()

set(SNESRECOMP_RUNNER_LIBRARIES)
include(${CMAKE_CURRENT_LIST_DIR}/shared_runtime.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/lua.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/data_packs.cmake)
if(NOT WIN32)
    # cx4.c synthesizes its internal data ROM with libm.
    list(APPEND SNESRECOMP_RUNNER_LIBRARIES m)
endif()
if(SNESRECOMP_ENABLE_TRACE AND WIN32)
    list(APPEND SNESRECOMP_RUNNER_LIBRARIES ws2_32 dbghelp)
endif()

# Differential co-simulation (docs/COSIM.md): full-state first-divergence oracle.
# DEV/DIAGNOSTICS ONLY â€” must NEVER be enabled in a shipping Production config.
# Adds the frame-keyed park/step engine (cosim.c) + canonical state hash
# (cosim_state.c) + a loopback TCP server; needs ws2_32 on Windows. Defines
# SNES_COSIM for every target configured after this include (the game exe).
option(SNES_COSIM "Build the differential co-simulation engine (DEV ONLY)" OFF)
if(SNES_COSIM)
    list(APPEND SNESRECOMP_RUNNER_SOURCES
        ${SNESRECOMP_RUNNER_ROOT}/src/cosim.c
        ${SNESRECOMP_RUNNER_ROOT}/src/cosim_state.c
    )
    add_compile_definitions(SNES_COSIM)
    if(WIN32)
        list(APPEND SNESRECOMP_RUNNER_LIBRARIES ws2_32)
    endif()
    message(STATUS "SNES_COSIM enabled â€” DEV co-simulation build (not for release)")
endif()

# Full-WRAM frame fingerprints are a forensic determinism aid, not emulated
# hardware. A trace build keeps the historical behavior by default, while a
# normal production build avoids hashing all 128 KiB of WRAM every frame and
# does not reserve the ring. Co-simulation always requires the fingerprints,
# regardless of an explicitly disabled cache option.
option(SNESRECOMP_ENABLE_FRAME_FINGERPRINTS
    "Hash full WRAM each frame for diagnostic determinism history"
    ${SNESRECOMP_ENABLE_TRACE})
if(SNES_COSIM OR SNESRECOMP_ENABLE_FRAME_FINGERPRINTS)
    set(_SNESRECOMP_FRAME_FINGERPRINTS 1)
    message(STATUS "SNES frame fingerprints: enabled")
else()
    set(_SNESRECOMP_FRAME_FINGERPRINTS 0)
    message(STATUS "SNES frame fingerprints: disabled (production)")
endif()
set_property(SOURCE
    ${SNESRECOMP_RUNNER_ROOT}/src/common_rtl.c
    ${SNESRECOMP_RUNNER_ROOT}/src/debug_server.c
    APPEND PROPERTY COMPILE_DEFINITIONS
    SNESRECOMP_FRAME_FINGERPRINTS=${_SNESRECOMP_FRAME_FINGERPRINTS})
unset(_SNESRECOMP_FRAME_FINGERPRINTS)

# PPU/DMA history is another forensic facility rather than emulated hardware.
# Its per-frame snapshot counts non-zero entries across all CGRAM and VRAM, so
# trace-off production must not pay that scan or reserve the event rings.
option(SNESRECOMP_ENABLE_PPU_DMA_HISTORY
    "Capture diagnostic PPU snapshots and DMA event history"
    ${SNESRECOMP_ENABLE_TRACE})
if(SNES_COSIM OR SNESRECOMP_ENABLE_PPU_DMA_HISTORY)
    set(_SNESRECOMP_PPU_DMA_HISTORY 1)
    message(STATUS "SNES PPU/DMA history: enabled")
else()
    set(_SNESRECOMP_PPU_DMA_HISTORY 0)
    message(STATUS "SNES PPU/DMA history: disabled (production)")
endif()
set_property(SOURCE
    ${SNESRECOMP_RUNNER_ROOT}/src/ppu_dma_trace.c
    APPEND PROPERTY COMPILE_DEFINITIONS
    SNESRECOMP_PPU_DMA_HISTORY=${_SNESRECOMP_PPU_DMA_HISTORY})
unset(_SNESRECOMP_PPU_DMA_HISTORY)

# Runtime dispatch hit/miss totals are cheap production health counters. The
# individual event ring is forensic history and writes several fields on every
# indirect AOT/interpreter dispatch, so keep it only in diagnostic builds.
option(SNESRECOMP_ENABLE_DISPATCH_HISTORY
    "Capture diagnostic indirect-dispatch event history"
    ${SNESRECOMP_ENABLE_TRACE})
if(SNES_COSIM OR SNESRECOMP_ENABLE_DISPATCH_HISTORY)
    set(_SNESRECOMP_DISPATCH_HISTORY 1)
    message(STATUS "SNES dispatch history: enabled")
else()
    set(_SNESRECOMP_DISPATCH_HISTORY 0)
    message(STATUS "SNES dispatch history: disabled (production)")
endif()
set_property(SOURCE
    ${SNESRECOMP_RUNNER_ROOT}/src/cpu_state.c
    APPEND PROPERTY COMPILE_DEFINITIONS
    SNESRECOMP_DISPATCH_HISTORY=${_SNESRECOMP_DISPATCH_HISTORY})
unset(_SNESRECOMP_DISPATCH_HISTORY)

# Runtime CPU/APU diagnostic helpers are useful for trace and co-sim, but are
# not part of emulated hardware. Keep their storage and hot-path updates out of
# production unless a build opts in explicitly.
option(SNESRECOMP_ENABLE_FUNC_SNAPSHOT
    "Capture function-boundary WRAM snapshots for debug-server bisection"
    ${SNESRECOMP_ENABLE_TRACE})
option(SNESRECOMP_ENABLE_STACK_BALANCE_DIAGNOSTICS
    "Collect per-function stack-balance diagnostics"
    ${SNESRECOMP_ENABLE_TRACE})
option(SNESRECOMP_ENABLE_BOOT_WATCHDOG_DIAGNOSTICS
    "Sample recomp stack during frame-0 boot stalls"
    ${SNESRECOMP_ENABLE_TRACE})
option(SNESRECOMP_ENABLE_CPU_HW_DIAGNOSTICS
    "Collect CPU hardware-register touch diagnostics"
    ${SNESRECOMP_ENABLE_TRACE})
option(SNESRECOMP_ENABLE_SPC_DIAGNOSTICS
    "Collect SPC PC histogram and port-write diagnostics"
    ${SNESRECOMP_ENABLE_TRACE})
if(SNES_COSIM OR SNESRECOMP_ENABLE_TRACE)
    set(_SNESRECOMP_FUNC_SNAPSHOT 1)
    set(_SNESRECOMP_STACK_BALANCE_DIAGNOSTICS 1)
    set(_SNESRECOMP_BOOT_WATCHDOG_DIAGNOSTICS 1)
    set(_SNESRECOMP_CPU_HW_DIAGNOSTICS 1)
    set(_SNESRECOMP_SPC_DIAGNOSTICS 1)
else()
    set(_SNESRECOMP_FUNC_SNAPSHOT ${SNESRECOMP_ENABLE_FUNC_SNAPSHOT})
    set(_SNESRECOMP_STACK_BALANCE_DIAGNOSTICS
        ${SNESRECOMP_ENABLE_STACK_BALANCE_DIAGNOSTICS})
    set(_SNESRECOMP_BOOT_WATCHDOG_DIAGNOSTICS
        ${SNESRECOMP_ENABLE_BOOT_WATCHDOG_DIAGNOSTICS})
    set(_SNESRECOMP_CPU_HW_DIAGNOSTICS
        ${SNESRECOMP_ENABLE_CPU_HW_DIAGNOSTICS})
    set(_SNESRECOMP_SPC_DIAGNOSTICS ${SNESRECOMP_ENABLE_SPC_DIAGNOSTICS})
endif()
if(_SNESRECOMP_FUNC_SNAPSHOT)
    set(_SNESRECOMP_FUNC_SNAPSHOT 1)
else()
    set(_SNESRECOMP_FUNC_SNAPSHOT 0)
endif()
if(_SNESRECOMP_STACK_BALANCE_DIAGNOSTICS)
    set(_SNESRECOMP_STACK_BALANCE_DIAGNOSTICS 1)
else()
    set(_SNESRECOMP_STACK_BALANCE_DIAGNOSTICS 0)
endif()
if(_SNESRECOMP_BOOT_WATCHDOG_DIAGNOSTICS)
    set(_SNESRECOMP_BOOT_WATCHDOG_DIAGNOSTICS 1)
else()
    set(_SNESRECOMP_BOOT_WATCHDOG_DIAGNOSTICS 0)
endif()
if(_SNESRECOMP_CPU_HW_DIAGNOSTICS)
    set(_SNESRECOMP_CPU_HW_DIAGNOSTICS 1)
else()
    set(_SNESRECOMP_CPU_HW_DIAGNOSTICS 0)
endif()
if(_SNESRECOMP_SPC_DIAGNOSTICS)
    set(_SNESRECOMP_SPC_DIAGNOSTICS 1)
else()
    set(_SNESRECOMP_SPC_DIAGNOSTICS 0)
endif()
message(STATUS
    "SNES runtime diagnostics: func_snapshot=${_SNESRECOMP_FUNC_SNAPSHOT}; "
    "stack_balance=${_SNESRECOMP_STACK_BALANCE_DIAGNOSTICS}; "
    "boot_watchdog=${_SNESRECOMP_BOOT_WATCHDOG_DIAGNOSTICS}; "
    "cpu_hw=${_SNESRECOMP_CPU_HW_DIAGNOSTICS}; "
    "spc=${_SNESRECOMP_SPC_DIAGNOSTICS}")
set_property(SOURCE
    ${SNESRECOMP_RUNNER_ROOT}/src/common_cpu_infra.c
    APPEND PROPERTY COMPILE_DEFINITIONS
    SNESRECOMP_FUNC_SNAPSHOT=${_SNESRECOMP_FUNC_SNAPSHOT}
    SNESRECOMP_STACK_BALANCE_DIAGNOSTICS=${_SNESRECOMP_STACK_BALANCE_DIAGNOSTICS}
    SNESRECOMP_BOOT_WATCHDOG_DIAGNOSTICS=${_SNESRECOMP_BOOT_WATCHDOG_DIAGNOSTICS})
set_property(SOURCE
    ${SNESRECOMP_RUNNER_ROOT}/src/cpu_state.c
    APPEND PROPERTY COMPILE_DEFINITIONS
    SNESRECOMP_CPU_HW_DIAGNOSTICS=${_SNESRECOMP_CPU_HW_DIAGNOSTICS})
set_property(SOURCE
    ${SNESRECOMP_RUNNER_ROOT}/src/snes/apu.c
    APPEND PROPERTY COMPILE_DEFINITIONS
    SNESRECOMP_SPC_DIAGNOSTICS=${_SNESRECOMP_SPC_DIAGNOSTICS})
unset(_SNESRECOMP_FUNC_SNAPSHOT)
unset(_SNESRECOMP_STACK_BALANCE_DIAGNOSTICS)
unset(_SNESRECOMP_BOOT_WATCHDOG_DIAGNOSTICS)
unset(_SNESRECOMP_CPU_HW_DIAGNOSTICS)
unset(_SNESRECOMP_SPC_DIAGNOSTICS)

# Audio counters are functional production telemetry used by the runtime and
# reports. The large PCM/event/snapshot histories are forensic diagnostics:
# useful in trace builds, expensive in the sample/DSP hot path, and large in
# static storage. Co-simulation and trace builds force the historical full
# rings. Production defaults to SMALL after serialized title A/B acceptance,
# and can still be tested with:
#
#   -DSNESRECOMP_AUDIO_TRACE_HISTORY=COUNTERS
#   -DSNESRECOMP_AUDIO_TRACE_HISTORY=SMALL
#   -DSNESRECOMP_AUDIO_TRACE_HISTORY=FULL
#   -DSNESRECOMP_AUDIO_TRACE_HISTORY=RESERVED
#
# SMALL retains about 2 s of native PCM, 16K events, and 512 one-second
# snapshots (~8.5 min). FULL retains about 131 s of PCM, 512K events, and
# 4096 snapshots (~68 min). SMALL drop-run fragmentation follows actual event
# retention; that is debug telemetry fidelity, not emulated audio behavior.
# RESERVED keeps full storage allocated but skips hot-path history writes,
# which isolates layout/footprint effects from write bandwidth.
set(SNESRECOMP_AUDIO_TRACE_HISTORY "SMALL" CACHE STRING
    "Audio trace history retention (COUNTERS, SMALL, FULL, RESERVED)")
set_property(CACHE SNESRECOMP_AUDIO_TRACE_HISTORY PROPERTY STRINGS
    COUNTERS SMALL FULL RESERVED)
string(TOUPPER "${SNESRECOMP_AUDIO_TRACE_HISTORY}" _SNESRECOMP_AUDIO_HISTORY)
if(SNES_COSIM OR SNESRECOMP_ENABLE_TRACE)
    set(_SNESRECOMP_AUDIO_HISTORY "FULL")
endif()
if(_SNESRECOMP_AUDIO_HISTORY STREQUAL "COUNTERS")
    set(_SNESRECOMP_AUDIO_HISTORY_VALUE 0)
elseif(_SNESRECOMP_AUDIO_HISTORY STREQUAL "SMALL")
    set(_SNESRECOMP_AUDIO_HISTORY_VALUE 1)
elseif(_SNESRECOMP_AUDIO_HISTORY STREQUAL "FULL")
    set(_SNESRECOMP_AUDIO_HISTORY_VALUE 2)
elseif(_SNESRECOMP_AUDIO_HISTORY STREQUAL "RESERVED")
    set(_SNESRECOMP_AUDIO_HISTORY_VALUE 3)
else()
    message(FATAL_ERROR
        "SNESRECOMP_AUDIO_TRACE_HISTORY must be COUNTERS, SMALL, FULL, "
        "or RESERVED (got '${SNESRECOMP_AUDIO_TRACE_HISTORY}')")
endif()
message(STATUS
    "SNES audio trace history: ${_SNESRECOMP_AUDIO_HISTORY}")
set_property(SOURCE
    ${SNESRECOMP_RUNNER_ROOT}/src/audio_trace.c
    APPEND PROPERTY COMPILE_DEFINITIONS
    SNESRECOMP_AUDIO_TRACE_HISTORY=${_SNESRECOMP_AUDIO_HISTORY_VALUE})
unset(_SNESRECOMP_AUDIO_HISTORY)
unset(_SNESRECOMP_AUDIO_HISTORY_VALUE)

set(SNESRECOMP_RUNNER_INCLUDE_DIRS
    ${SNESRECOMP_RUNNER_ROOT}/src
    ${SNESRECOMP_RUNNER_ROOT}/src/snes
    ${RECOMP_SHARED_CORE_ROOT}/recomp-mod-core/include
    ${RECOMP_SHARED_CORE_ROOT}/recomp-persistence-core/include
    ${RECOMP_SHARED_CORE_ROOT}/recomp-input-core/include
    ${RECOMP_SHARED_CORE_ROOT}/recomp-diagnostics-core/include
)

# â”€â”€ Directories the game loads relative to its executable â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
#
# snesrecomp_target_stage_dir(<target> <source_dir> <dest_relative>)
#
# Replaces $<TARGET_FILE_DIR:target>/<dest_relative> with <source_dir> every
# time <target> is built. mods/, translations/ and the like are read from
# beside the executable at runtime, so a binary without them beside it runs
# without them -- silently, for a mods catalog.
#
# POST_BUILD on the executable rather than a separate ALL target, because the
# executable is the one thing every build path agrees on: `cmake --build
# --target <exe>` from CI, from a developer, and from the launcher's own
# Generate & rebuild all produce it. A sibling ALL target is skipped by every
# one of those that names the target, which is how a setup pack rebuilt on a
# player's machine came up with an empty Mods page: the pack root beside the
# setup host had mods/, the freshly built build/<exe> did not.
function(snesrecomp_target_stage_dir target source_dir dest_rel)
    if(NOT IS_DIRECTORY "${source_dir}")
        message(FATAL_ERROR
            "snesrecomp_target_stage_dir(${target}): ${source_dir} is not a directory")
    endif()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E remove_directory
            "$<TARGET_FILE_DIR:${target}>/${dest_rel}"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${source_dir}" "$<TARGET_FILE_DIR:${target}>/${dest_rel}"
        COMMENT "${target}: staging ${dest_rel}/ beside the executable"
        VERBATIM)
endfunction()

# â”€â”€ The mod catalog â€” THE FRAMEWORK OWNS THE LAYOUT â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
#
# snesrecomp_target_mod_catalog(<target> <preloaded_dir>|NONE)
#
# A title says WHERE its packages live and never HOW they are laid out beside
# the executable. `<preloaded_dir>` is the directory shaped like
# <repo>/mods/preloaded, holding packages/<id>/<version>/manifest.toml.
#
# WHY THIS REPLACES A HAND-WRITTEN COPY. Every mod-carrying SNES title spelled
# the destination itself:
#
#     snesrecomp_target_stage_dir(<target> "${CMAKE_SOURCE_DIR}/mods" mods)
#
# which is the same shape psxrecomp had to withdraw after renaming its staged
# directory broke five titles at once, silently, because the path was a string
# in six repositories (psxrecomp runtime.cmake, "Mod catalog staging"). The
# SNES failure did not even need a rename: a title that simply never wrote the
# line shipped a binary whose Mods page is empty, and nothing in a configure, a
# build or a test says so. Measured across this workspace: of eight SNES titles
# with a package catalog or a mods/ tree, three staged nothing at all.
#
# Two guards, so "the title forgot" stops being a thing that can happen:
#
#   * configure time â€” a project with packages under mods/preloaded/packages
#     that never declares them is a hard error, naming the call to add. An
#     EMPTY packages/ (the scaffold's initial state) configures fine, because
#     a title that has not written a mod yet must still build.
#   * build time â€” snes_check_mod_catalog.cmake runs after the staging copy and
#     fails the build if a declared package did not arrive. A staging step that
#     half-worked is otherwise indistinguishable from a title with no mods.
#
# It also refuses a catalog that no loader will read: packages present with
# SNESRECOMP_ENABLE_MODS OFF means the files ship and the Mods page stays dark,
# which is the same empty page by a different route.
#
# POST_BUILD on the executable, for the reason snesrecomp_target_stage_dir
# gives above: a sibling ALL target is skipped by `cmake --build --target <exe>`,
# which is how the launcher's own Generate & rebuild produces a game.

# Immediate subdirectory names of `root` (package ids), sorted. CONFIGURE_DEPENDS
# so that creating the first package re-runs configure and trips the guard
# rather than waiting for someone to notice at release time.
function(_snesrecomp_package_ids root out_var)
    set(_ids "")
    file(GLOB _entries CONFIGURE_DEPENDS LIST_DIRECTORIES true "${root}/*")
    foreach(_e IN LISTS _entries)
        if(IS_DIRECTORY "${_e}")
            get_filename_component(_n "${_e}" NAME)
            list(APPEND _ids "${_n}")
        endif()
    endforeach()
    list(SORT _ids)
    set(${out_var} "${_ids}" PARENT_SCOPE)
endfunction()

# The one place the staged layout is written down.
set(SNESRECOMP_MOD_CATALOG_DEST "mods/preloaded/packages")

function(snesrecomp_target_mod_catalog target preloaded_dir)
    if(NOT TARGET ${target})
        message(FATAL_ERROR
            "snesrecomp_target_mod_catalog: no such target '${target}'")
    endif()
    set_property(GLOBAL APPEND PROPERTY SNESRECOMP_MOD_CATALOG_TARGETS "${target}")

    if(preloaded_dir STREQUAL "NONE")
        # An explicit "this title ships no catalog". Recorded, so the guard
        # below can tell it apart from a title that never called this at all.
        return()
    endif()
    if(NOT IS_DIRECTORY "${preloaded_dir}")
        message(FATAL_ERROR
            "snesrecomp_target_mod_catalog(${target}): ${preloaded_dir} is not "
            "a directory. Pass the directory shaped like "
            "<repo>/mods/preloaded, or the literal NONE.")
    endif()

    set(_pkg_src "${preloaded_dir}/packages")
    set(_ids "")
    if(IS_DIRECTORY "${_pkg_src}")
        _snesrecomp_package_ids("${_pkg_src}" _ids)
    endif()

    if(_ids AND NOT SNESRECOMP_ENABLE_MODS)
        list(JOIN _ids "\n    " _pretty)
        message(FATAL_ERROR
            "This project ships a mod catalog:\n"
            "    ${_pretty}\n"
            "but SNESRECOMP_ENABLE_MODS is OFF, so the loader is not compiled "
            "and the Mods page cannot show any of it. The packages would be "
            "copied beside the executable and read by nothing.\n\n"
            "Set it before including runner.cmake:\n\n"
            "    set(SNESRECOMP_ENABLE_MODS ON CACHE BOOL \"\" FORCE)\n")
    endif()

    # Nothing to stage yet: a scaffold with an empty packages/ is a valid
    # state, and copy_directory on a missing source is a build error.
    if(NOT IS_DIRECTORY "${_pkg_src}")
        return()
    endif()

    if(ANDROID)
        # Consumers install their verified catalog from APK assets. Native
        # library output directories are not Android's writable data root.
        return()
    endif()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${_pkg_src}"
            "$<TARGET_FILE_DIR:${target}>/${SNESRECOMP_MOD_CATALOG_DEST}"
        COMMENT "${target}: staging the mod catalog into ${SNESRECOMP_MOD_CATALOG_DEST}/"
        VERBATIM)

    if(_ids)
        # Verify rather than assume. copy_directory reports its own failures,
        # but a catalog that arrives incomplete (a package removed from the
        # source tree between configure and build, a destination someone else's
        # POST_BUILD wiped) looks exactly like a title with fewer mods.
        list(JOIN _ids "|" _ids_arg)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND}
                "-DSNES_MOD_DEST=$<TARGET_FILE_DIR:${target}>/${SNESRECOMP_MOD_CATALOG_DEST}"
                "-DSNES_MOD_IDS=${_ids_arg}"
                "-DSNES_MOD_TARGET=${target}"
                -P "${SNESRECOMP_RUNNER_ROOT}/snes_check_mod_catalog.cmake"
            COMMENT "${target}: verifying the staged mod catalog"
            VERBATIM)
    endif()
endfunction()

# Runs at the end of the directory that included runner.cmake, i.e. after the
# title has had every chance to declare its catalog.
function(_snesrecomp_finalize_mod_catalog_guard)
    get_property(_declared GLOBAL PROPERTY SNESRECOMP_MOD_CATALOG_TARGETS)
    if(_declared)
        return()
    endif()
    set(_ids "")
    if(IS_DIRECTORY "${CMAKE_SOURCE_DIR}/mods/preloaded/packages")
        _snesrecomp_package_ids(
            "${CMAKE_SOURCE_DIR}/mods/preloaded/packages" _ids)
    endif()
    if(NOT _ids)
        return()
    endif()
    list(JOIN _ids "\n    " _pretty)
    message(FATAL_ERROR
        "This project has a mod catalog at "
        "${CMAKE_SOURCE_DIR}/mods/preloaded/packages:\n"
        "    ${_pretty}\n"
        "but no target declared it, so those packages would never be staged "
        "beside the executable and the Mods page would be empty in every "
        "build and every release zip.\n\n"
        "Add, after the target exists:\n\n"
        "    snesrecomp_target_mod_catalog(<target>\n"
        "        \"\${CMAKE_SOURCE_DIR}/mods/preloaded\")\n\n"
        "and DELETE any snesrecomp_target_stage_dir(... mods) or "
        "add_custom_command(... copy_directory ... /mods) block: the framework "
        "owns the destination layout now, so a future rename touches "
        "runner.cmake and nothing else. Pass NONE instead of a directory if "
        "this title genuinely ships no catalog.")
endfunction()

# cmake_language(DEFER) is 3.19+. Titles scaffolded against 3.16 still build on
# a newer cmake binary, so gate on what is running rather than on the policy
# version -- and when it is genuinely unavailable, the per-call checks above
# still apply; only the "never called it at all" guard is lost.
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.19)
    cmake_language(DEFER CALL _snesrecomp_finalize_mod_catalog_guard)
endif()

# â”€â”€ ROM identity â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
#
# snesrecomp_rom_identity(<target> <identity_file>)
#
# rom_identity.txt is the one place a project's ROM digests live. This turns
# it into snesrecomp_rom_identity.h (SNESRECOMP_ROM_EXPECTED_SHA256 and
# friends, see cmake/rom_identity.h.in) at configure time and puts the header
# on <target>'s include path, so the host compiles the digests in and a
# shipped binary carries no file it can be separated from. tools/regen.sh and
# the release workflow read the same text file through tools/rom_identity.py,
# which emits an identical header for CI (CI cannot configure a project whose
# src/gen is empty); tests/test_rom_identity.py pins the two emitters together.
#
# Format: `key = value`, one per line, `#` comments, optional double quotes.
# Keys: display_name, rom_file, expected_crc32, expected_sha256, mapping,
# region, game_id (the id mod manifests target). A missing key expands to "", which every consumer reads as
# "cannot verify" rather than "verified". Editing the file re-runs configure.
function(snesrecomp_rom_identity target identity_file)
    if(NOT EXISTS "${identity_file}")
        message(FATAL_ERROR
            "snesrecomp_rom_identity(${target}): ${identity_file} does not exist.\n"
            "It is the project's ROM identity (digests, filename, mapping); the "
            "scaffolder writes it as rom_identity.txt at the project root.")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${identity_file}")

    foreach(_field display_name rom_file expected_crc32 expected_sha256 mapping region game_id)
        set(_id_${_field} "")
    endforeach()

    # Not file(STRINGS): a value containing ';' would be split into two lines.
    file(READ "${identity_file}" _content)
    string(REPLACE ";" "\;" _content "${_content}")
    string(REGEX REPLACE "\r?\n" ";" _lines "${_content}")
    foreach(_line IN LISTS _lines)
        string(STRIP "${_line}" _line)
        if(_line STREQUAL "" OR _line MATCHES "^#")
            continue()
        endif()
        if(NOT _line MATCHES "^([A-Za-z0-9_]+)[ \t]*=[ \t]*(.*)$")
            message(WARNING "${identity_file}: ignoring unparsable line: ${_line}")
            continue()
        endif()
        set(_key "${CMAKE_MATCH_1}")
        string(STRIP "${CMAKE_MATCH_2}" _value)
        if(_value MATCHES "^\"(.*)\"$")
            set(_value "${CMAKE_MATCH_1}")
        endif()
        string(TOLOWER "${_key}" _key)
        set(_id_${_key} "${_value}")
    endforeach()

    # The macro names are the contract with tools/rom_identity.py and every
    # host that includes the header; spelled out rather than derived so the
    # one irregular name (rom_file -> SNESRECOMP_ROM_FILE) cannot drift.
    set(SNESRECOMP_ROM_DISPLAY_NAME    "${_id_display_name}")
    set(SNESRECOMP_ROM_FILE            "${_id_rom_file}")
    set(SNESRECOMP_ROM_EXPECTED_CRC32  "${_id_expected_crc32}")
    set(SNESRECOMP_ROM_EXPECTED_SHA256 "${_id_expected_sha256}")
    set(SNESRECOMP_ROM_MAPPING         "${_id_mapping}")
    set(SNESRECOMP_ROM_REGION          "${_id_region}")
    set(SNESRECOMP_ROM_GAME_ID         "${_id_game_id}")

    if(SNESRECOMP_ROM_EXPECTED_SHA256 STREQUAL "" AND SNESRECOMP_ROM_EXPECTED_CRC32 STREQUAL "")
        message(WARNING
            "${identity_file}: sets neither expected_sha256 nor expected_crc32 -- "
            "this build cannot verify the ROM it is handed.")
    endif()

    set(SNESRECOMP_ROM_IDENTITY_SOURCE "${identity_file}")
    set(_out_dir "${CMAKE_CURRENT_BINARY_DIR}/snesrecomp_rom_identity")
    configure_file("${SNESRECOMP_RUNNER_ROOT}/cmake/rom_identity.h.in"
                   "${_out_dir}/snesrecomp_rom_identity.h" @ONLY)
    target_include_directories(${target} PRIVATE "${_out_dir}")
endfunction()

# â”€â”€ Generated code, or the setup host that stands in for it â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
#
# src/gen/*.c is recompiler output derived from ROM bytes: never committed,
# never in CI, never in a release zip. That leaves exactly one honest way to
# ship a binary without it -- a SETUP HOST: the same executable, built from
# the runner and the hand-written host sources, whose only job is to open the
# launcher's first-run wizard, take the player's own ROM, run the recompiler
# locally, rebuild, and relaunch into the real game.
#
# It is not a stub build. The dispatch tables it links are empty on purpose
# (setup_host_dispatch.c), and SnesInit() refuses to boot a guest at all when
# SNESRECOMP_SETUP_HOST is defined -- so nothing in it can ever run guest code
# with an invented result. Either the wizard produces a real build, or the
# player is told exactly what is missing.
option(SNESRECOMP_SETUP_HOST
    "Build the host without recompiled code: a setup binary whose only path is Generate & rebuild"
    OFF)

# snesrecomp_target_generated_code(<target> <gen_dir>)
#
# Adds the generated C under <gen_dir> to <target>, or -- when it is absent
# and SNESRECOMP_SETUP_HOST is ON -- the setup-host dispatch tables. A missing
# gen directory with the option OFF is still a hard configure error, because
# that is a developer who forgot to regenerate, and a silent fallback there
# would hand them a binary that cannot play and does not say why.
function(snesrecomp_target_generated_code target gen_dir)
    file(GLOB _gen_sources CONFIGURE_DEPENDS "${gen_dir}/*.c")
    if(_gen_sources)
        if(SNESRECOMP_SETUP_HOST)
            # Asked for a setup host while generated C is present: the two
            # are contradictory, and quietly picking one hides a stale
            # src/gen from whoever is packaging.
            message(FATAL_ERROR
                "SNESRECOMP_SETUP_HOST=ON but ${gen_dir} contains generated C.\n"
                "A setup host must be built from a tree WITHOUT generated code, "
                "so the zip cannot carry ROM-derived output by accident. Remove "
                "${gen_dir}/*.c (and recomp/funcs.h) or configure without the option.")
        endif()
        set(_dispatch "${gen_dir}/dispatch_v2.c")
        if(EXISTS "${_dispatch}")
            # Every current v2 dispatcher defines this count, even when the
            # program has no native continuations.
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_dispatch}")
            file(STRINGS "${_dispatch}" _resume_count LIMIT_COUNT 1
                REGEX "^const unsigned g_aot_resume_count[ \t]*=")
            if(NOT _resume_count)
                message(FATAL_ERROR
                    "${_dispatch} was generated for an older snesrecomp runtime.\n"
                    "Run bash tools/regen.sh with your verified ROM using the current "
                    "snesrecomp checkout, then configure and build again.")
            endif()
        endif()
        target_sources(${target} PRIVATE ${_gen_sources})
        # Generated C is machine output: it is not held to the runner's
        # warning bar, and treating it as such buries real warnings from the
        # hand-written host code.
        if(NOT MSVC)
            set_source_files_properties(${_gen_sources} PROPERTIES
                COMPILE_OPTIONS "-w")
        endif()
        target_compile_definitions(${target} PRIVATE SNESRECOMP_HAS_GENERATED_CODE=1)
        list(LENGTH _gen_sources _n)
        message(STATUS "${target}: ${_n} generated translation unit(s) from ${gen_dir}")
        return()
    endif()

    if(NOT SNESRECOMP_SETUP_HOST)
        message(FATAL_ERROR
            "${gen_dir} is empty -- run `bash tools/regen.sh` with your verified "
            "ROM before building.\n"
            "To build a SETUP HOST instead (a binary that regenerates on the "
            "player's machine), configure with -DSNESRECOMP_SETUP_HOST=ON.")
    endif()

    target_sources(${target} PRIVATE
        ${SNESRECOMP_RUNNER_ROOT}/src/setup_host_dispatch.c)
    target_compile_definitions(${target} PRIVATE SNESRECOMP_SETUP_HOST=1)
    message(STATUS
        "${target}: SETUP HOST -- no recompiled code; the launcher's Generate & "
        "rebuild wizard is the only path forward in this binary")
endfunction()

# An ADDITIONAL recompiled program module linked beside the title's own
# generated code: a content variant's tree (v2_emit --module-prefix <p>),
# e.g. Super Mario All-Stars inside the SMW executable, or F-Zero's BS Deluxe.
#
#     snesrecomp_target_program_module(<target> <gen_dir> [OPTIONAL])
#
# The tree must have been generated WITH a prefix (it carries its own
# module_namespace.h and funcs.h), or its symbols collide with the stock module
# at link time. Without OPTIONAL an empty directory fails the configure, the
# same contract as snesrecomp_target_generated_code: a variant the build was
# asked for and could not include must never ship silently missing. With
# OPTIONAL the target builds without it and the variant simply is not linked
# (the runtime then reports "module '<id>' is not part of this build").
function(snesrecomp_target_program_module target gen_dir)
    cmake_parse_arguments(_pm "OPTIONAL" "" "" ${ARGN})
    file(GLOB _pm_sources CONFIGURE_DEPENDS "${gen_dir}/*.c")
    if(NOT _pm_sources)
        if(_pm_OPTIONAL)
            message(STATUS "${target}: program module ${gen_dir} not generated; skipped")
            return()
        endif()
        message(FATAL_ERROR
            "${gen_dir} is empty -- generate this program module (v2_emit "
            "--module-prefix) before building, or pass OPTIONAL.")
    endif()
    if(NOT EXISTS "${gen_dir}/module_namespace.h")
        message(FATAL_ERROR
            "${gen_dir} was generated without --module-prefix: it has no "
            "module_namespace.h and would collide with the title's own "
            "generated symbols. Regenerate it with a prefix.")
    endif()
    target_sources(${target} PRIVATE ${_pm_sources})
    if(NOT MSVC)
        set_source_files_properties(${_pm_sources} PROPERTIES COMPILE_OPTIONS "-w")
    endif()
    list(LENGTH _pm_sources _pm_n)
    message(STATUS "${target}: program module ${_pm_n} translation unit(s) from ${gen_dir}")
endfunction()

# Opt-in shared shader catalog; each source retains its own license/notice.
# Keep user-added presets in place; updating built-ins must not delete them.
function(snesrecomp_target_shader_presets target)
    set(_presets "${SNESRECOMP_RUNNER_ROOT}/assets/shaders")
    file(GLOB_RECURSE _preset_files CONFIGURE_DEPENDS "${_presets}/*")
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS ${_preset_files})
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${_presets}" "$<TARGET_FILE_DIR:${target}>/assets/shaders"
        COMMENT "${target}: staging shared SNES shader presets" VERBATIM)
endfunction()

# Optional desktop GLSL preset renderer. It deliberately stays out of
# SNESRECOMP_RUNNER_SOURCES because headless tools and non-OpenGL frontends do
# not carry the game-owned gl_core/stb/config dependencies it consumes.
function(snesrecomp_target_glsl_shader target)
    target_sources(${target} PRIVATE
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop/glsl_shader.c)
    # glsl_shader.c carries the vendored stb_image.h, which trips GCC 15's
    # -Wstringop-overflow in stbi__parse_png_file (a false positive on the
    # 3-byte transparency key). A clean build of a fresh scaffold should not
    # print a third party's warning; the TU is built with it off on GCC.
    set_source_files_properties(
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop/glsl_shader.c
        PROPERTIES COMPILE_OPTIONS
        "$<$<C_COMPILER_ID:GNU>:-Wno-stringop-overflow>")
    target_include_directories(${target} PRIVATE
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop
        # glsl_shader.c needs the GL loader's header and stb_image, both
        # vendored here. Without these the file compiles only inside a port
        # carrying its own copies under third_party/, which is why every one
        # of them did.
        ${SNESRECOMP_FRAMEWORK_ROOT}/third_party/gl_core
        ${SNESRECOMP_FRAMEWORK_ROOT}/third_party)
    if(NOT MSVC)
        target_link_libraries(${target} PRIVATE m)
    endif()
endfunction()

# Shared desktop OpenGL presenter: the GL 3.1 loader, the GLSL preset
# renderer, and the presenter that ties them to the window.
#
# util.h has always declared OpenGLRenderer_Create and mmx23_host_main.inc has
# always called it, but no implementation shipped here -- so seven ports each
# vendored their own ~225-line copy plus a byte-identical copy of the loader.
# One of those copies centred the viewport only horizontally, for years,
# because nothing compared them.
#
# Brings snesrecomp_target_glsl_shader() with it: a preset renderer with no
# presenter to call it is not useful on its own, and the two were always
# enabled together.
function(snesrecomp_target_opengl target)
    snesrecomp_target_glsl_shader(${target})
    include(${SNESRECOMP_RUNNER_ROOT}/hd_gpu.cmake)
    snesrecomp_target_hd_gpu(${target} EXTERNAL_GL_LOADER)
    target_sources(${target} PRIVATE
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop/opengl.c
        ${SNESRECOMP_FRAMEWORK_ROOT}/third_party/gl_core/gl_core_3_1.c)
    target_include_directories(${target} PRIVATE
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop
        ${SNESRECOMP_FRAMEWORK_ROOT}/third_party/gl_core)
    find_package(OpenGL REQUIRED)
    target_link_libraries(${target} PRIVATE OpenGL::GL)
endfunction()

# Shared configuration/keybinding implementation used by the Mega Man X
# trilogy hosts. Kept opt-in because its Config structure and INI grammar are
# intentionally game-facing rather than part of the core runner ABI.
function(snesrecomp_target_mmx_config target)
    target_sources(${target} PRIVATE
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop/mmx_config.c)
    target_include_directories(${target} PRIVATE
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop)
endfunction()

# Shared crash/exit report serializer. Games with interpreter fallback coverage
# can opt into the additional standalone Tier-2 manifest.
function(snesrecomp_target_post_mortem target)
    set(options TIER2)
    cmake_parse_arguments(PM "${options}" "" "" ${ARGN})
    target_sources(${target} PRIVATE
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop/post_mortem.c)
    target_include_directories(${target} PRIVATE
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop)
    if(PM_TIER2)
        target_compile_definitions(${target} PRIVATE
            SNESRECOMP_POST_MORTEM_TIER2=1)
    endif()
    if(WIN32)
        target_link_libraries(${target} PRIVATE dbghelp)
    endif()
endfunction()

# Win32 Fiber API compatibility for non-Windows cooperative schedulers.
function(snesrecomp_target_fiber_compat target)
    target_sources(${target} PRIVATE
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop/fiber_compat.c)
    target_include_directories(${target} PRIVATE
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop)
endfunction()

# The ROM path the project was set up with. tools/new_project writes the
# absolute path of the dump it scaffolded from to <project>/rom.cfg (ignored
# by git: it names a path on one machine). The launcher reads rom.cfg beside
# the EXECUTABLE, so this stages the project's copy there -- only when none
# exists yet: the launcher rewrites that file when the player picks another
# ROM, and a rebuild must not undo their choice.
#
#   snesrecomp_target_rom_cache(<target>)
function(snesrecomp_target_rom_cache target)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/rom.cfg
            -DDST=$<TARGET_FILE_DIR:${target}>/rom.cfg
            -P ${SNESRECOMP_RUNNER_ROOT}/stage_if_missing.cmake
        VERBATIM)
endfunction()

# A project's tracked config.ini (its tuned defaults: hotkeys, renderer,
# audio) seeds the config the host reads beside the executable -- only when
# none is there yet, as with rom.cfg: after that the file is the player's.
# Without this a fresh build tree got the framework's generic default text
# instead of the project's own.
#
#   snesrecomp_target_config_seed(<target>)
function(snesrecomp_target_config_seed target)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/config.ini
            -DDST=$<TARGET_FILE_DIR:${target}>/config.ini
            -P ${SNESRECOMP_RUNNER_ROOT}/stage_if_missing.cmake
        VERBATIM)
endfunction()

# The desktop host, as a linkable unit (runner/src/desktop/host_main.h).
#
# A game's main.c becomes a thin shim: a SnesDesktopHostGame descriptor and a
# call to snesrecomp_desktop_main(). The launcher flow, ROM resolution and
# digest checks, config.ini/keybinds.ini, window + SDL/OpenGL presenters,
# audio, gamepads, the save-state browser and rewind filmstrip, the OSD, the
# pacing clock, crash handlers and the post-mortem report all come from here
# and reach every port by pulling -- the same shape as the helpers above, one
# level up. Bundles what the host needs: config, post-mortem (TIER2 forwarded),
# and the GL presenter on desktop. Call snesrecomp_target_sdl() as well; the
# host speaks the SDL2/SDL3 shim.
#
#   snesrecomp_target_desktop_host(<target> [TIER2])
# â”€â”€ Header shadowing: an include directory that hides a standard header â”€â”€â”€â”€â”€
#
# A port that puts its repo root on the include path hands the compiler a
# directory holding VERSION, README, LICENSE and friends. On a case-insensitive
# filesystem -- Windows always, macOS by default -- libc++'s `#include <version>`
# then resolves to that VERSION file, and the build dies deep inside <cmath>
# with "error: expected unqualified-id" pointing at a line that reads "0.1.0".
# Nothing in the message says "include path"; it cost a full CI cycle to read.
#
# So refuse to configure instead. The check is case-insensitive on every host,
# including case-sensitive ones, because the point is to fail on the developer's
# Linux box rather than in Windows CI.
set(SNESRECOMP_STDLIB_EXTENSIONLESS_HEADERS
    algorithm any array atomic barrier bit bitset charconv chrono codecvt
    compare complex concepts condition_variable coroutine deque exception
    execution expected filesystem flat_map flat_set format forward_list
    fstream functional future generator initializer_list iomanip ios iosfwd
    iostream iso646 istream iterator latch limits list locale map mdspan
    memory memory_resource mutex new numbers numeric optional ostream print
    queue random ranges ratio regex scoped_allocator semaphore set shared_mutex
    source_location span spanstream sstream stack stacktrace stdexcept
    stdfloat stop_token streambuf string string_view strstream syncstream
    system_error thread tuple type_traits typeindex typeinfo unordered_map
    unordered_set utility valarray variant vector version
    cassert cctype cerrno cfenv cfloat cinttypes climits clocale cmath csetjmp
    csignal cstdarg cstddef cstdint cstdio cstdlib cstring ctime cuchar cwchar
    cwctype
    CACHE INTERNAL "Standard library headers a plain file could shadow")

# Deferred: a port keeps adding include directories after it calls
# snesrecomp_target_desktop_host(), so the list is only complete at the end of
# the directory scope.
function(_snesrecomp_check_header_shadowing target)
    if(NOT TARGET ${target})
        return()
    endif()
    get_target_property(_inc ${target} INCLUDE_DIRECTORIES)
    if(NOT _inc)
        return()
    endif()
    set(_bad "")
    foreach(_dir IN LISTS _inc)
        # Generator expressions are not resolvable here, and third-party
        # prefixes outside this build are not a port's mistake to fix.
        if(_dir MATCHES "\\$<")
            continue()
        endif()
        if(NOT IS_DIRECTORY "${_dir}")
            continue()
        endif()
        file(REAL_PATH "${_dir}" _real)
        string(FIND "${_real}" "${CMAKE_SOURCE_DIR}" _under_src)
        string(FIND "${_real}" "${CMAKE_BINARY_DIR}" _under_bin)
        if(NOT _under_src EQUAL 0 AND NOT _under_bin EQUAL 0)
            continue()
        endif()
        file(GLOB _entries LIST_DIRECTORIES false "${_dir}/*")
        foreach(_entry IN LISTS _entries)
            get_filename_component(_name "${_entry}" NAME)
            string(TOLOWER "${_name}" _lower)
            if(_lower IN_LIST SNESRECOMP_STDLIB_EXTENSIONLESS_HEADERS)
                list(APPEND _bad "${_entry}  (shadows <${_lower}>)")
            endif()
        endforeach()
    endforeach()
    if(_bad)
        list(JOIN _bad "\n    " _bad_text)
        message(FATAL_ERROR
            "${target}: an include directory contains a file that shadows a "
            "standard library header:\n    ${_bad_text}\n"
            "On a case-insensitive filesystem (Windows, macOS) the compiler "
            "reads that file for #include <...> and fails with a parse error "
            "inside an unrelated system header. Drop the directory from "
            "target_include_directories() -- the repo root is the usual "
            "culprit and nothing needs it on the search path -- or rename the "
            "file.")
    endif()
endfunction()

function(snesrecomp_guard_header_shadowing target)
    # DEFER CALL expands its arguments when the deferred call RUNS, in the
    # directory scope -- where this function's `target` no longer exists. Bake
    # the name in through a bracket argument instead of passing "${target}".
    cmake_language(EVAL CODE
        "cmake_language(DEFER CALL _snesrecomp_check_header_shadowing [[${target}]])")
endfunction()

function(snesrecomp_target_desktop_host target)
    # The shared desktop host owns portable shortcut bindings. A title with
    # its own host can retain its existing input model without an unused link.
    if(NOT TARGET recomp_input_core)
        add_subdirectory("${RECOMP_SHARED_CORE_ROOT}/recomp-input-core"
            "${CMAKE_BINARY_DIR}/shared-cores/recomp-input-core" EXCLUDE_FROM_ALL)
    endif()
    target_link_libraries(${target} PRIVATE recomp-input::core)
    set(options TIER2)
    cmake_parse_arguments(DH "${options}" "" "" ${ARGN})
    target_sources(${target} PRIVATE
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop/host_main.c
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop/host_clock.c
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop/host_relaunch.c)
    target_include_directories(${target} PRIVATE
        ${SNESRECOMP_RUNNER_ROOT}/src/desktop)
    snesrecomp_target_mmx_config(${target})
    if(DH_TIER2)
        snesrecomp_target_post_mortem(${target} TIER2)
    else()
        snesrecomp_target_post_mortem(${target})
    endif()
    if(ANDROID)
        target_sources(${target} PRIVATE
            ${SNESRECOMP_RUNNER_ROOT}/src/desktop/android_host.c
            ${SNESRECOMP_RUNNER_ROOT}/src/desktop/android_present.c)
    elseif(NOT SNESRECOMP_SDL_GLES2_ONLY)
        snesrecomp_target_opengl(${target})
    endif()
    # Run-ahead and rewind are the host's (snes_runahead.c, snes_rewind.c,
    # on the runtime's own snapshot API) and need no extra library. The
    # rollback ENGINE (lib/retcomm-rbengine) is the netplay rollback session;
    # snesrecomp_enable_recomp_net() links it for every netplay port -- it
    # is no longer a scaffold choice.
    if(NOT MSVC)
        target_link_libraries(${target} PRIVATE m)
    endif()
    snesrecomp_guard_header_shadowing(${target})
endfunction()

# Optional delay-sync netcode (lib/recomp-net submodule). See docs/RECOMP_NET.md.
# Does nothing unless SNESRECOMP_ENABLE_NET=ON or the game calls
# snesrecomp_enable_recomp_net(<target>).
include(${SNESRECOMP_RUNNER_ROOT}/recomp_net.cmake)

# Dear ImGui pre-boot launcher is NOT vendored here. Games that need it add
# RetroPortingToolKit/recomp-ui as a repo-root submodule and call recomp_target_launcher_ui()
# themselves (see docs/LAUNCHER_DESIGN.md).
