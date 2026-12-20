# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
# The public C library: liblaminapdf, static or shared (BUILD_SHARED_LIBS). Only the lp_ functions are exported.
configure_file(${PROJECT_SOURCE_DIR}/include/laminapdf/laminapdf_version.h.in
               ${PROJECT_BINARY_DIR}/include/laminapdf/laminapdf_version.h @ONLY)
add_library(laminapdf laminapdf.cpp tools.cpp view.cpp disk_cache.cpp diff.cpp)
add_library(LaminaPDF::laminapdf ALIAS laminapdf)
target_include_directories(laminapdf PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
                                            $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/include>)
target_link_libraries(laminapdf PRIVATE Lamina::core Lamina::zlib libdeflate::libdeflate_static)
target_compile_definitions(laminapdf PRIVATE LAMINAPDF_BUILDING)
set_target_properties(laminapdf PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
if(BUILD_SHARED_LIBS)
  target_compile_definitions(laminapdf PUBLIC LAMINAPDF_SHARED)
  if(CMAKE_SYSTEM_NAME MATCHES "Linux|Android")
    target_link_options(laminapdf PRIVATE "LINKER:--exclude-libs,ALL")  # keep the dependencies' symbols inside
  endif()
endif()
lamina_warnings(laminapdf)
