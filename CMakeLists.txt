# SPDX-License-Identifier: MIT
#
# Copyright (c) 2026 runner-66
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

cmake_minimum_required(VERSION 3.16)
project(bibby VERSION 0.4.0 LANGUAGES CXX)

# One source tree for every target:
#   desktop:  cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
#   Android:  cmake -B build-android -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK/build/cmake/android.toolchain.cmake \
#                   -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26
#   iOS:      cmake -B build-ios -G Xcode -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_ARCHITECTURES=arm64
#   wasm:     emcmake cmake -B build-wasm -DCMAKE_BUILD_TYPE=Release
#   Windows:  cmake -B build -A x64 && cmake --build build --config Release

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Off by default on phones, where only the library is wanted. On Android -DBIBBY_TOOLS=ON builds them as
# command line programs that run over adb shell (see docs/testing.md).
if(ANDROID OR IOS OR EMSCRIPTEN)
  set(BIBBY_TOOLS_DEFAULT OFF)
else()
  set(BIBBY_TOOLS_DEFAULT ON)
endif()
option(BIBBY_TOOLS "Build the CLI, tests and benchmark" ${BIBBY_TOOLS_DEFAULT})
# A shared library is what a JNI wrapper loads. Default on for Android.
option(BIBBY_BUILD_SHARED "Also build the shared library (libbibby.so, bibby.dll)" ${ANDROID})
option(BIBBY_WARNINGS "Compile every target with warnings on" ON)
option(BIBBY_WERROR "Treat warnings as errors" OFF)
option(BIBBY_SANITIZE "Build everything with AddressSanitizer and UBSan (GCC, Clang)" OFF)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(BIBBY_IS_TOP_LEVEL ON)
endif()
option(BIBBY_INSTALL "Generate install rules" ${BIBBY_IS_TOP_LEVEL})

set(BIBBY_GNU_LIKE $<COMPILE_LANG_AND_ID:CXX,GNU,Clang,AppleClang>)
set(BIBBY_MSVC $<COMPILE_LANG_AND_ID:CXX,MSVC>)

# The engine never reads errno or floating-point exception flags. Saying so lets the compiler
# vectorise the per-bin loops (comparisons and square roots no longer need a branch each).
set(BIBBY_MATH_FLAGS $<${BIBBY_GNU_LIKE}:-fno-math-errno -fno-trapping-math>)

# Flags every target gets
function(bibby_flags tgt)
  if(BIBBY_WARNINGS)
    target_compile_options(${tgt} PRIVATE
      $<${BIBBY_GNU_LIKE}:-Wall -Wextra -Wshadow>
      $<${BIBBY_MSVC}:/W4>)
    if(BIBBY_WERROR)
      target_compile_options(${tgt} PRIVATE $<${BIBBY_GNU_LIKE}:-Werror> $<${BIBBY_MSVC}:/WX>)
    endif()
  endif()
  if(BIBBY_SANITIZE AND NOT MSVC)
    target_compile_options(${tgt} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(${tgt} PRIVATE -fsanitize=address,undefined)
  endif()
  if(MSVC)
    target_compile_definitions(${tgt} PRIVATE _CRT_SECURE_NO_WARNINGS)
  endif()
endfunction()

# The engine itself: no RTTI, math flags, same sources in the static and the shared library
function(bibby_engine tgt)
  target_include_directories(${tgt} PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
  target_compile_options(${tgt} PRIVATE $<${BIBBY_GNU_LIKE}:-fno-rtti> ${BIBBY_MATH_FLAGS})
  if(EMSCRIPTEN)
    target_compile_options(${tgt} PRIVATE -msimd128)
  endif()
  bibby_flags(${tgt})
endfunction()

set(BIBBY_SOURCES src/api.cpp src/engine.cpp src/frontend.cpp src/grains.cpp src/lowband.cpp src/resampler.cpp)

add_library(bibby STATIC ${BIBBY_SOURCES})
bibby_engine(bibby)
set_target_properties(bibby PROPERTIES POSITION_INDEPENDENT_CODE ON)
# With MSVC the DLL's import library is bibby.lib too, and the two would overwrite each other
if(MSVC)
  set_target_properties(bibby PROPERTIES OUTPUT_NAME bibby_static)
endif()

if(BIBBY_BUILD_SHARED)
  # Before 1.0 a minor version can change the API (0.4.0 removed bibby_set_limiter), so the soname carries it:
  # libbibby.so.0.4. From 1.0 on, the major version alone. Android has no versioned sonames.
  if(PROJECT_VERSION_MAJOR EQUAL 0)
    set(BIBBY_SOVERSION ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR})
  else()
    set(BIBBY_SOVERSION ${PROJECT_VERSION_MAJOR})
  endif()
  add_library(bibby_shared SHARED ${BIBBY_SOURCES})
  bibby_engine(bibby_shared)
  target_compile_definitions(bibby_shared PRIVATE BIBBY_BUILD_DLL)
  # Only the C API in bibby.h is exported (BIBBY_API)
  set_target_properties(bibby_shared PROPERTIES OUTPUT_NAME bibby
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
    VERSION ${PROJECT_VERSION} SOVERSION ${BIBBY_SOVERSION})
  # A statically linked C++ runtime (the NDK's default) would otherwise export its own symbols. Another
  # library in the same app that carries its own copy of them could then end up calling these.
  target_link_options(bibby_shared PRIVATE
    $<$<OR:$<PLATFORM_ID:Android>,$<PLATFORM_ID:Linux>>:-Wl,--exclude-libs,ALL>)
endif()

if(BIBBY_TOOLS AND NOT IOS AND NOT EMSCRIPTEN)
  add_executable(bibby_run cli/bibby_run.cpp)
  target_link_libraries(bibby_run PRIVATE bibby)
  add_executable(bibby_tests tests/tests.cpp)
  find_package(Threads REQUIRED)  # the tests run on several threads
  target_link_libraries(bibby_tests PRIVATE bibby Threads::Threads)
  target_include_directories(bibby_tests PRIVATE src)
  add_executable(bibby_bench bench/bench.cpp)
  target_link_libraries(bibby_bench PRIVATE bibby)
  foreach(t bibby_run bibby_tests bibby_bench)
    bibby_flags(${t})
  endforeach()
  enable_testing()
  add_test(NAME unit COMMAND bibby_tests)
endif()

if(EMSCRIPTEN)
  # Fixed wasm heap, in bytes. One stereo source at 44.1 kHz takes 2.9 MB (bibby_memory_size), at 96 kHz 5.6 MB.
  set(BIBBY_WASM_MEMORY 33554432 CACHE STRING "Fixed heap size of the wasm modules, in bytes")
  set(BIBBY_WASM_API _bibby_create,_bibby_create_frame,_bibby_destroy,_bibby_memory_size,_bibby_set_ratios,_bibby_set_deck,_bibby_set_crisp,_bibby_set_follow,_bibby_process,_bibby_get_position,_bibby_seek,_bibby_seek_cut,_bibby_latency,_bibby_fft_size,_bibby_get_stats)

  # The engine with its C API and nothing else. The host supplies a fill function pointer from inside the module, so
  # the input has to live in the wasm heap: fine for short clips, not for a song. For an AudioWorklet that plays
  # tracks, use bibby_worklet.
  add_executable(bibby_wasm ${BIBBY_SOURCES})
  # The AudioWorklet module: the engine plus web/host.cpp, whose input comes from JavaScript through the imported
  # env.fill, so the track stays in JavaScript memory. web/bibby-processor.js runs it; the browser demo and the npm
  # package use it.
  add_executable(bibby_worklet ${BIBBY_SOURCES} web/host.cpp)
  target_link_options(bibby_wasm PRIVATE "-sEXPORTED_FUNCTIONS=[${BIBBY_WASM_API},_malloc,_free]")
  target_link_options(bibby_worklet PRIVATE
    "-sEXPORTED_FUNCTIONS=[${BIBBY_WASM_API},_web_create,_web_max_channels,_web_block_size,_web_output,_web_process,_web_stat]")
  foreach(t bibby_wasm bibby_worklet)
    target_include_directories(${t} PRIVATE include)
    target_compile_options(${t} PRIVATE -msimd128 -fno-exceptions -fno-rtti ${BIBBY_MATH_FLAGS})
    bibby_flags(${t})
    set_target_properties(${t} PROPERTIES SUFFIX ".wasm")
    target_link_options(${t} PRIVATE --no-entry -sSTANDALONE_WASM -sALLOW_MEMORY_GROWTH=0
      -sINITIAL_MEMORY=${BIBBY_WASM_MEMORY})
  endforeach()
endif()

if(BIBBY_INSTALL)
  include(GNUInstallDirs)
  set(BIBBY_INSTALL_TARGETS bibby)
  if(BIBBY_BUILD_SHARED)
    list(APPEND BIBBY_INSTALL_TARGETS bibby_shared)
  endif()
  install(TARGETS ${BIBBY_INSTALL_TARGETS} EXPORT bibbyTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
  install(FILES include/bibby.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
  if(TARGET bibby_run)
    install(TARGETS bibby_run RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
  endif()
  install(EXPORT bibbyTargets NAMESPACE bibby:: FILE bibbyTargets.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/bibby)
  file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/bibbyConfig.cmake
    "include(\"\${CMAKE_CURRENT_LIST_DIR}/bibbyTargets.cmake\")\n")
  # find_package(bibby 0.4) takes any 0.4.x: before 1.0 a minor version can change the API
  include(CMakePackageConfigHelpers)
  write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/bibbyConfigVersion.cmake
    COMPATIBILITY SameMinorVersion)
  install(FILES ${CMAKE_CURRENT_BINARY_DIR}/bibbyConfig.cmake ${CMAKE_CURRENT_BINARY_DIR}/bibbyConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/bibby)
endif()
