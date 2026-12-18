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

# VST3 interface headers only (IBStream / IComponent / IEditController), no SDK sources are linked. They are Steinberg's
# (MIT) and are not part of this mod: VST3_PLUGINTERFACES_DIR = a folder that contains pluginterfaces/ (your own copy);
# empty = the Cubays checkout's third_party when it has them, else the pinned commit is fetched from GitHub (needs git).
set(VST3_PLUGINTERFACES_DIR "" CACHE PATH "Folder that contains pluginterfaces/ (VST 3 interface headers)")
if(NOT VST3_PLUGINTERFACES_DIR AND EXISTS "${CUBAYS_ROOT}/third_party/pluginterfaces/base/ibstream.h")
  set(VST3_PLUGINTERFACES_DIR "${CUBAYS_ROOT}/third_party")
endif()
if(NOT VST3_PLUGINTERFACES_DIR)
  set(VST3_IF_COMMIT 4f547e8e102b47de4a8b8aaf343c73b700786372)   # tag v3.8.1_build_84
  set(VST3_PLUGINTERFACES_DIR "${CMAKE_CURRENT_BINARY_DIR}/vst3-${VST3_IF_COMMIT}")
  set(pi "${VST3_PLUGINTERFACES_DIR}/pluginterfaces")
  if(NOT EXISTS "${pi}/base/ibstream.h")
    find_package(Git REQUIRED)
    file(REMOVE_RECURSE "${pi}")
    file(MAKE_DIRECTORY "${pi}")
    foreach(step "init;-q" "remote;add;origin;https://github.com/steinbergmedia/vst3_pluginterfaces"
                 "fetch;-q;--depth;1;origin;${VST3_IF_COMMIT}" "-c;advice.detachedHead=false;checkout;-q;FETCH_HEAD")
      execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${pi}" ${step} RESULT_VARIABLE rc ERROR_VARIABLE err)
      if(rc)
        file(REMOVE_RECURSE "${pi}")
        message(FATAL_ERROR "vst-history: could not fetch the VST 3 interface headers (git ${step}: ${err}); "
                            "set VST3_PLUGINTERFACES_DIR to a folder that contains pluginterfaces/")
      endif()
    endforeach()
  endif()
endif()
target_include_directories(vst-history PRIVATE "${VST3_PLUGINTERFACES_DIR}")
