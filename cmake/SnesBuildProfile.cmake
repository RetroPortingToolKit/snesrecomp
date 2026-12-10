include_guard(GLOBAL)

# Invoke in every title's directory scope. Settings belong to the engine;
# including this file inside one add-game call must not miss later titles.
macro(snesrecomp_configure_build_profile)
    set(SNESRECOMP_BUILD_PURPOSE player CACHE STRING "player or developer")
    set_property(CACHE SNESRECOMP_BUILD_PURPOSE PROPERTY STRINGS player developer)
    if(NOT SNESRECOMP_BUILD_PURPOSE MATCHES "^(player|developer)$")
        message(FATAL_ERROR "SNESRECOMP_BUILD_PURPOSE must be player or developer")
    endif()
    set(SNESRECOMP_BUILD_PROFILE quick CACHE STRING
        "quick: agent engineering; release: optimized human review and player builds")
    set_property(CACHE SNESRECOMP_BUILD_PROFILE PROPERTY STRINGS quick release)
    if(NOT SNESRECOMP_BUILD_PROFILE MATCHES "^(quick|release)$")
        message(FATAL_ERROR "SNESRECOMP_BUILD_PROFILE must be quick or release")
    endif()
    option(SNESRECOMP_PRIVATE_REVIEW "Nonpublishable optimized native review controls" OFF)
    if(SNESRECOMP_PRIVATE_REVIEW AND NOT SNESRECOMP_BUILD_PURPOSE STREQUAL "developer")
        message(FATAL_ERROR "Private review controls require developer purpose")
    endif()
    set(SNESRECOMP_STANDARD_REVIEW OFF)
    if(SNESRECOMP_BUILD_PURPOSE STREQUAL "developer")
        set(SNESRECOMP_STANDARD_REVIEW ON)
    endif()
    add_compile_definitions(SNESRECOMP_STANDARD_REVIEW=$<BOOL:${SNESRECOMP_STANDARD_REVIEW}>)
    set(SNESRECOMP_ENGINE_PATH hle CACHE STRING
        "hle: native with counted interpreter fallback; lle: reference; qa-stop: stop on a miss")
    set_property(CACHE SNESRECOMP_ENGINE_PATH PROPERTY STRINGS hle lle qa-stop)
    if(NOT SNESRECOMP_ENGINE_PATH MATCHES "^(hle|lle|qa-stop)$")
        message(FATAL_ERROR "SNESRECOMP_ENGINE_PATH must be hle, lle or qa-stop")
    endif()
    if(WIN32 AND NOT MINGW)
        message(FATAL_ERROR "Windows SNES builds use MinGW. Select a MinGW GCC or Clang toolchain.")
    endif()
    if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
        set(CMAKE_BUILD_TYPE Release CACHE STRING "Build configuration" FORCE)
    endif()
    if(SNESRECOMP_BUILD_PROFILE STREQUAL "release")
        set(_snes_optimization -O3)
    else()
        set(_snes_optimization -O1)
    endif()
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
        foreach(_snes_language C CXX)
            foreach(_snes_configuration DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
                set(_snes_flags "${CMAKE_${_snes_language}_FLAGS_${_snes_configuration}}")
                string(REGEX REPLACE "(^| )-O([0-3sgz]|fast)( |$)" "\\1${_snes_optimization}\\3" _snes_flags "${_snes_flags}")
                if(NOT _snes_flags MATCHES "(^| )${_snes_optimization}( |$)")
                    string(APPEND _snes_flags " ${_snes_optimization}")
                endif()
                set(CMAKE_${_snes_language}_FLAGS_${_snes_configuration} "${_snes_flags}")
            endforeach()
        endforeach()
    endif()
    # Native Windows CMake does not infer the MinGW dependency prefix from
    # CMAKE_C_COMPILER. Use that toolchain's packages, not the host's MSVC ones.
    if(MINGW)
        get_filename_component(_snes_compiler_bin "${CMAKE_C_COMPILER}" DIRECTORY)
        get_filename_component(_snes_compiler_prefix "${_snes_compiler_bin}/.." ABSOLUTE)
        list(PREPEND CMAKE_PREFIX_PATH "${_snes_compiler_prefix}")
        list(REMOVE_DUPLICATES CMAKE_PREFIX_PATH)
    endif()
    # A property of the actual configuration, including multi-config builds.
    # There are no separate player switches for each diagnostic history.
    set(SNESRECOMP_DEBUG_RINGS "$<AND:$<STREQUAL:${SNESRECOMP_BUILD_PURPOSE},developer>,$<OR:$<CONFIG:Debug>,$<BOOL:${SNES_COSIM}>,$<STREQUAL:${SNESRECOMP_ENGINE_PATH},qa-stop>>>")
    # Legacy single-config callers use this in if(), which cannot evaluate a
    # generator expression. Target wiring must use DEBUG_RINGS for multi-config.
    set(SNESRECOMP_ENABLE_TRACE OFF)
    string(TOLOWER "${CMAKE_BUILD_TYPE}" _snes_build_type)
    if(SNES_COSIM OR SNESRECOMP_ENGINE_PATH STREQUAL "qa-stop" OR
       (NOT CMAKE_CONFIGURATION_TYPES AND _snes_build_type STREQUAL "debug"))
        set(SNESRECOMP_ENABLE_TRACE ON)
    endif()
    add_compile_definitions(
        SNESRECOMP_DEBUG_RINGS=$<BOOL:${SNESRECOMP_DEBUG_RINGS}>
        SNESRECOMP_QA_STOP_ON_MISS=$<STREQUAL:${SNESRECOMP_ENGINE_PATH},qa-stop>
        SNESRECOMP_BUILD_PROFILE="${SNESRECOMP_BUILD_PROFILE}"
        SNESRECOMP_ENGINE_PATH="${SNESRECOMP_ENGINE_PATH}")
    # One named reference build changes all device selectors together.
    if(SNESRECOMP_ENGINE_PATH STREQUAL "lle")
        set(_snes_values FRAME REFERENCE APU_TIME LLE DSP_MIX LLE CRC32 BYTE
            INTERP_READ REFERENCE LEGACY_MODE7 REFERENCE SA1_TIMER REFERENCE
            SUPERFX_IDLE LLE PPU_8BPP LLE DSP1 LLE)
        set(SNESRECOMP_EXECUTION_DEFAULT off)
    else()
        set(_snes_values FRAME AUTO APU_TIME NATIVE DSP_MIX NATIVE CRC32 SLICE8
            INTERP_READ FUSED LEGACY_MODE7 NATIVE SA1_TIMER NATIVE
            SUPERFX_IDLE NATIVE PPU_8BPP HLE DSP1 HLE)
        set(SNESRECOMP_EXECUTION_DEFAULT on)
    endif()
    list(LENGTH _snes_values _snes_value_count)
    math(EXPR _snes_value_last "${_snes_value_count} - 2")
    foreach(_snes_i RANGE 0 ${_snes_value_last} 2)
        list(GET _snes_values ${_snes_i} _snes_name)
        math(EXPR _snes_j "${_snes_i} + 1")
        list(GET _snes_values ${_snes_j} _snes_value)
        set(SNESRECOMP_${_snes_name}_IMPL "${_snes_value}" CACHE STRING
            "Selected by SNESRECOMP_ENGINE_PATH" FORCE)
    endforeach()
    set(SNESRECOMP_EXECUTION_DEFAULT "${SNESRECOMP_EXECUTION_DEFAULT}" CACHE STRING
        "Selected by SNESRECOMP_ENGINE_PATH" FORCE)
    get_property(_snes_profile_written DIRECTORY PROPERTY SNESRECOMP_PROFILE_WRITTEN)
    if(NOT _snes_profile_written)
        file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/snesrecomp-profile-$<CONFIG>.json"
            CONTENT "{\n  \"profile\": \"${SNESRECOMP_BUILD_PROFILE}\",\n  \"build_purpose\": \"${SNESRECOMP_BUILD_PURPOSE}\",\n  \"standard_review\": $<IF:$<BOOL:${SNESRECOMP_STANDARD_REVIEW}>,true,false>,\n  \"configuration\": \"$<CONFIG>\",\n  \"engine_path\": \"${SNESRECOMP_ENGINE_PATH}\",\n  \"debug_rings\": $<IF:${SNESRECOMP_DEBUG_RINGS},true,false>,\n  \"private_review\": $<IF:$<BOOL:${SNESRECOMP_PRIVATE_REVIEW}>,true,false>,\n  \"optimization\": \"${_snes_optimization}\",\n  \"compiler\": \"${CMAKE_C_COMPILER_ID}\"\n}\n")
        set_property(DIRECTORY PROPERTY SNESRECOMP_PROFILE_WRITTEN TRUE)
    endif()
    message(STATUS "snesrecomp: ${SNESRECOMP_BUILD_PROFILE} build, ${SNESRECOMP_ENGINE_PATH} path; debug rings follow the configuration")
endmacro()
