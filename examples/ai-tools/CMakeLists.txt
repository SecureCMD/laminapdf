# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
# leyenda-mcp: MCP server over stdio on the C API.
add_library(leyenda_mcp_server STATIC mcp.c)
target_link_libraries(leyenda_mcp_server PUBLIC LeyendaPDF::leyendapdf)
target_include_directories(leyenda_mcp_server PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(leyenda_mcp_server PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)

add_executable(leyenda-mcp main.c)
target_link_libraries(leyenda-mcp PRIVATE leyenda_mcp_server)
set_target_properties(leyenda-mcp PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)

foreach(t leyenda_mcp_server leyenda-mcp)
  if(MSVC)
    target_compile_options(${t} PRIVATE /W4 $<$<BOOL:${LEYENDA_WERROR}>:/WX>)
  else()
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic -Wshadow $<$<BOOL:${LEYENDA_WERROR}>:-Werror>)
  endif()
endforeach()

if(LEYENDA_TESTS)
  add_executable(leyenda_mcp_test mcp_test.c)
  target_link_libraries(leyenda_mcp_test PRIVATE leyenda_mcp_server)
  set_target_properties(leyenda_mcp_test PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
  if(MSVC)
    target_compile_options(leyenda_mcp_test PRIVATE /W4 $<$<BOOL:${LEYENDA_WERROR}>:/WX>)
  else()
    target_compile_options(leyenda_mcp_test PRIVATE -Wall -Wextra -Wpedantic $<$<BOOL:${LEYENDA_WERROR}>:-Werror>)
  endif()
  add_test(NAME leyenda_mcp COMMAND leyenda_mcp_test ${CMAKE_CURRENT_BINARY_DIR})
endif()
