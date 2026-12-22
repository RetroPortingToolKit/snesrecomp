include_guard(GLOBAL)

# Only opt-in importers require Rust. SnesGame's package step collects
# the license from the subproject's recomp_compression_core_SOURCE_DIR.
function(snesrecomp_link_compression target)
    if(NOT TARGET recomp-compression::static)
        set(RECOMP_COMPRESSION_BUILD_STATIC ON)
        add_subdirectory("${RECOMP_SHARED_CORE_ROOT}/recomp-compression-core"
            "${CMAKE_BINARY_DIR}/shared-cores/recomp-compression-core" EXCLUDE_FROM_ALL)
    endif()
    target_link_libraries(${target} PRIVATE recomp-compression::static)
endfunction()

# Developer-only mesh extraction uses the same native sources as the game.
function(snesrecomp_add_mesh_importer target)
    set(_host "${SNESRECOMP_RUNNER_ROOT}/src")
    add_executable(${target} EXCLUDE_FROM_ALL ${ARGN}
        "${_host}/host_mesh.c" "${_host}/host_mesh_builder.c" "${_host}/sha256.c")
    target_include_directories(${target} PRIVATE "${_host}" "${RECOMP_UI_ROOT}/src/third_party")
    include("${RECOMP_SHARED_CORE_ROOT}/recomp-mod-core/cmake/RecompModHash.cmake")
    target_link_libraries(${target} PRIVATE recomp-mod-core::hash)
    snesrecomp_link_compression(${target})
    if(UNIX)
        target_link_libraries(${target} PRIVATE m)
    endif()
endfunction()
