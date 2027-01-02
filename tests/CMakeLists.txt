# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
add_executable(leyenda_tests
  main.cpp
  test_lexer.cpp
  test_filters.cpp
  test_crypto.cpp
  test_document.cpp
  test_codecs.cpp
  test_function.cpp
  test_fast_calculator.cpp
  test_render.cpp
  test_fidelity.cpp
  test_c_api.cpp test_view.cpp
  test_repair.cpp
  test_text.cpp
  test_nav.cpp
  test_tools.cpp
  test_fonts_forms.cpp
  test_writer.cpp
  test_ink.cpp
  test_edit.cpp
  test_pages.cpp
  test_parlex.cpp
  test_scan.cpp
  test_sign.cpp
  test_signing.cpp
  test_asic.cpp
  test_asic_sign.cpp
  test_certinfo.cpp
  test_subset.cpp
  test_color_profiles.cpp)
target_link_libraries(leyenda_tests PRIVATE Leyenda::core Leyenda::zlib Leyenda::lcms2 LeyendaPDF::leyendapdf Leyenda::turbojpeg Leyenda::openjp2)
target_compile_definitions(leyenda_tests PRIVATE LEYENDA_TEST_FONT_DIR_BUILT="${LEYENDA_SUBSTITUTE_FONT_DIR}"
  LEYENDA_TEST_TMP_DIR_BUILT="${CMAKE_CURRENT_BINARY_DIR}")
if(NOT LEYENDA_PATTERN_AREA_AVERAGE)
  target_compile_definitions(leyenda_tests PRIVATE LEYENDA_PATTERN_MEAN_TONE=1)
endif()
leyenda_warnings(leyenda_tests)
# LEYENDA_TEST_SHARDS > 1: the suite as that many tests, each a share of the cases with its own scratch
# directory, for ctest -j.
set(LEYENDA_TEST_SHARDS 1 CACHE STRING "Processes the unit test suite is split into for ctest")
if(LEYENDA_TEST_SHARDS GREATER 1)
  math(EXPR _last "${LEYENDA_TEST_SHARDS} - 1")
  foreach(_i RANGE ${_last})
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/shard-${_i}")
    add_test(NAME leyenda_tests_${_i} COMMAND leyenda_tests)
    set_tests_properties(leyenda_tests_${_i} PROPERTIES ENVIRONMENT
      "LEYENDA_TEST_SHARD=${_i}/${LEYENDA_TEST_SHARDS};LEYENDA_TEST_TMP_DIR=${CMAKE_CURRENT_BINARY_DIR}/shard-${_i}")
  endforeach()
else()
  add_test(NAME leyenda_tests COMMAND leyenda_tests)
endif()

# The C API compiled as C99, as an application written in C would use it.
add_executable(leyenda_c_api_test c_api/c_api_test.c)
set_target_properties(leyenda_c_api_test PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_link_libraries(leyenda_c_api_test PRIVATE LeyendaPDF::leyendapdf)
if(MSVC)
  target_compile_options(leyenda_c_api_test PRIVATE /W4 $<$<BOOL:${LEYENDA_WERROR}>:/WX>)
else()
  target_compile_options(leyenda_c_api_test PRIVATE -Wall -Wextra -Wpedantic -Wshadow $<$<BOOL:${LEYENDA_WERROR}>:-Werror>)
endif()
add_test(NAME leyenda_c_api COMMAND leyenda_c_api_test)

# An application built against the installed package.
if(LEYENDA_INSTALL)
  set(_package_link_flags "")
  if(LEYENDA_SANITIZE AND NOT MSVC)
    set(_package_link_flags "-fsanitize=${LEYENDA_SANITIZE}")
  endif()
  add_test(NAME leyenda_package COMMAND ${CMAKE_COMMAND} -DBUILD_DIR=${PROJECT_BINARY_DIR}
    -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/package -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/package-test
    -DCONFIG=$<CONFIG> -DGENERATOR=${CMAKE_GENERATOR} "-DCOMPILER=${CMAKE_C_COMPILER}"
    "-DCXX_COMPILER=${CMAKE_CXX_COMPILER}"
    "-DLINK_FLAGS=${_package_link_flags}" -P ${CMAKE_CURRENT_SOURCE_DIR}/package/run.cmake)
endif()
