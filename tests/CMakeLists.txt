# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
add_executable(lamina_tests
  main.cpp
  test_lexer.cpp
  test_filters.cpp
  test_crypto.cpp
  test_document.cpp
  test_codecs.cpp
  test_function.cpp)
target_link_libraries(lamina_tests PRIVATE Lamina::core Lamina::zlib)
lamina_warnings(lamina_tests)
add_test(NAME lamina_tests COMMAND lamina_tests)
