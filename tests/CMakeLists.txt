# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
add_executable(lamina_tests
  main.cpp
  test_lexer.cpp
  test_filters.cpp
  test_crypto.cpp
  test_document.cpp
  test_codecs.cpp
  test_function.cpp
  test_render.cpp)
target_link_libraries(lamina_tests PRIVATE Lamina::core Lamina::zlib)
target_compile_definitions(lamina_tests PRIVATE LAMINA_TEST_FONT_DIR="${LAMINA_SUBSTITUTE_FONT_DIR}")
lamina_warnings(lamina_tests)
add_test(NAME lamina_tests COMMAND lamina_tests)
