cmake_minimum_required(VERSION 3.16)
project(snes_video_settings_tests C CXX)
enable_testing()
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(RECOMP_UI_ROOT "" CACHE PATH "recomp-ui checkout with SNES display-aspect persistence")
# Output geometry is recomp-presentation-core's (display_layout.cpp).
add_executable(video_settings_test video_settings_test.c
    ../../../runner/src/desktop/display_layout.cpp)
target_include_directories(video_settings_test PRIVATE
    ../../../runner/src "${RECOMP_UI_ROOT}/src"
    ../../../external/shared-cores/recomp-presentation-core/include)
if(MSVC)
    target_compile_options(video_settings_test PRIVATE /UNDEBUG)
else()
    target_compile_options(video_settings_test PRIVATE -UNDEBUG)
    target_link_libraries(video_settings_test PRIVATE m)
endif()
add_test(NAME snes_video_settings COMMAND video_settings_test)
