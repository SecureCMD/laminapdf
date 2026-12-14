# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
add_library(lamina_core STATIC
  io/byte_source.cpp
  syntax/crypto.cpp
  syntax/document.cpp
  syntax/filters.cpp
  syntax/lexer.cpp
  syntax/security.cpp
  codec/ccitt.cpp
  codec/jbig2.cpp
  function/function.cpp)
add_library(Lamina::core ALIAS lamina_core)
target_include_directories(lamina_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(lamina_core PRIVATE libdeflate::libdeflate_static Lamina::zlib)
lamina_warnings(lamina_core)
