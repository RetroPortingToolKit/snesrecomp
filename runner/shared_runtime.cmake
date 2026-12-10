# Shared service implementations. SNES serializers, scheduling and UI remain
# in their existing adapters; repository-relative pins are the default.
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
foreach(_provider mod persistence diagnostics)
    if(NOT TARGET recomp_${_provider}_core)
        add_subdirectory("${RECOMP_SHARED_CORE_ROOT}/recomp-${_provider}-core"
            "${CMAKE_BINARY_DIR}/shared-cores/recomp-${_provider}-core" EXCLUDE_FROM_ALL)
    endif()
endforeach()
if(_snes_shared_had_testing)
    set(BUILD_TESTING "${_snes_shared_saved_testing}")
else()
    unset(BUILD_TESTING)
endif()
list(APPEND SNESRECOMP_RUNNER_LIBRARIES
    recomp-mod-core::core recomp-persistence-core::core
    recomp-diagnostics-core::core)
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
    set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/src/desktop/host_main.c"
        APPEND PROPERTY COMPILE_DEFINITIONS SNESRECOMP_REVIEW_SOURCE="${_review_source}")
endif()
