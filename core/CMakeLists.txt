# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
add_library(leyenda_core STATIC
  io/byte_source.cpp
  io/partial_source.cpp
  io/zip.cpp
  io/system_pages.cpp
  syntax/crypto.cpp
  syntax/document.cpp
  syntax/filters.cpp
  syntax/inflate_par.cpp
  syntax/inflate_serial.cpp
  syntax/inflate_copy.cpp
  syntax/inflate_copy_neon.cpp
  syntax/inflate_copy_sse41.cpp
  syntax/lexer.cpp
  syntax/security.cpp
  syntax/writer.cpp
  syntax/rewrite.cpp
  codec/ccitt.cpp
  codec/jbig2.cpp
  function/fast_calculator.cpp
  function/function.cpp
  function/intloop.cpp
  function/intloop_x86.cpp
  function/intloop_avx2.cpp
  function/intloop_avx512.cpp
  cpu/cpu.cpp
  cpu/big_stack.cpp
  color/cmyk.cpp
  color/display.cpp
  color/color.cpp
  font/cjk.cpp
  font/cmap.cpp
  font/subset.cpp
  font/font.cpp
  font/cff_budget.cpp
  font/system_fonts.cpp
  text/bidi.cpp
  text/text.cpp
  text/layout.cpp
  text/chunk.cpp
  nav/nav.cpp
  nav/pages.cpp
  nav/layers.cpp
  nav/annots.cpp
  nav/forms.cpp
  nav/signatures.cpp
  nav/fonts.cpp
  nav/structure.cpp
  nav/ink.cpp
  nav/shapes.cpp
  nav/snap.cpp
  nav/markup.cpp
  nav/xml.cpp
  nav/synth.cpp
  nav/fieldap.cpp
  nav/measure.cpp
  sign/der.cpp
  sign/x509.cpp
  sign/cms.cpp
  sign/tsp.cpp
  sign/ocsp.cpp
  sign/certinfo.cpp
  sign/pubkey.cpp
  sign/appearance.cpp
  sign/asic.cpp
  sign/asic_write.cpp
  scan/textlines.cpp
  scan/clean.cpp
  scan/crop.cpp
  scan/tinycnn.cpp
  scan/handwriting.cpp
  image/image.cpp
  image/jpx.cpp
  content/interpreter.cpp
  content/parlex.cpp
  displaylist/compact.cpp
  raster/raster.cpp
  fastpath/fast_clip_chain.cpp
  fastpath/fast_clip_rings.cpp
  raster/separations.cpp
  raster/looks.cpp
  raster/rkernels.cpp
  raster/rkernels_neon.cpp
  raster/rkernels_sse41.cpp
  raster/rkernels_avx2.cpp)
add_library(Leyenda::core ALIAS leyenda_core)
# GCC and Clang build the AVX2 kernel under a target pragma; MSVC has none, so that one file gets /arch:AVX2.
if(MSVC AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID MATCHES "^(x64|X86)$")
  set_source_files_properties(function/intloop_avx2.cpp raster/rkernels_avx2.cpp PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
  set_source_files_properties(function/intloop_avx512.cpp PROPERTIES COMPILE_OPTIONS "/arch:AVX512")
endif()
# 32-bit ARM: NEON is chosen at run time, so only the NEON build is compiled for it.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm|armv7.*|armeabi.*)$" AND NOT MSVC)
  set_source_files_properties(raster/rkernels_neon.cpp syntax/inflate_copy_neon.cpp PROPERTIES COMPILE_OPTIONS "-mfpu=neon")
endif()
if(APPLE)
  target_sources(leyenda_core PRIVATE gpu/gpu_metal.mm)
  set_source_files_properties(gpu/gpu_metal.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
  target_link_libraries(leyenda_core PUBLIC "-framework Metal" "-framework Foundation" "-framework CoreText"
                      "-framework CoreFoundation")
else()
  # Vulkan is loaded at run time; only its headers are needed to build.
  option(LEYENDA_GPU "Use the GPU (Vulkan) where it gives the same result" ON)
  find_path(LEYENDA_VULKAN_INCLUDE vulkan/vulkan_core.h)
  if(LEYENDA_GPU AND LEYENDA_VULKAN_INCLUDE)
    target_sources(leyenda_core PRIVATE gpu/gpu_vulkan.cpp)
    target_include_directories(leyenda_core SYSTEM PRIVATE ${LEYENDA_VULKAN_INCLUDE})
    target_link_libraries(leyenda_core PUBLIC ${CMAKE_DL_LIBS})
  else()
    target_sources(leyenda_core PRIVATE gpu/gpu_none.cpp)
  endif()
endif()
# Type 1 shadings: each pixel's domain point through /Matrix's inverse as written (ON), or through one composed
# device-to-domain matrix (OFF). Both are as exact; an iterated function can answer differently an ulp away.
option(LEYENDA_SHADING_MATRIX_AS_WRITTEN "Map type 1 shading pixels through /Matrix's inverse as written" ON)
if(NOT LEYENDA_SHADING_MATRIX_AS_WRITTEN)
  target_compile_definitions(leyenda_core PRIVATE LEYENDA_SHADING_COMPOSED_MATRIX=1)
endif()
# Pattern cells under two device pixels inside a turned pattern: drawn and averaged over each pixel's area (ON),
# or painted in their mean colour (OFF), which shows no moire.
option(LEYENDA_PATTERN_AREA_AVERAGE "Average fine pattern cells nested in turned patterns over each pixel's area" ON)
if(NOT LEYENDA_PATTERN_AREA_AVERAGE)
  target_compile_definitions(leyenda_core PRIVATE LEYENDA_PATTERN_MEAN_TONE=1)
endif()
# Installed fonts: DirectWrite on Windows; fontconfig loaded at run time on Linux.
if(WIN32)
  target_link_libraries(leyenda_core PUBLIC dwrite)
elseif(UNIX AND NOT APPLE AND NOT ANDROID)
  target_link_libraries(leyenda_core PUBLIC ${CMAKE_DL_LIBS})
endif()
target_include_directories(leyenda_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(leyenda_core PRIVATE libdeflate::libdeflate_static Leyenda::zlib freetype Leyenda::lcms2
                                          Leyenda::openjp2 Leyenda::brotli Leyenda::turbojpeg
                                          Leyenda::mbedcrypto)
set_target_properties(leyenda_core PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
leyenda_warnings(leyenda_core)
