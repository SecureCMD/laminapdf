# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.24)
project(LaminaPDF VERSION 0.0.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(LAMINA_WERROR "Treat warnings as errors" ON)
option(LAMINA_TESTS "Build the unit tests" ${PROJECT_IS_TOP_LEVEL})
option(LAMINA_TOOLS "Build the command-line tools" ${PROJECT_IS_TOP_LEVEL})
option(LAMINA_FUZZ "Build the libFuzzer targets (Clang only)" OFF)
set(LAMINA_SANITIZE "" CACHE STRING "Sanitizers for all targets, e.g. address,undefined")

list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
include(Sanitizers)
include(Dependencies)
include(Warnings)

add_subdirectory(core)
add_subdirectory(capi)
if(LAMINA_TOOLS)
  add_subdirectory(tools/render-cli)
endif()
if(LAMINA_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
if(LAMINA_FUZZ)
  add_subdirectory(fuzz)
endif()
