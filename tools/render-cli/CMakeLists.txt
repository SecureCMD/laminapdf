# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
add_executable(lamina-render main.cpp)
target_link_libraries(lamina-render PRIVATE Lamina::core Lamina::zlib)
target_compile_definitions(lamina-render PRIVATE LAMINA_DEFAULT_FONT_DIR="${LAMINA_SUBSTITUTE_FONT_DIR}")
lamina_warnings(lamina-render)
