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
project(bibby VERSION 0.1.0 LANGUAGES CXX)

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

set(BIBBY_SOURCES src/api.cpp src/engine.cpp src/frontend.cpp src/grains.cpp src/limiter.cpp src/lowband.cpp src/resampler.cpp)

add_library(bibby STATIC ${BIBBY_SOURCES})
bibby_engine(bibby)
set_target_properties(bibby PROPERTIES POSITION_INDEPENDENT_CODE ON)
# With MSVC the DLL's import library is bibby.lib too, and the two would overwrite each other
if(MSVC)
  set_target_properties(bibby PROPERTIES OUTPUT_NAME bibby_static)
endif()

if(BIBBY_BUILD_SHARED)
  add_library(bibby_shared SHARED ${BIBBY_SOURCES})
  bibby_engine(bibby_shared)
  target_compile_definitions(bibby_shared PRIVATE BIBBY_BUILD_DLL)
  # Only the C API in bibby.h is exported (BIBBY_API)
  set_target_properties(bibby_shared PROPERTIES OUTPUT_NAME bibby
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
    VERSION ${PROJECT_VERSION} SOVERSION 0)
  # A statically linked C++ runtime (the NDK's default) would otherwise export its own symbols. Another
  # library in the same app that carries its own copy of them could then end up calling these.
  target_link_options(bibby_shared PRIVATE
    $<$<OR:$<PLATFORM_ID:Android>,$<PLATFORM_ID:Linux>>:-Wl,--exclude-libs,ALL>)
endif()

if(BIBBY_TOOLS AND NOT IOS AND NOT EMSCRIPTEN)
  add_executable(bibby_run cli/bibby_run.cpp)
  target_link_libraries(bibby_run PRIVATE bibby)
  add_executable(bibby_tests tests/tests.cpp)
  target_link_libraries(bibby_tests PRIVATE bibby)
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
  # Plain wasm module for an AudioWorklet: C exports, no JS runtime in the audio thread.
  add_executable(bibby_wasm ${BIBBY_SOURCES})
  target_include_directories(bibby_wasm PRIVATE include)
  target_compile_options(bibby_wasm PRIVATE -msimd128 -fno-exceptions -fno-rtti ${BIBBY_MATH_FLAGS})
  bibby_flags(bibby_wasm)
  set_target_properties(bibby_wasm PROPERTIES SUFFIX ".wasm")
  target_link_options(bibby_wasm PRIVATE --no-entry -sSTANDALONE_WASM -sALLOW_MEMORY_GROWTH=0
    -sINITIAL_MEMORY=33554432
    "-sEXPORTED_FUNCTIONS=[_bibby_create,_bibby_destroy,_bibby_set_ratios,_bibby_process,_bibby_get_position,_bibby_seek,_bibby_latency,_bibby_set_deck,_bibby_set_crisp,_bibby_fft_size,_bibby_get_stats,_malloc,_free]")

  # The module behind the browser demo in web/. Same engine and flags, plus web/host.cpp.
  add_executable(bibby_web ${BIBBY_SOURCES} web/host.cpp)
  target_include_directories(bibby_web PRIVATE include)
  target_compile_options(bibby_web PRIVATE -msimd128 -fno-exceptions -fno-rtti ${BIBBY_MATH_FLAGS})
  bibby_flags(bibby_web)
  set_target_properties(bibby_web PROPERTIES SUFFIX ".wasm")
  target_link_options(bibby_web PRIVATE --no-entry -sSTANDALONE_WASM -sALLOW_MEMORY_GROWTH=0
    -sINITIAL_MEMORY=33554432
    "-sEXPORTED_FUNCTIONS=[_web_create,_web_output,_web_process,_web_stat,_bibby_destroy,_bibby_set_deck,_bibby_set_crisp,_bibby_set_limiter,_bibby_seek,_bibby_get_position,_bibby_latency,_bibby_fft_size]")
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
  install(FILES ${CMAKE_CURRENT_BINARY_DIR}/bibbyConfig.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/bibby)
endif()
