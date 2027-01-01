# Configure-only probe: includes the real runner/shared_runtime.cmake, the file
# every title build goes through, so CI can check its Visual Remix configure
# errors (bad RECOMP_REMIX_CORE_DIR, missing recomp-remix-api submodule) and
# its link choice directly. Builds nothing.
cmake_minimum_required(VERSION 3.20)
project(snes_shared_runtime_probe C CXX)
include("${CMAKE_CURRENT_LIST_DIR}/../../../shared_runtime.cmake")
