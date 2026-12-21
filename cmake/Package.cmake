# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
# Installation: the header, the library, a CMake package (find_package(LaminaPDF)) and a pkg-config file.
# A static build installs one archive with everything the library uses.
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

set(_pkg ${PROJECT_BINARY_DIR}/package)
set(_cmakedir ${CMAKE_INSTALL_LIBDIR}/cmake/LaminaPDF)

if(BUILD_SHARED_LIBS)
  install(TARGETS laminapdf
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
  set(LAMINA_PKG_TYPE SHARED)
  set(LAMINA_PKG_SYSLIBS "")
else()
  set(_parts $<TARGET_FILE:laminapdf> $<TARGET_FILE:lamina_core> $<TARGET_FILE:libdeflate_static>
             $<TARGET_FILE:lamina_zlib> $<TARGET_FILE:freetype> $<TARGET_FILE:lamina_lcms2>
             $<TARGET_FILE:lamina_openjp2> $<TARGET_FILE:lamina_brotli> ${_tj_lib})
  set(_merged ${_pkg}/${CMAKE_STATIC_LIBRARY_PREFIX}laminapdf${CMAKE_STATIC_LIBRARY_SUFFIX})
  if(APPLE)
    set(_merge_tool libtool)
  elseif(MSVC)
    set(_merge_tool lib)
  else()
    set(_merge_tool ar)
  endif()
  file(GENERATE OUTPUT ${_pkg}/merge-$<CONFIG>.cmake CONTENT "
set(parts \"${_parts}\")
set(out \"${_merged}\")
if(\"${_merge_tool}\" STREQUAL libtool)
  execute_process(COMMAND xcrun libtool -static -no_warning_for_no_symbols -o \${out} \${parts}
                  RESULT_VARIABLE r ERROR_VARIABLE e)
  string(REGEX REPLACE \"[^\\n]*same member name[^\\n]*\\n?\" \"\" e \"\${e}\")
elseif(\"${_merge_tool}\" STREQUAL lib)
  execute_process(COMMAND \"${CMAKE_AR}\" /NOLOGO /OUT:\${out} \${parts} RESULT_VARIABLE r ERROR_VARIABLE e)
else()
  set(script \"CREATE \${out}\\n\")
  foreach(p IN LISTS parts)
    string(APPEND script \"ADDLIB \${p}\\n\")
  endforeach()
  string(APPEND script \"SAVE\\nEND\\n\")
  file(WRITE \${out}.mri \"\${script}\")
  execute_process(COMMAND \"${CMAKE_AR}\" -M INPUT_FILE \${out}.mri RESULT_VARIABLE r ERROR_VARIABLE e)
  if(r EQUAL 0)
    execute_process(COMMAND \"${CMAKE_RANLIB}\" \${out})
  endif()
endif()
if(NOT r EQUAL 0)
  message(FATAL_ERROR \"cannot merge the static libraries: \${e}\")
endif()
")
  add_custom_target(laminapdf_merged ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory ${_pkg}
    COMMAND ${CMAKE_COMMAND} -P ${_pkg}/merge-$<CONFIG>.cmake
    BYPRODUCTS ${_merged}
    COMMENT "Merging the static libraries"
    VERBATIM)
  add_dependencies(laminapdf_merged laminapdf lamina_core)
  install(FILES ${_merged} DESTINATION ${CMAKE_INSTALL_LIBDIR})
  set(LAMINA_PKG_TYPE STATIC)
  if(APPLE)
    set(LAMINA_PKG_SYSLIBS "c++;-framework Metal;-framework Foundation")
  elseif(UNIX)
    set(LAMINA_PKG_SYSLIBS "stdc++;m;${CMAKE_DL_LIBS}")
  else()
    set(LAMINA_PKG_SYSLIBS "")
  endif()
endif()

install(FILES ${PROJECT_SOURCE_DIR}/include/laminapdf/laminapdf.h
              ${PROJECT_BINARY_DIR}/include/laminapdf/laminapdf_version.h
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/laminapdf)

# CMake package
if(BUILD_SHARED_LIBS)
  set(LAMINA_PKG_FILE ${CMAKE_SHARED_LIBRARY_PREFIX}laminapdf${CMAKE_SHARED_LIBRARY_SUFFIX})
  set(LAMINA_PKG_IMPLIB ${CMAKE_IMPORT_LIBRARY_PREFIX}laminapdf${CMAKE_IMPORT_LIBRARY_SUFFIX})
else()
  set(LAMINA_PKG_FILE ${CMAKE_STATIC_LIBRARY_PREFIX}laminapdf${CMAKE_STATIC_LIBRARY_SUFFIX})
  set(LAMINA_PKG_IMPLIB "")
endif()
set(LAMINA_PKG_BINDIR ${CMAKE_INSTALL_BINDIR})
set(LAMINA_PKG_LIBDIR ${CMAKE_INSTALL_LIBDIR})
set(LAMINA_PKG_INCLUDEDIR ${CMAKE_INSTALL_INCLUDEDIR})
configure_package_config_file(${PROJECT_SOURCE_DIR}/cmake/package/LaminaPDFConfig.cmake.in
  ${_pkg}/LaminaPDFConfig.cmake INSTALL_DESTINATION ${_cmakedir})
write_basic_package_version_file(${_pkg}/LaminaPDFConfigVersion.cmake COMPATIBILITY SameMinorVersion)
install(FILES ${_pkg}/LaminaPDFConfig.cmake ${_pkg}/LaminaPDFConfigVersion.cmake DESTINATION ${_cmakedir})

# pkg-config
if(BUILD_SHARED_LIBS)
  set(LAMINA_PC_PRIVATE "")
  set(LAMINA_PC_CFLAGS "-DLAMINAPDF_SHARED")
else()
  set(_l "")
  foreach(_x IN LISTS LAMINA_PKG_SYSLIBS)
    if(_x MATCHES "^-")
      list(APPEND _l "${_x}")
    else()
      list(APPEND _l "-l${_x}")
    endif()
  endforeach()
  string(JOIN " " LAMINA_PC_PRIVATE ${_l} -lpthread)
  set(LAMINA_PC_CFLAGS "")
endif()
set(LAMINA_PC_LIBDIR ${CMAKE_INSTALL_LIBDIR})
set(LAMINA_PC_INCLUDEDIR ${CMAKE_INSTALL_INCLUDEDIR})
configure_file(${PROJECT_SOURCE_DIR}/cmake/package/laminapdf.pc.in ${_pkg}/laminapdf.pc @ONLY)
install(FILES ${_pkg}/laminapdf.pc DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)
