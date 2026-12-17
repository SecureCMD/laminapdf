# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
# lamina-mcp: MCP server over stdio on the C API.
add_library(lamina_mcp_server STATIC mcp.c)
# zlib: the copy the library is built with; outside this tree, any zlib.
target_link_libraries(lamina_mcp_server PUBLIC LaminaPDF::laminapdf PRIVATE Lamina::zlib)
target_include_directories(lamina_mcp_server PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(lamina_mcp_server PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)

add_executable(lamina-mcp main.c)
target_link_libraries(lamina-mcp PRIVATE lamina_mcp_server)
set_target_properties(lamina-mcp PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)

foreach(t lamina_mcp_server lamina-mcp)
  if(MSVC)
    target_compile_options(${t} PRIVATE /W4 $<$<BOOL:${LAMINA_WERROR}>:/WX>)
  else()
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic -Wshadow $<$<BOOL:${LAMINA_WERROR}>:-Werror>)
  endif()
endforeach()

if(LAMINA_TESTS)
  add_executable(lamina_mcp_test mcp_test.c)
  target_link_libraries(lamina_mcp_test PRIVATE lamina_mcp_server)
  set_target_properties(lamina_mcp_test PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
  if(MSVC)
    target_compile_options(lamina_mcp_test PRIVATE /W4 $<$<BOOL:${LAMINA_WERROR}>:/WX>)
  else()
    target_compile_options(lamina_mcp_test PRIVATE -Wall -Wextra -Wpedantic $<$<BOOL:${LAMINA_WERROR}>:-Werror>)
  endif()
  add_test(NAME lamina_mcp COMMAND lamina_mcp_test ${CMAKE_CURRENT_BINARY_DIR})
endif()
