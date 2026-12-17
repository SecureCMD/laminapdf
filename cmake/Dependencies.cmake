# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
# Third-party libraries, fetched at configure time from pinned release archives (verified by SHA-256)
# and built from source with the project's flags. Licences: third_party/README.md.
include(FetchContent)
set(FETCHCONTENT_QUIET ON)

# The libraries' headers come ahead of any other copy installed on the machine. On macOS an older copy in
# /usr/local/include can be searched before -isystem directories, so there they are plain -I directories.
if(APPLE)
  set(_lamina_sys "")
  set(CMAKE_NO_SYSTEM_FROM_IMPORTED ON)
else()
  set(_lamina_sys SYSTEM)
endif()

# libdeflate (MIT): fast whole-buffer zlib decompression.
FetchContent_Declare(libdeflate
  URL https://github.com/ebiggers/libdeflate/releases/download/v1.24/libdeflate-1.24.tar.gz
  URL_HASH SHA256=a0dda1c4b804742066db07b9510876edd09cc0ca06cdc32c5dfe1b2016a26463
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  SOURCE_SUBDIR _none)  # added below without its install rules
set(LIBDEFLATE_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_BUILD_STATIC_LIB ON CACHE BOOL "" FORCE)
set(LIBDEFLATE_BUILD_GZIP OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_COMPRESSION_SUPPORT OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_GZIP_SUPPORT OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_ZLIB_SUPPORT ON CACHE BOOL "" FORCE)
set(LIBDEFLATE_DECOMPRESSION_SUPPORT ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(libdeflate)
add_subdirectory(${libdeflate_SOURCE_DIR} ${libdeflate_BINARY_DIR} EXCLUDE_FROM_ALL)

# zlib (Zlib licence): streaming inflate that recovers data from damaged streams. Only the codec
# sources are built; the gz* file API is not needed.
FetchContent_Declare(zlib
  URL https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz
  URL_HASH SHA256=9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  SOURCE_SUBDIR do-not-add)
FetchContent_MakeAvailable(zlib)
set(_z ${zlib_SOURCE_DIR})
add_library(lamina_zlib STATIC
  ${_z}/adler32.c ${_z}/compress.c ${_z}/crc32.c ${_z}/deflate.c ${_z}/infback.c ${_z}/inffast.c
  ${_z}/inflate.c ${_z}/inftrees.c ${_z}/trees.c ${_z}/uncompr.c ${_z}/zutil.c)
target_include_directories(lamina_zlib ${_lamina_sys} BEFORE PUBLIC ${_z})
if(NOT MSVC)
  target_compile_definitions(lamina_zlib PRIVATE HAVE_UNISTD_H)
endif()
add_library(Lamina::zlib ALIAS lamina_zlib)

# FreeType (FreeType Licence): font program parsing; outlines are rasterized by our own code.
FetchContent_Declare(freetype
  URL https://download.savannah.gnu.org/releases/freetype/freetype-2.14.1.tar.xz
      https://downloads.sourceforge.net/project/freetype/freetype2/2.14.1/freetype-2.14.1.tar.xz
  URL_HASH SHA256=32427e8c471ac095853212a37aef816c60b42052d4d9e48230bab3bdf2936ccc
  DOWNLOAD_EXTRACT_TIMESTAMP ON)
foreach(opt ZLIB BZIP2 PNG HARFBUZZ BROTLI)
  set(FT_DISABLE_${opt} ON CACHE BOOL "" FORCE)
endforeach()
set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
set(_lamina_shared ${BUILD_SHARED_LIBS})
set(BUILD_SHARED_LIBS OFF)  # linked into liblaminapdf, also when that is shared
FetchContent_MakeAvailable(freetype)
set(BUILD_SHARED_LIBS ${_lamina_shared})

# Little-CMS (MIT): ICC colour management.
FetchContent_Declare(lcms2
  URL https://github.com/mm2/Little-CMS/archive/refs/tags/lcms2.20.tar.gz
  URL_HASH SHA256=49908a4492fe7fc886517d636474bd953ebe698d38ecd3ee5862dfa308dd43ae
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  SOURCE_SUBDIR do-not-add)
FetchContent_MakeAvailable(lcms2)
file(GLOB _lcms_srcs ${lcms2_SOURCE_DIR}/src/*.c)
add_library(lamina_lcms2 STATIC ${_lcms_srcs})
target_include_directories(lamina_lcms2 BEFORE PRIVATE ${lcms2_SOURCE_DIR}/src)
target_include_directories(lamina_lcms2 ${_lamina_sys} BEFORE PUBLIC ${lcms2_SOURCE_DIR}/include)
add_library(Lamina::lcms2 ALIAS lamina_lcms2)

# OpenJPEG (BSD-2-Clause): JPEG 2000 decoding. Only the decoder library is built, from its sources.
# 2.5.4 plus the later decoder fixes of its repository.
FetchContent_Declare(openjpeg
  URL https://github.com/uclouvain/openjpeg/archive/919663142e549b1f339da4ad12949da85e91e1d9.tar.gz
  URL_HASH SHA256=b4392bd78ab48b896fc64373ecfcdb3d4aad5bea564cefe63b24b592ba172373
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  SOURCE_SUBDIR do-not-add)
FetchContent_MakeAvailable(openjpeg)
set(_opj ${openjpeg_SOURCE_DIR}/src/lib/openjp2)
set(_opj_cfg ${CMAKE_BINARY_DIR}/openjpeg-config)
file(WRITE ${_opj_cfg}/opj_config.h
  "#ifndef OPJ_CONFIG_H_INCLUDED\n#define OPJ_CONFIG_H_INCLUDED\n#define OPJ_VERSION_MAJOR 2\n#define OPJ_VERSION_MINOR 5\n#define OPJ_VERSION_BUILD 4\n#endif\n")
if(WIN32)
  file(WRITE ${_opj_cfg}/opj_config_private.h "#define OPJ_PACKAGE_VERSION \"2.5.4\"\n")
else()
  file(WRITE ${_opj_cfg}/opj_config_private.h
    "#define OPJ_PACKAGE_VERSION \"2.5.4\"\n#define OPJ_HAVE_POSIX_MEMALIGN 1\n#if !defined(_POSIX_C_SOURCE)\n#define _POSIX_C_SOURCE 200112L\n#endif\n")
endif()
set(_opj_srcs thread.c bio.c cio.c dwt.c event.c ht_dec.c image.c invert.c j2k.c jp2.c mct.c mqc.c openjpeg.c
  opj_clock.c pi.c t1.c t2.c tcd.c tgt.c function_list.c opj_malloc.c sparse_array.c)
list(TRANSFORM _opj_srcs PREPEND ${_opj}/)
add_library(lamina_openjp2 STATIC ${_opj_srcs})
target_include_directories(lamina_openjp2 ${_lamina_sys} BEFORE PUBLIC ${_opj} ${_opj_cfg})
find_package(Threads REQUIRED)
if(WIN32)
  target_compile_definitions(lamina_openjp2 PUBLIC OPJ_STATIC PRIVATE MUTEX_win32)
else()
  target_compile_definitions(lamina_openjp2 PUBLIC OPJ_STATIC PRIVATE MUTEX_pthread)
endif()
target_link_libraries(lamina_openjp2 PUBLIC Threads::Threads)
set_target_properties(lamina_openjp2 PROPERTIES C_STANDARD 99)
# OpenJPEG dispatches its codecs through function pointers of a generic type, which the
# function-type sanitizer reports; the calls are valid at the ABI level.
if(LAMINA_SANITIZE MATCHES "undefined" AND CMAKE_C_COMPILER_ID MATCHES "Clang")
  target_compile_options(lamina_openjp2 PRIVATE -fno-sanitize=function)
endif()
add_library(Lamina::openjp2 ALIAS lamina_openjp2)

# libjpeg-turbo (BSD-3-Clause, IJG): JPEG decoding with DCT scaling. Built as an external project because
# its build is not designed to be embedded; SIMD is used where the toolchain supports it.
include(ExternalProject)
set(_tj_prefix ${CMAKE_BINARY_DIR}/libjpeg-turbo)
if(MSVC)
  set(_tj_lib ${_tj_prefix}/lib/turbojpeg-static.lib)
else()
  set(_tj_lib ${_tj_prefix}/lib/libturbojpeg.a)
endif()
# Sanitizer and fuzzing instrumentation reach it too.
set(_tj_args)
get_directory_property(_tj_copts COMPILE_OPTIONS)
if(_tj_copts)
  string(REPLACE ";" " " _tj_cflags "${_tj_copts}")
  list(APPEND _tj_args "-DCMAKE_C_FLAGS=${_tj_cflags}")
endif()
get_directory_property(_tj_lopts LINK_OPTIONS)
if(_tj_lopts)
  string(REPLACE ";" " " _tj_ldflags "${_tj_lopts}")
  list(APPEND _tj_args "-DCMAKE_EXE_LINKER_FLAGS=${_tj_ldflags}")
endif()
get_property(_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT _multi_config)
  if(CMAKE_BUILD_TYPE)
    list(APPEND _tj_args -DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE})
  else()
    list(APPEND _tj_args -DCMAKE_BUILD_TYPE=Release)
  endif()
endif()
if(MSVC)
  list(APPEND _tj_args -DWITH_CRT_DLL=ON)  # same C runtime as the rest of the build (/MD)
endif()
# Cross builds (iOS, Android): forward the target platform.
foreach(_v CMAKE_TOOLCHAIN_FILE CMAKE_SYSTEM_NAME CMAKE_SYSTEM_PROCESSOR CMAKE_OSX_SYSROOT CMAKE_OSX_DEPLOYMENT_TARGET
           ANDROID_ABI ANDROID_PLATFORM ANDROID_NDK)
  if(${_v})
    list(APPEND _tj_args "-D${_v}=${${_v}}")
  endif()
endforeach()
if(CMAKE_SYSTEM_NAME MATCHES "iOS|tvOS|visionOS" AND NOT CMAKE_SYSTEM_PROCESSOR)
  list(APPEND _tj_args -DCMAKE_SYSTEM_PROCESSOR=aarch64)  # its SIMD selection needs it
endif()
if(CMAKE_OSX_ARCHITECTURES)
  list(APPEND _tj_args "-DCMAKE_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}")
endif()
# A NASM assembler from the toolchain that cannot be started on this host: no SIMD code.
if(CMAKE_CROSSCOMPILING AND CMAKE_ASM_NASM_COMPILER)
  execute_process(COMMAND ${CMAKE_ASM_NASM_COMPILER} --version RESULT_VARIABLE _tj_nasm OUTPUT_QUIET ERROR_QUIET)
  if(NOT _tj_nasm MATCHES "^[0-9]+$")
    message(STATUS "libjpeg-turbo without SIMD: ${CMAKE_ASM_NASM_COMPILER} cannot be started (${_tj_nasm})")
    list(APPEND _tj_args -DWITH_SIMD=OFF)
  endif()
endif()
ExternalProject_Add(libjpeg_turbo_ext
  URL https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/3.1.2/libjpeg-turbo-3.1.2.tar.gz
  URL_HASH SHA256=8f0012234b464ce50890c490f18194f913a7b1f4e6a03d6644179fa0f867d0cf
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  CMAKE_ARGS
    -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
    -DCMAKE_INSTALL_PREFIX=${_tj_prefix}
    -DCMAKE_INSTALL_LIBDIR=lib
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    ${_tj_args}
    -DENABLE_SHARED=OFF
    -DWITH_TURBOJPEG=ON
    -DWITH_TOOLS=OFF
    -DWITH_TESTS=OFF
    -DREQUIRE_SIMD=OFF
  BUILD_BYPRODUCTS ${_tj_lib})
file(MAKE_DIRECTORY ${_tj_prefix}/include)
add_library(lamina_turbojpeg STATIC IMPORTED GLOBAL)
set_target_properties(lamina_turbojpeg PROPERTIES IMPORTED_LOCATION ${_tj_lib}
  INTERFACE_INCLUDE_DIRECTORIES ${_tj_prefix}/include)
add_dependencies(lamina_turbojpeg libjpeg_turbo_ext)
add_library(Lamina::turbojpeg ALIAS lamina_turbojpeg)

# Liberation fonts (SIL OFL 1.1): metric-compatible substitutes for non-embedded fonts. Data only.
FetchContent_Declare(liberation_fonts
  URL https://github.com/liberationfonts/liberation-fonts/files/7261482/liberation-fonts-ttf-2.1.5.tar.gz
  URL_HASH SHA256=7191c669bf38899f73a2094ed00f7b800553364f90e2637010a69c0e268f25d0
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  SOURCE_SUBDIR do-not-add)
FetchContent_MakeAvailable(liberation_fonts)
set(LAMINA_SUBSTITUTE_FONT_DIR ${liberation_fonts_SOURCE_DIR} CACHE INTERNAL "")
