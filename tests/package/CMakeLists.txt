# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
# An application built against an installed LeyendaPDF.
cmake_minimum_required(VERSION 3.24)
project(leyenda_package_test LANGUAGES C)
find_package(LeyendaPDF REQUIRED)
add_executable(consumer consumer.c)
target_link_libraries(consumer PRIVATE LeyendaPDF::leyendapdf)
if(LINK_AS_CXX)  # a sanitized library needs the C++ runtime of the sanitizers
  enable_language(CXX)
  set_target_properties(consumer PROPERTIES LINKER_LANGUAGE CXX)
endif()
get_target_property(_type LeyendaPDF::leyendapdf TYPE)
if(WIN32 AND _type STREQUAL "SHARED_LIBRARY")
  add_custom_command(TARGET consumer POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_RUNTIME_DLLS:consumer> $<TARGET_FILE_DIR:consumer>
    COMMAND_EXPAND_LISTS)
endif()
