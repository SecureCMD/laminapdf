# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
add_executable(leyenda-render main.cpp)
target_link_libraries(leyenda-render PRIVATE Leyenda::core Leyenda::zlib)
target_compile_definitions(leyenda-render PRIVATE LEYENDA_DEFAULT_FONT_DIR="${LEYENDA_SUBSTITUTE_FONT_DIR}")
leyenda_warnings(leyenda-render)
