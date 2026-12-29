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

# Gradle passes Debug for the debug variant, which would build the engine without optimisation and make
# every number useless. Both variants get the engine at -O2 or better.
set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)

project(bibbybench LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(BIBBY_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../../../../..)

# Every engine variant is its own library, libbibby_<name>.so, built from an engine tree with its own definitions.
# The app loads them with dlopen, so one APK can compare them on the same device. Keep the list in step with
# kVariants in bench_jni.cpp.
function(bibby_variant_from name root)
  set(sources ${root}/src/api.cpp ${root}/src/engine.cpp ${root}/src/frontend.cpp ${root}/src/grains.cpp
              ${root}/src/lowband.cpp ${root}/src/resampler.cpp)
  # Versions before the limiter was removed (0.3.0 and older) still have it
  if(EXISTS ${root}/src/limiter.cpp)
    list(APPEND sources ${root}/src/limiter.cpp)
  endif()
  add_library(bibby_${name} SHARED ${sources} variant_extras.cpp)
  target_include_directories(bibby_${name} PRIVATE ${root}/include ${root}/src)
  target_compile_options(bibby_${name} PRIVATE -fno-rtti -fno-math-errno -fno-trapping-math -Wall -Wextra)
  target_compile_definitions(bibby_${name} PRIVATE ${ARGN})
  set_target_properties(bibby_${name} PROPERTIES CXX_VISIBILITY_PRESET hidden)
  target_link_options(bibby_${name} PRIVATE -Wl,--exclude-libs,ALL)
  add_dependencies(bibbybench bibby_${name})
endfunction()

function(bibby_variant name)
  bibby_variant_from(${name} ${BIBBY_ROOT} ${ARGN})
endfunction()

add_library(bibbybench SHARED bench_jni.cpp)
target_include_directories(bibbybench PRIVATE ${BIBBY_ROOT}/include)
target_link_libraries(bibbybench PRIVATE aaudio android log dl)
target_compile_options(bibbybench PRIVATE -Wall -Wextra)
# The performance hint calls exist from Android 13, the app from Android 8. They are called behind a version check.
target_compile_definitions(bibbybench PRIVATE __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__)
# Only the JNI entry points are visible
set_target_properties(bibbybench PROPERTIES CXX_VISIBILITY_PRESET hidden)
target_link_options(bibbybench PRIVATE -Wl,--exclude-libs,ALL)
# Gradle packages every library target. The variants are not linked, so bibby_variant names them as dependencies.
bibby_variant(fine)                   # the engine as it ships
bibby_variant(profile BIBBY_PROFILE)  # the shipping engine with time per stage
# Another engine tree to compare against, for test builds only: gradle -PbibbyBefore=<root of that tree>
if(BIBBY_BEFORE_ROOT)
  bibby_variant_from(before ${BIBBY_BEFORE_ROOT})
endif()
unset(BIBBY_BEFORE_ROOT CACHE)  # so a later build without the property leaves it out
