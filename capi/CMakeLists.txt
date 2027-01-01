# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
# The public C library: libleyendapdf, static or shared (BUILD_SHARED_LIBS). Only the lp_ functions are exported.
configure_file(${PROJECT_SOURCE_DIR}/include/leyendapdf/leyendapdf_version.h.in
               ${PROJECT_BINARY_DIR}/include/leyendapdf/leyendapdf_version.h @ONLY)
add_library(leyendapdf leyendapdf.cpp tools.cpp view.cpp disk_cache.cpp diff.cpp lines.cpp asic.cpp)
add_library(LeyendaPDF::leyendapdf ALIAS leyendapdf)
target_include_directories(leyendapdf PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
                                            $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/include>)
target_link_libraries(leyendapdf PRIVATE Leyenda::core Leyenda::zlib libdeflate::libdeflate_static)
target_compile_definitions(leyendapdf PRIVATE LEYENDAPDF_BUILDING)
set_target_properties(leyendapdf PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
if(BUILD_SHARED_LIBS)
  target_compile_definitions(leyendapdf PUBLIC LEYENDAPDF_SHARED)
  if(CMAKE_SYSTEM_NAME MATCHES "Linux|Android")
    target_link_options(leyendapdf PRIVATE "LINKER:--exclude-libs,ALL")  # keep the dependencies' symbols inside
  endif()
endif()
leyenda_warnings(leyendapdf)
