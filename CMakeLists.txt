cmake_minimum_required(VERSION 3.21)
project(vst-history LANGUAGES CXX)

# Standalone build: cmake -S . -B build -G "NMake Makefiles" [-DCUBAYS_ROOT=<path to Cubays>]
if(NOT CUBAYS_ROOT)
  set(CUBAYS_ROOT "${CMAKE_CURRENT_LIST_DIR}" CACHE PATH "Folder with cmake/CubaysMod.cmake and sdk/ (this repository)")
endif()
include("${CUBAYS_ROOT}/cmake/CubaysMod.cmake")

cubays_add_mod(vst-history SOURCES src/vsthistory.cpp src/vh_logic.cpp)

# Offline selftest of the decision logic (src/vh_logic.*: standard library only, no Cubase, no Windows header, no SDK):
# build/vst-history-selftest.exe. It runs with every build of this mod (the DLL depends on it; a target with no output is
# always out of date), so a failed check fails the build. No test framework: plain checks, exit code 0 = all passed.
add_executable(vst-history-selftest tests/vh_logic_selftest.cpp src/vh_logic.cpp)
target_include_directories(vst-history-selftest PRIVATE src)
set_target_properties(vst-history-selftest PROPERTIES
  OUTPUT_NAME "vst-history-selftest"
  CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON
  MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
target_compile_options(vst-history-selftest PRIVATE /utf-8 /W3 /permissive-)
add_custom_target(vst-history-selftests ALL
  COMMAND vst-history-selftest
  COMMENT "Running the vst-history selftest")
add_dependencies(vst-history vst-history-selftests)
