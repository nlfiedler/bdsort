#
# Copyright 2026 Nathan Fiedler. All rights reserved.
# Use of this source code is governed by a BSD-style
# license that can be found in the LICENSE file.
#
# CMake build, mainly for Windows with MSVC; the Makefile remains the build
# for Linux and macOS.
#
#   cmake -B build/msvc
#   cmake --build build/msvc --config Release
#   ctest --test-dir build/msvc -C Release --output-on-failure
#
# The command line tests need sh(1) and LC_ALL=C sort(1), which Git for
# Windows provides.  -DBDSORT_SANITIZE=ON builds with AddressSanitizer.
#

cmake_minimum_required(VERSION 3.22)
project(bdsort C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(BDSORT_SANITIZE "Build with AddressSanitizer (and UBSan with GCC/Clang)" OFF)

# All programs in one directory, which tests/cli_test.sh expects.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

if(MSVC)
  # C4200: flexible array members, which are standard C11.
  add_compile_options(/W4 /WX /wd4200 /experimental:c11atomics)
  # The C runtime's "unsafe" and POSIX-name deprecations (fopen, strdup...).
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE)
  if(BDSORT_SANITIZE)
    add_compile_options(/fsanitize=address /Zi)
  endif()
else()
  add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes
    -Wmissing-prototypes -Wpointer-arith -Wcast-qual -Wformat=2)
  if(BDSORT_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer
      -fno-sanitize-recover=undefined)
    add_link_options(-fsanitize=address,undefined)
  endif()
endif()

if(WIN32)
  set(PLATFORM_SRC src/platform_win32.c)
else()
  set(PLATFORM_SRC src/platform_posix.c)
  set(THREADS_PREFER_PTHREAD_FLAG ON)
  find_package(Threads REQUIRED)
endif()

add_library(bds STATIC src/bds.c src/mkqsort.c ${PLATFORM_SRC})
target_include_directories(bds PUBLIC src)
if(NOT WIN32)
  target_link_libraries(bds PUBLIC Threads::Threads)
endif()

add_executable(bdsort src/main.c)
if(WIN32)
  target_sources(bdsort PRIVATE src/getopt_long.c)
endif()
target_link_libraries(bdsort PRIVATE bds)

add_executable(unit_tests tests/unit_tests.c)
target_link_libraries(unit_tests PRIVATE bds)

add_executable(gendata bench/gendata.c)

enable_testing()
add_test(NAME unit COMMAND unit_tests)

# Git for Windows keeps sh, with the sort, cmp, and mktemp the test needs, in
# Git\usr\bin, which is usually not on PATH; find it from git (Git\cmd).
set(SH_HINTS "$ENV{ProgramFiles}/Git/usr/bin")
find_program(GIT_PROGRAM git)
if(GIT_PROGRAM)
  get_filename_component(GIT_DIR "${GIT_PROGRAM}" DIRECTORY)
  list(PREPEND SH_HINTS "${GIT_DIR}/../usr/bin")
endif()
find_program(SH_PROGRAM sh HINTS ${SH_HINTS})
if(SH_PROGRAM)
  add_test(NAME cli
    COMMAND ${SH_PROGRAM} ${CMAKE_SOURCE_DIR}/tests/cli_test.sh $<TARGET_FILE_DIR:bdsort>)
  if(WIN32)
    # Run with sh's own tools first on PATH: they are not there when ctest
    # starts from PowerShell or cmd, and Windows has a sort of its own.
    get_filename_component(SH_DIR "${SH_PROGRAM}" DIRECTORY)
    file(TO_NATIVE_PATH "${SH_DIR}" SH_DIR)
    set_tests_properties(cli PROPERTIES
      ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${SH_DIR}")
  endif()
else()
  message(STATUS "sh not found: the command line tests will not run")
endif()
