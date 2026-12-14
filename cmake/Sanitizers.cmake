# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
# Applies LAMINA_SANITIZE to everything built afterwards, third-party code included, so that
# sanitizer checks and fuzzing coverage reach into the dependencies too.
if(LAMINA_SANITIZE)
  if(MSVC)
    if(LAMINA_SANITIZE STREQUAL "address")
      add_compile_options(/fsanitize=address)
    else()
      message(FATAL_ERROR "MSVC supports only LAMINA_SANITIZE=address")
    endif()
  else()
    add_compile_options(-fsanitize=${LAMINA_SANITIZE} -fno-omit-frame-pointer -fno-sanitize-recover=all)
    add_link_options(-fsanitize=${LAMINA_SANITIZE})
  endif()
endif()
if(LAMINA_FUZZ)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "LAMINA_FUZZ requires Clang with libFuzzer")
  endif()
  add_compile_options(-fsanitize=fuzzer-no-link)
endif()
