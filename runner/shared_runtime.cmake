# Shared service implementations. SNES serializers, scheduling and UI remain
# in their existing adapters; repository-relative pins are the default.
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/SnesSourceDefinitions.cmake")
set(RECOMP_SHARED_CORE_ROOT "${CMAKE_CURRENT_LIST_DIR}/../external/shared-cores"
    CACHE PATH "Pinned shared runtime service source root")
# Restore exactly: a title that includes the runtime before include(CTest)
# must still get CTest's BUILD_TESTING option, not an empty shadow variable.
set(_snes_shared_had_testing FALSE)
if(DEFINED BUILD_TESTING)
    set(_snes_shared_had_testing TRUE)
    set(_snes_shared_saved_testing "${BUILD_TESTING}")
endif()
set(BUILD_TESTING OFF)
set(RECOMP_DIAGNOSTICS_REVIEW ${SNESRECOMP_STANDARD_REVIEW} CACHE BOOL "Developer review facade" FORCE)
set(RECOMP_DIAGNOSTICS_BUILD_PURPOSE ${SNESRECOMP_BUILD_PURPOSE} CACHE STRING "Build purpose" FORCE)
set(RECOMP_INPUT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(RECOMP_AUDIO_BUILD_TESTS OFF CACHE BOOL "" FORCE)
if(ANDROID)
    # Use the title's SDL2 target, already configured by its NDK dependencies.
    if(NOT TARGET recomp::platform)
        add_subdirectory("${RECOMP_SHARED_CORE_ROOT}/recomp-platform-core"
            "${CMAKE_BINARY_DIR}/shared-cores/recomp-platform-core" EXCLUDE_FROM_ALL)
    endif()
    list(APPEND SNESRECOMP_RUNNER_LIBRARIES recomp::platform)
endif()
foreach(_provider mod persistence diagnostics audio)
    if(NOT TARGET recomp_${_provider}_core)
        add_subdirectory("${RECOMP_SHARED_CORE_ROOT}/recomp-${_provider}-core"
            "${CMAKE_BINARY_DIR}/shared-cores/recomp-${_provider}-core" EXCLUDE_FROM_ALL)
    endif()
endforeach()
if(NOT TARGET retro_presentation)
    add_subdirectory("${RECOMP_SHARED_CORE_ROOT}/recomp-presentation-core"
        "${CMAKE_BINARY_DIR}/shared-cores/recomp-presentation-core" EXCLUDE_FROM_ALL)
endif()
set(RECOMP_REMIX_CORE_DIR "" CACHE PATH
    "Optional path to private recomp-remix-core checkout (git-ignored; empty compiles the public stub)")
option(SNESRECOMP_REMIX_USE_SAMPLE_CORE
    "Link the small public recomp-remix-api sample core instead of the stub (for public tests only)"
    OFF)
if(NOT TARGET recomp-remix-api::headers)
    if(NOT EXISTS "${RECOMP_SHARED_CORE_ROOT}/recomp-remix-api/CMakeLists.txt")
        message(FATAL_ERROR
            "Missing recomp-remix-api submodule at '${RECOMP_SHARED_CORE_ROOT}/recomp-remix-api'. "
            "Run `git submodule update --init --recursive` (or `git submodule update --init external/shared-cores/recomp-remix-api`) and re-configure.")
    endif()
    if(SNESRECOMP_REMIX_USE_SAMPLE_CORE)
        set(RECOMP_REMIX_API_BUILD_SAMPLE ON CACHE BOOL "" FORCE)
    endif()
    add_subdirectory("${RECOMP_SHARED_CORE_ROOT}/recomp-remix-api"
        "${CMAKE_BINARY_DIR}/shared-cores/recomp-remix-api" EXCLUDE_FROM_ALL)
endif()
if(NOT TARGET snesrecomp_remix_impl)
    add_library(snesrecomp_remix_impl INTERFACE)
    if(RECOMP_REMIX_CORE_DIR)
        if(NOT EXISTS "${RECOMP_REMIX_CORE_DIR}/CMakeLists.txt")
            message(FATAL_ERROR
                "RECOMP_REMIX_CORE_DIR='${RECOMP_REMIX_CORE_DIR}' does not contain CMakeLists.txt")
        endif()
        if(NOT TARGET recomp-remix-core::core)
            set(_snes_remix_purpose "${SNESRECOMP_BUILD_PURPOSE}")
            if(NOT _snes_remix_purpose)
                set(_snes_remix_purpose "player")
            endif()
            set(RECOMP_REMIX_BUILD_PURPOSE "${_snes_remix_purpose}" CACHE STRING "Build purpose" FORCE)
            set(RECOMP_REMIX_ENABLE_DEV_TOOLS OFF CACHE BOOL "" FORCE)
            add_subdirectory("${RECOMP_REMIX_CORE_DIR}"
                "${CMAKE_BINARY_DIR}/private-cores/recomp-remix-core" EXCLUDE_FROM_ALL)
        endif()
        target_link_libraries(snesrecomp_remix_impl INTERFACE recomp-remix-core::core)
        message(STATUS "snesrecomp: Visual Remix linked: recomp-remix-core (${RECOMP_REMIX_CORE_DIR})")
    elseif(SNESRECOMP_REMIX_USE_SAMPLE_CORE)
        target_link_libraries(snesrecomp_remix_impl INTERFACE recomp-remix-api::sample_core)
        message(STATUS "snesrecomp: Visual Remix linked: recomp-remix-api::sample_core")
    else()
        target_link_libraries(snesrecomp_remix_impl INTERFACE recomp-remix-api::stub)
        message(STATUS "snesrecomp: Visual Remix linked: recomp-remix-api::stub")
    endif()
endif()
if(_snes_shared_had_testing)
    set(BUILD_TESTING "${_snes_shared_saved_testing}")
else()
    unset(BUILD_TESTING)
endif()
# Host presentation (output geometry, frame pacing, capture fit, PNG) and host
# audio delivery come from recomp-presentation-core and recomp-audio-core; PPU
# rendering and S-DSP synthesis stay in the engine.
function(_snesrecomp_link_host_cores dir runner_dir)
    # Title tools and unit tests compile engine headers and sources
    # (display_aspect.h, host_clock.c, common_rtl.c) without the runner
    # library list. Give every executable of the title and of the engine's
    # runner test directories the adapter and the cores' include paths.
    # Dependency subprojects (FetchContent, shared cores, recomp-ui) are
    # left alone: their exported targets must not name this library.
    get_property(_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_target IN LISTS _targets)
        get_target_property(_type ${_target} TYPE)
        if(_type STREQUAL "EXECUTABLE")
            set_property(TARGET ${_target} APPEND PROPERTY LINK_LIBRARIES snesrecomp_host_cores)
        endif()
    endforeach()
    get_property(_subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(_sub IN LISTS _subdirs)
        cmake_path(IS_PREFIX runner_dir "${_sub}" NORMALIZE _engine)
        cmake_path(IS_PREFIX CMAKE_SOURCE_DIR "${_sub}" NORMALIZE _title)
        set(_dependency FALSE)
        if(_title AND NOT _engine)
            file(RELATIVE_PATH _rel "${CMAKE_SOURCE_DIR}" "${_sub}")
            if(_rel MATCHES "(^|/)(external|recomp-ui|_deps|third_party)(/|$)")
                set(_dependency TRUE)
            endif()
        endif()
        if((_engine OR _title) AND NOT _dependency)
            _snesrecomp_link_host_cores("${_sub}" "${runner_dir}")
        endif()
    endforeach()
endfunction()
if(NOT TARGET snesrecomp_host_cores)
    add_library(snesrecomp_host_cores STATIC
        "${CMAKE_CURRENT_LIST_DIR}/src/desktop/display_layout.cpp")
    target_compile_features(snesrecomp_host_cores PUBLIC cxx_std_17)
    target_link_libraries(snesrecomp_host_cores PUBLIC
        retro-runtime::presentation recomp-audio::core)
    cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _snesrecomp_link_host_cores
        "${CMAKE_SOURCE_DIR}" "${CMAKE_CURRENT_LIST_DIR}")
endif()
list(APPEND SNESRECOMP_RUNNER_LIBRARIES
    recomp-mod-core::core recomp-persistence-core::core
    recomp-diagnostics-core::core snesrecomp_host_cores snesrecomp_remix_impl)
if(SNESRECOMP_STANDARD_REVIEW)
    list(APPEND SNESRECOMP_RUNNER_LIBRARIES recomp-diagnostics-core::review)
    find_package(Git REQUIRED)
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/.." OUTPUT_VARIABLE _review_source
        OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${GIT_EXECUTABLE}" symbolic-ref -q HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/.." OUTPUT_VARIABLE _review_branch
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    foreach(_ref HEAD "${_review_branch}")
        execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --git-path "${_ref}"
            WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/.." OUTPUT_VARIABLE _review_ref
            OUTPUT_STRIP_TRAILING_WHITESPACE)
        get_filename_component(_review_ref "${_review_ref}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_LIST_DIR}/..")
        if(EXISTS "${_review_ref}")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_review_ref}")
        endif()
    endforeach()
    snesrecomp_source_definitions(SOURCES "${CMAKE_CURRENT_LIST_DIR}/src/desktop/host_main.c"
        DEFINITIONS SNESRECOMP_REVIEW_SOURCE="${_review_source}")
endif()
