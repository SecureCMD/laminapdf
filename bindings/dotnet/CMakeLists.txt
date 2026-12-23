# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
# The .NET bindings' tests, against the shared library of this build.
if(NOT BUILD_SHARED_LIBS)
  message(FATAL_ERROR "LEYENDA_DOTNET needs BUILD_SHARED_LIBS=ON")
endif()
find_program(LEYENDA_DOTNET_EXE dotnet HINTS $ENV{DOTNET_ROOT} $ENV{HOME}/.dotnet REQUIRED)
if(LEYENDA_TESTS)
  add_test(NAME leyenda_dotnet
    COMMAND ${LEYENDA_DOTNET_EXE} run --project ${CMAKE_CURRENT_SOURCE_DIR}/LeyendaPdf.Tests -c Release
            --artifacts-path ${CMAKE_CURRENT_BINARY_DIR}/artifacts -p:LeyendaNative=$<TARGET_FILE:leyendapdf>)
  set_tests_properties(leyenda_dotnet PROPERTIES ENVIRONMENT "DOTNET_CLI_TELEMETRY_OPTOUT=1;DOTNET_NOLOGO=1")
endif()
