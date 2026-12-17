# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
# The .NET bindings' tests, against the shared library of this build.
if(NOT BUILD_SHARED_LIBS)
  message(FATAL_ERROR "LAMINA_DOTNET needs BUILD_SHARED_LIBS=ON")
endif()
find_program(LAMINA_DOTNET_EXE dotnet HINTS $ENV{DOTNET_ROOT} $ENV{HOME}/.dotnet REQUIRED)
if(LAMINA_TESTS)
  add_test(NAME lamina_dotnet
    COMMAND ${LAMINA_DOTNET_EXE} run --project ${CMAKE_CURRENT_SOURCE_DIR}/LaminaPdf.Tests -c Release
            --artifacts-path ${CMAKE_CURRENT_BINARY_DIR}/artifacts -p:LaminaNative=$<TARGET_FILE:laminapdf>)
  set_tests_properties(lamina_dotnet PROPERTIES ENVIRONMENT "DOTNET_CLI_TELEMETRY_OPTOUT=1;DOTNET_NOLOGO=1")
endif()
