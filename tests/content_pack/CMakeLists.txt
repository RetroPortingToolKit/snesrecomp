cmake_minimum_required(VERSION 3.20)
project(ContentPackTests C CXX)
enable_testing()
# This fixture links the production checked hash API, including its C++
# wrapper. Keep dependency-test registration local to the dependency's own CI.
function(add_fixture_mod_core)
    set(BUILD_TESTING OFF)
    add_subdirectory(../../external/shared-cores/recomp-mod-core mod-core EXCLUDE_FROM_ALL)
endfunction()
add_fixture_mod_core()
add_executable(content_pack_tests content_pack_test.c ../../runner/src/content_pack.c
    ../../runner/src/content_patch.c ../../runner/src/sha256.c)
target_include_directories(content_pack_tests PRIVATE ../../runner/src)
target_link_libraries(content_pack_tests PRIVATE recomp_mod_core)
if(NOT MSVC)
    target_compile_options(content_pack_tests PRIVATE -Wall -Wextra -Werror)
endif()
add_test(NAME content_pack COMMAND content_pack_tests)
