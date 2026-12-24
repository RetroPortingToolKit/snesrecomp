include_guard(GLOBAL)

# Finalize after the title has configured its UI, profile and cache. A shared
# lobby source cannot carry target-specific definitions: two games may compile
# it in the same directory. Each netplay target gets its own tiny C provider.
function(snesrecomp_register_build_identity target)
    cmake_parse_arguments(ID "NETPLAY" "" "SOURCES" ${ARGN})
    if(CMAKE_VERSION VERSION_LESS "3.19")
        message(FATAL_ERROR "SNES build identity requires CMake 3.19 or newer")
    endif()
    if(ID_SOURCES)
        foreach(_source IN LISTS ID_SOURCES)
            get_filename_component(_source "${_source}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
            set_property(TARGET ${target} APPEND PROPERTY SNESRECOMP_IDENTITY_SOURCES "${_source}")
        endforeach()
    endif()
    if(ID_NETPLAY)
        set_property(TARGET ${target} PROPERTY SNESRECOMP_NETPLAY_IDENTITY TRUE)
    endif()
    set_property(TARGET ${target} PROPERTY SNESRECOMP_IDENTITY_ENGINE_ROOT "${SNESRECOMP_FRAMEWORK_ROOT}")
    set_property(TARGET ${target} PROPERTY SNESRECOMP_IDENTITY_UI_ROOT "${RECOMP_UI_ROOT}")
    get_target_property(_scheduled ${target} SNESRECOMP_IDENTITY_SCHEDULED)
    if(NOT _scheduled)
        set_property(TARGET ${target} PROPERTY SNESRECOMP_IDENTITY_SCHEDULED TRUE)
        # DEFER otherwise resolves function-local target arguments after they
        # have gone out of scope. Quote the target and owning directory now.
        cmake_language(EVAL CODE
            "cmake_language(DEFER DIRECTORY [[${CMAKE_CURRENT_SOURCE_DIR}]] CALL _snesrecomp_finalize_build_identity [[${target}]])")
    endif()
endfunction()

# Revision and uncommitted changes of one source checkout. A repository whose
# first commit is not made yet ("unborn" HEAD) is identified by its files: the
# status and the SHA-256 of every file Git would add (nested checkouts are
# identified separately, as a base title).
function(_snesrecomp_checkout_identity root out_revision out_changes)
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --verify -q HEAD
        WORKING_DIRECTORY "${root}" RESULT_VARIABLE _born OUTPUT_QUIET ERROR_QUIET)
    if(_born EQUAL 0)
        execute_process(COMMAND "${GIT_EXECUTABLE}" describe --always --dirty --abbrev=12
            WORKING_DIRECTORY "${root}" OUTPUT_VARIABLE _revision
            OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
        execute_process(COMMAND "${GIT_EXECUTABLE}" diff --binary HEAD
            WORKING_DIRECTORY "${root}" OUTPUT_VARIABLE _changes
            COMMAND_ERROR_IS_FATAL ANY)
    else()
        execute_process(COMMAND "${GIT_EXECUTABLE}" status --porcelain --untracked-files=all
            WORKING_DIRECTORY "${root}" OUTPUT_VARIABLE _changes
            COMMAND_ERROR_IS_FATAL ANY)
        execute_process(COMMAND "${GIT_EXECUTABLE}" -c core.quotepath=false ls-files
                --cached --others --exclude-standard
            WORKING_DIRECTORY "${root}" OUTPUT_VARIABLE _files
            OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
        string(REPLACE "\n" ";" _files "${_files}")
        list(SORT _files)
        foreach(_name IN LISTS _files)
            if(NOT IS_SYMLINK "${root}/${_name}" AND NOT IS_DIRECTORY "${root}/${_name}"
               AND EXISTS "${root}/${_name}")
                file(SHA256 "${root}/${_name}" _hash)
                string(APPEND _changes "${_name}=${_hash};")
            endif()
        endforeach()
        string(SHA256 _revision "${_changes}")
        string(SUBSTRING "${_revision}" 0 12 _revision)
        set(_revision "unborn-${_revision}")
    endif()
    set(${out_revision} "${_revision}" PARENT_SCOPE)
    set(${out_changes} "${_changes}" PARENT_SCOPE)
endfunction()

function(_snesrecomp_finalize_build_identity target)
    get_target_property(_title_root ${target} SOURCE_DIR)
    get_target_property(_output_root ${target} BINARY_DIR)
    get_target_property(_engine_root ${target} SNESRECOMP_IDENTITY_ENGINE_ROOT)
    get_target_property(_ui_root ${target} SNESRECOMP_IDENTITY_UI_ROOT)
    get_target_property(_identity_sources ${target} SNESRECOMP_IDENTITY_SOURCES)
    get_target_property(_netplay_identity ${target} SNESRECOMP_NETPLAY_IDENTITY)
    file(READ "${_title_root}/VERSION" _version)
    string(STRIP "${_version}" _version)
    find_package(Git REQUIRED)
    foreach(_kind game engine)
        if(_kind STREQUAL game)
            set(_root "${_title_root}")
        else()
            set(_root "${_engine_root}")
        endif()
        _snesrecomp_checkout_identity("${_root}" _${_kind}_revision _${_kind}_changes)
    endforeach()
    # A derived title (title.json "base_title") is built from its base title's
    # checkout as well: that checkout's revision and changes are part of what
    # was compiled.
    get_target_property(_base_root ${target} SNESRECOMP_IDENTITY_BASE_ROOT)
    if(_base_root)
        _snesrecomp_checkout_identity("${_base_root}" _base_revision _base_changes)
        string(APPEND _game_revision "+${_base_revision}")
        string(APPEND _game_changes "${_base_changes}")
    endif()
    set(_build_id "${_version} ${_game_revision} ${_engine_revision} ${CMAKE_SYSTEM_NAME}-${CMAKE_SYSTEM_PROCESSOR}-${CMAKE_C_COMPILER_ID}-${CMAKE_C_COMPILER_VERSION}-${CMAKE_BUILD_TYPE}-${SNESRECOMP_BUILD_PROFILE}-${SNESRECOMP_ENGINE_PATH}")
    set(_identity_inputs "${_build_id};${target};${_game_changes};${_engine_changes}")
    get_cmake_property(_cache_variables CACHE_VARIABLES)
    list(SORT _cache_variables)
    foreach(_key IN LISTS _cache_variables)
        string(APPEND _identity_inputs ";${_key}=${${_key}}")
    endforeach()
    string(SHA256 _snapshot_id "${_identity_inputs}")
    string(SUBSTRING "${_snapshot_id}" 0 24 _snapshot_id)
    string(SHA256 _source_id "${_version};${_game_revision};${_engine_revision};${_game_changes};${_engine_changes}")
    # Describe the UI actually compiled, including an external SDK checkout.
    # A title need not carry a root-level recomp-ui gitlink.
    set(_ui_revision "none")
    set(_ui_changes "")
    if(_ui_root AND IS_DIRECTORY "${_ui_root}")
        execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse HEAD
            WORKING_DIRECTORY "${_ui_root}" OUTPUT_VARIABLE _ui_revision
            OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE _ui_git_result)
        execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --show-toplevel
            WORKING_DIRECTORY "${_ui_root}" OUTPUT_VARIABLE _ui_git_root
            OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        file(REAL_PATH "${_ui_root}" _ui_actual_root)
        if(_ui_git_result EQUAL 0 AND _ui_git_root STREQUAL _ui_actual_root)
            execute_process(COMMAND "${GIT_EXECUTABLE}" diff --binary HEAD
                WORKING_DIRECTORY "${_ui_root}" OUTPUT_VARIABLE _ui_changes
                COMMAND_ERROR_IS_FATAL ANY)
            execute_process(COMMAND "${GIT_EXECUTABLE}" status --porcelain --untracked-files=all
                WORKING_DIRECTORY "${_ui_root}" OUTPUT_VARIABLE _ui_status
                COMMAND_ERROR_IS_FATAL ANY)
            string(APPEND _ui_changes "${_ui_status}")
            execute_process(COMMAND "${GIT_EXECUTABLE}" -c core.quotepath=false ls-files --others --exclude-standard
                WORKING_DIRECTORY "${_ui_root}" OUTPUT_VARIABLE _ui_untracked
                OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
            string(REPLACE "\n" ";" _ui_untracked "${_ui_untracked}")
            foreach(_ui_name IN LISTS _ui_untracked)
                if(NOT IS_SYMLINK "${_ui_root}/${_ui_name}" AND EXISTS "${_ui_root}/${_ui_name}")
                    file(SHA256 "${_ui_root}/${_ui_name}" _ui_hash)
                    string(APPEND _ui_changes "${_ui_name}=${_ui_hash};")
                endif()
            endforeach()
        else()
            file(GLOB_RECURSE _ui_sources LIST_DIRECTORIES false
                "${_ui_root}/src/*" "${_ui_root}/CMakeLists.txt")
            list(SORT _ui_sources)
            set(_ui_changes "")
            foreach(_ui_source IN LISTS _ui_sources)
                file(RELATIVE_PATH _ui_name "${_ui_root}" "${_ui_source}")
                file(SHA256 "${_ui_source}" _ui_hash)
                string(APPEND _ui_changes "${_ui_name}=${_ui_hash};")
            endforeach()
            string(SHA256 _ui_revision "${_ui_changes}")
            set(_ui_revision "source-${_ui_revision}")
        endif()
    endif()
    string(SHA256 _compatibility_id "${_identity_inputs};ui=${_ui_revision};${_ui_changes}")
    if(_identity_sources)
        list(REMOVE_DUPLICATES _identity_sources)
        set_property(SOURCE ${_identity_sources} APPEND PROPERTY COMPILE_DEFINITIONS
            SNESRECOMP_SOURCE_BUILD_ID="${_version} ${_game_revision} ${_engine_revision} ${_source_id}"
            SNESRECOMP_SOURCE_DIGEST="${_source_id}"
            SNESRECOMP_COMPATIBILITY_DIGEST="${_compatibility_id}"
            SNESRECOMP_UI_REVISION="${_ui_revision}"
            SNESRECOMP_ENGINE_REVISION="${_engine_revision}"
            SNESRECOMP_GAME_BUILD_ID="${_build_id} ${_snapshot_id}"
            SNESRECOMP_SNAPSHOT_ID="${_snapshot_id}")
    endif()
    if(_netplay_identity)
        set(_provider "${_output_root}/${target}-netplay-identity.c")
        file(GENERATE OUTPUT "${_provider}" CONTENT
            "/* Generated shared-engine netplay identity; no title code or data. */\nconst char *snesrecomp_netplay_build_digest(void) { return \"${_compatibility_id}\"; }\n")
        set_source_files_properties("${_provider}" PROPERTIES GENERATED TRUE)
        target_sources(${target} PRIVATE "${_provider}")
    endif()
endfunction()

# The legacy directory-scope NET option has no target when runner.cmake is
# included. Bind only the actual targets that later compile its lobby glue.
function(_snesrecomp_register_directory_netplay_identities)
    get_property(_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_target IN LISTS _targets)
        get_target_property(_sources ${_target} SOURCES)
        foreach(_source IN LISTS _sources)
            get_filename_component(_source "${_source}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
            if(_source STREQUAL "${SNESRECOMP_RUNNER_ROOT}/src/netplay/snes_host_lobby.c")
                snesrecomp_register_build_identity(${_target} NETPLAY)
                break()
            endif()
        endforeach()
    endforeach()
endfunction()
