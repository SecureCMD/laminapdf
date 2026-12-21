# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
add_library(lamina_core STATIC
  io/byte_source.cpp
  io/partial_source.cpp
  io/system_pages.cpp
  syntax/crypto.cpp
  syntax/document.cpp
  syntax/filters.cpp
  syntax/inflate_par.cpp
  syntax/lexer.cpp
  syntax/security.cpp
  syntax/writer.cpp
  syntax/rewrite.cpp
  codec/ccitt.cpp
  codec/jbig2.cpp
  function/function.cpp
  function/intloop.cpp
  function/intloop_x86.cpp
  cpu/cpu.cpp
  color/cmyk.cpp
  color/display.cpp
  color/color.cpp
  font/cjk.cpp
  font/cmap.cpp
  font/font.cpp
  text/bidi.cpp
  text/text.cpp
  text/layout.cpp
  text/chunk.cpp
  nav/nav.cpp
  nav/layers.cpp
  nav/annots.cpp
  nav/forms.cpp
  nav/signatures.cpp
  nav/fonts.cpp
  nav/structure.cpp
  nav/ink.cpp
  nav/markup.cpp
  nav/fieldap.cpp
  nav/measure.cpp
  image/image.cpp
  image/jpx.cpp
  content/interpreter.cpp
  content/parlex.cpp
  displaylist/compact.cpp
  raster/raster.cpp
  raster/looks.cpp)
add_library(Lamina::core ALIAS lamina_core)
target_include_directories(lamina_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(lamina_core PRIVATE libdeflate::libdeflate_static Lamina::zlib freetype Lamina::lcms2
                                          Lamina::openjp2 Lamina::brotli Lamina::turbojpeg)
set_target_properties(lamina_core PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
lamina_warnings(lamina_core)
