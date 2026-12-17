# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
foreach(target fuzz_document fuzz_codecs fuzz_filters fuzz_render fuzz_cmap)
  add_executable(${target} ${target}.cpp)
  target_link_libraries(${target} PRIVATE Lamina::core)
  target_link_options(${target} PRIVATE -fsanitize=fuzzer)
  target_compile_definitions(${target} PRIVATE LAMINA_FUZZ_FONT_DIR="${LAMINA_SUBSTITUTE_FONT_DIR}")
  lamina_warnings(${target})
endforeach()
