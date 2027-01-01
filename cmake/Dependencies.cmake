# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
# Third-party libraries, fetched at configure time from pinned release archives (verified by SHA-256)
# and built from source with the project's flags. Licences: third_party/README.md.
include(FetchContent)
set(FETCHCONTENT_QUIET ON)

# The libraries are C99 or later: a lower standard left by a parent project is raised here, for them only.
if(NOT CMAKE_C_STANDARD OR CMAKE_C_STANDARD EQUAL 90)
  set(CMAKE_C_STANDARD 11)
endif()

# The libraries' headers come ahead of any other copy installed on the machine. On macOS an older copy in
# /usr/local/include can be searched before -isystem directories, so there they are plain -I directories.
if(APPLE)
  set(_leyenda_sys "")
  set(CMAKE_NO_SYSTEM_FROM_IMPORTED ON)
else()
  set(_leyenda_sys SYSTEM)
endif()

# libdeflate (MIT): fast whole-buffer zlib compression and decompression.
FetchContent_Declare(libdeflate
  URL https://github.com/ebiggers/libdeflate/releases/download/v1.24/libdeflate-1.24.tar.gz
  URL_HASH SHA256=a0dda1c4b804742066db07b9510876edd09cc0ca06cdc32c5dfe1b2016a26463
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  SOURCE_SUBDIR _none)  # added below without its install rules
set(LIBDEFLATE_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_BUILD_STATIC_LIB ON CACHE BOOL "" FORCE)
set(LIBDEFLATE_BUILD_GZIP OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_COMPRESSION_SUPPORT ON CACHE BOOL "" FORCE)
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
add_library(leyenda_zlib STATIC
  ${_z}/adler32.c ${_z}/compress.c ${_z}/crc32.c ${_z}/deflate.c ${_z}/infback.c ${_z}/inffast.c
  ${_z}/inflate.c ${_z}/inftrees.c ${_z}/trees.c ${_z}/uncompr.c ${_z}/zutil.c)
target_include_directories(leyenda_zlib ${_leyenda_sys} BEFORE PUBLIC ${_z})
if(NOT MSVC)
  target_compile_definitions(leyenda_zlib PRIVATE HAVE_UNISTD_H)
endif()
add_library(Leyenda::zlib ALIAS leyenda_zlib)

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
set(_leyenda_shared ${BUILD_SHARED_LIBS})
set(BUILD_SHARED_LIBS OFF)  # linked into libleyendapdf, also when that is shared
FetchContent_MakeAvailable(freetype)
set(BUILD_SHARED_LIBS ${_leyenda_shared})

# Little-CMS (MIT): ICC colour management.
FetchContent_Declare(lcms2
  URL https://github.com/mm2/Little-CMS/archive/refs/tags/lcms2.20.tar.gz
  URL_HASH SHA256=49908a4492fe7fc886517d636474bd953ebe698d38ecd3ee5862dfa308dd43ae
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  SOURCE_SUBDIR do-not-add)
FetchContent_MakeAvailable(lcms2)
file(GLOB _lcms_srcs ${lcms2_SOURCE_DIR}/src/*.c)
add_library(leyenda_lcms2 STATIC ${_lcms_srcs})
target_include_directories(leyenda_lcms2 BEFORE PRIVATE ${lcms2_SOURCE_DIR}/src)
target_include_directories(leyenda_lcms2 ${_leyenda_sys} BEFORE PUBLIC ${lcms2_SOURCE_DIR}/include)
add_library(Leyenda::lcms2 ALIAS leyenda_lcms2)

# OpenJPEG (BSD-2-Clause): JPEG 2000 decoding. The decoder sources are kept in third_party/openjpeg.
set(_opj ${PROJECT_SOURCE_DIR}/third_party/openjpeg/src)
set(_opj_srcs thread.c bio.c cio.c dwt.c event.c ht_dec.c image.c invert.c j2k.c jp2.c mct.c mqc.c openjpeg.c
  opj_clock.c pi.c t1.c t2.c tcd.c tgt.c function_list.c opj_malloc.c sparse_array.c)
list(TRANSFORM _opj_srcs PREPEND ${_opj}/)
add_library(leyenda_openjp2 STATIC ${_opj_srcs})
target_include_directories(leyenda_openjp2 ${_leyenda_sys} BEFORE PUBLIC ${_opj})
find_package(Threads REQUIRED)
if(WIN32)
  target_compile_definitions(leyenda_openjp2 PUBLIC OPJ_STATIC PRIVATE MUTEX_win32)
else()
  target_compile_definitions(leyenda_openjp2 PUBLIC OPJ_STATIC PRIVATE MUTEX_pthread)
endif()
target_link_libraries(leyenda_openjp2 PUBLIC Threads::Threads)
set_target_properties(leyenda_openjp2 PROPERTIES C_STANDARD 99)
add_library(Leyenda::openjp2 ALIAS leyenda_openjp2)

# Brotli (MIT): BrotliDecode streams (PDF 2.0). The decoder sources are kept in third_party/brotli.
set(_br ${PROJECT_SOURCE_DIR}/third_party/brotli/c)
file(GLOB _br_srcs ${_br}/common/*.c ${_br}/dec/*.c)
add_library(leyenda_brotli STATIC ${_br_srcs})
target_include_directories(leyenda_brotli ${_leyenda_sys} BEFORE PUBLIC ${_br}/include)
set_target_properties(leyenda_brotli PROPERTIES C_STANDARD 99)
if(MSVC)
  target_compile_definitions(leyenda_brotli PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_library(Leyenda::brotli ALIAS leyenda_brotli)

# TF-PSA-Crypto from Mbed TLS (Apache-2.0): signature value checks. The sources are kept in third_party/mbedtls,
# configured by leyenda_crypto_config.h for verification only.
set(_mb ${PROJECT_SOURCE_DIR}/third_party/mbedtls)
file(GLOB _mb_srcs ${_mb}/core/*.c ${_mb}/drivers/builtin/src/*.c ${_mb}/extras/*.c ${_mb}/platform/*.c
     ${_mb}/utilities/*.c)
add_library(leyenda_mbedcrypto STATIC ${_mb_srcs})
target_compile_definitions(leyenda_mbedcrypto PUBLIC TF_PSA_CRYPTO_CONFIG_FILE="leyenda_crypto_config.h")
target_include_directories(leyenda_mbedcrypto ${_leyenda_sys} BEFORE PUBLIC ${_mb} ${_mb}/include
                           ${_mb}/drivers/builtin/include)
target_include_directories(leyenda_mbedcrypto PRIVATE ${_mb}/drivers/pqcp/include ${_mb}/core
                           ${_mb}/drivers/builtin/src ${_mb}/utilities ${_mb}/platform ${_mb}/extras ${_mb}/dispatch)
set_target_properties(leyenda_mbedcrypto PROPERTIES C_STANDARD 99 C_VISIBILITY_PRESET hidden)
if(MSVC)
  target_compile_definitions(leyenda_mbedcrypto PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_library(Leyenda::mbedcrypto ALIAS leyenda_mbedcrypto)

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
# libjpeg-turbo builds one architecture at a time: several Apple architectures are built apart and joined.
list(LENGTH CMAKE_OSX_ARCHITECTURES _tj_narch)
set(_tj_archs "")
if(APPLE AND _tj_narch GREATER 1)
  set(_tj_archs ${CMAKE_OSX_ARCHITECTURES})
elseif(CMAKE_OSX_ARCHITECTURES)
  list(APPEND _tj_args "-DCMAKE_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}")
endif()
# Its SIMD code for x86 and x86-64 is assembled with NASM (or Yasm), found on PATH or given as
# CMAKE_ASM_NASM_COMPILER. Without one, configuring fails unless LEYENDA_REQUIRE_JPEG_SIMD is OFF; ARM targets build
# their SIMD code with the C compiler.
option(LEYENDA_REQUIRE_JPEG_SIMD "Fail to configure an x86 or x86-64 build that cannot build the SIMD code of libjpeg-turbo" ON)
function(_tj_is_x86 out arch)
  string(TOLOWER "${arch}" arch)
  if(arch MATCHES "^(x86_64|amd64|x64|i[3-6]86|x86)$")
    set(${out} ON PARENT_SCOPE)
  else()
    set(${out} OFF PARENT_SCOPE)
  endif()
endfunction()
if(_tj_narch EQUAL 1)
  set(_tj_target_arch ${CMAKE_OSX_ARCHITECTURES})
elseif(ANDROID_ABI)
  set(_tj_target_arch ${ANDROID_ABI})
elseif(CMAKE_C_COMPILER_ARCHITECTURE_ID)
  set(_tj_target_arch ${CMAKE_C_COMPILER_ARCHITECTURE_ID})
else()
  set(_tj_target_arch ${CMAKE_SYSTEM_PROCESSOR})
endif()
_tj_is_x86(_tj_x86 "${_tj_target_arch}")
foreach(_tj_a IN LISTS CMAKE_OSX_ARCHITECTURES)
  _tj_is_x86(_tj_ax "${_tj_a}")
  if(_tj_ax)
    set(_tj_x86 ON)
  endif()
endforeach()
if(CMAKE_ASM_NASM_COMPILER)
  list(APPEND _tj_args "-DCMAKE_ASM_NASM_COMPILER=${CMAKE_ASM_NASM_COMPILER}")
endif()
set(_tj_require OFF)
# A NASM assembler from the toolchain that cannot be started on this host: no SIMD code.
if(CMAKE_CROSSCOMPILING AND CMAKE_ASM_NASM_COMPILER)
  execute_process(COMMAND ${CMAKE_ASM_NASM_COMPILER} --version RESULT_VARIABLE _tj_nasm OUTPUT_QUIET ERROR_QUIET)
  if(NOT _tj_nasm MATCHES "^[0-9]+$")
    if(_tj_x86 AND LEYENDA_REQUIRE_JPEG_SIMD)
      message(FATAL_ERROR "${CMAKE_ASM_NASM_COMPILER} cannot be started (${_tj_nasm}): libjpeg-turbo needs it for its "
                          "SIMD code. Give a NASM that runs here as CMAKE_ASM_NASM_COMPILER, or build without SIMD "
                          "with -DLEYENDA_REQUIRE_JPEG_SIMD=OFF.")
    endif()
    message(STATUS "libjpeg-turbo without SIMD: ${CMAKE_ASM_NASM_COMPILER} cannot be started (${_tj_nasm})")
    list(APPEND _tj_args -DWITH_SIMD=OFF)
  elseif(_tj_x86 AND LEYENDA_REQUIRE_JPEG_SIMD)
    set(_tj_require ON)
  endif()
elseif(_tj_x86 AND LEYENDA_REQUIRE_JPEG_SIMD)
  set(_tj_require ON)
endif()
if(_tj_require AND NOT CMAKE_ASM_NASM_COMPILER AND NOT DEFINED ENV{ASM_NASM})
  find_program(LEYENDA_NASM NAMES nasm yasm)
  if(NOT LEYENDA_NASM)
    message(FATAL_ERROR "No NASM or Yasm found: libjpeg-turbo needs one for its SIMD code on x86. Install NASM, give it "
                        "as CMAKE_ASM_NASM_COMPILER, or build without SIMD with -DLEYENDA_REQUIRE_JPEG_SIMD=OFF.")
  endif()
  list(APPEND _tj_args "-DCMAKE_ASM_NASM_COMPILER=${LEYENDA_NASM}")
endif()
set(_tj_url https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/3.1.2/libjpeg-turbo-3.1.2.tar.gz)
set(_tj_hash SHA256=8f0012234b464ce50890c490f18194f913a7b1f4e6a03d6644179fa0f867d0cf)
set(_tj_common
  -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
  -DCMAKE_INSTALL_LIBDIR=lib
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON
  ${_tj_args}
  -DENABLE_SHARED=OFF
  -DWITH_TURBOJPEG=ON
  -DWITH_TOOLS=OFF
  -DWITH_TESTS=OFF)
if(NOT _tj_archs)
  ExternalProject_Add(libjpeg_turbo_ext
    URL ${_tj_url}
    URL_HASH ${_tj_hash}
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    CMAKE_ARGS -DCMAKE_INSTALL_PREFIX=${_tj_prefix} ${_tj_common} -DREQUIRE_SIMD=${_tj_require}
    BUILD_BYPRODUCTS ${_tj_lib})
else()
  set(_tj_parts "")
  set(_tj_steps "")
  list(GET _tj_archs 0 _tj_first)
  foreach(_tj_arch IN LISTS _tj_archs)
    set(_tj_p ${_tj_prefix}-${_tj_arch})
    _tj_is_x86(_tj_arch_x86 "${_tj_arch}")
    if(_tj_arch_x86 AND LEYENDA_REQUIRE_JPEG_SIMD)
      set(_tj_arch_require ON)
    else()
      set(_tj_arch_require OFF)
    endif()
    ExternalProject_Add(libjpeg_turbo_ext_${_tj_arch}
      URL ${_tj_url}
      URL_HASH ${_tj_hash}
      DOWNLOAD_EXTRACT_TIMESTAMP ON
      CMAKE_ARGS -DCMAKE_INSTALL_PREFIX=${_tj_p} ${_tj_common}
        -DCMAKE_OSX_ARCHITECTURES=${_tj_arch} -DCMAKE_SYSTEM_PROCESSOR=${_tj_arch} -DREQUIRE_SIMD=${_tj_arch_require}
      BUILD_BYPRODUCTS ${_tj_p}/lib/libturbojpeg.a)
    list(APPEND _tj_parts ${_tj_p}/lib/libturbojpeg.a)
    list(APPEND _tj_steps libjpeg_turbo_ext_${_tj_arch})
  endforeach()
  add_custom_command(OUTPUT ${_tj_lib}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${_tj_prefix}/lib
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${_tj_prefix}-${_tj_first}/include ${_tj_prefix}/include
    COMMAND lipo -create ${_tj_parts} -output ${_tj_lib}
    DEPENDS ${_tj_steps} ${_tj_parts}
    VERBATIM)
  add_custom_target(libjpeg_turbo_ext DEPENDS ${_tj_lib})
endif()
file(MAKE_DIRECTORY ${_tj_prefix}/include)
add_library(leyenda_turbojpeg STATIC IMPORTED GLOBAL)
set_target_properties(leyenda_turbojpeg PROPERTIES IMPORTED_LOCATION ${_tj_lib}
  INTERFACE_INCLUDE_DIRECTORIES ${_tj_prefix}/include)
add_dependencies(leyenda_turbojpeg libjpeg_turbo_ext)
add_library(Leyenda::turbojpeg ALIAS leyenda_turbojpeg)

# Liberation fonts (SIL OFL 1.1): metric-compatible substitutes for non-embedded fonts. Data only.
FetchContent_Declare(liberation_fonts
  URL https://github.com/liberationfonts/liberation-fonts/files/7261482/liberation-fonts-ttf-2.1.5.tar.gz
  URL_HASH SHA256=7191c669bf38899f73a2094ed00f7b800553364f90e2637010a69c0e268f25d0
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  SOURCE_SUBDIR do-not-add)
FetchContent_MakeAvailable(liberation_fonts)
# Fetches one file to 'dest', trying each URL in turn (a pause between tries) until one gives the expected
# SHA-256; a file already there with that hash is kept. Sets 'out' to TRUE or FALSE.
function(leyenda_fetch_file out dest hash)
  set(_have "")
  if(EXISTS ${dest})
    file(SHA256 ${dest} _have)
  endif()
  set(_first ON)
  foreach(_u IN LISTS ARGN)
    if(_have STREQUAL hash)
      break()
    endif()
    if(NOT _first)
      execute_process(COMMAND ${CMAKE_COMMAND} -E sleep 3)
    endif()
    set(_first OFF)
    file(DOWNLOAD ${_u} ${dest} TIMEOUT 120 INACTIVITY_TIMEOUT 30 STATUS _st)
    list(GET _st 0 _code)
    set(_have "")
    if(_code EQUAL 0)
      file(SHA256 ${dest} _have)
    endif()
  endforeach()
  if(_have STREQUAL hash)
    set(${out} TRUE PARENT_SCOPE)
  else()
    set(${out} FALSE PARENT_SCOPE)
  endif()
endfunction()
# TeX Gyre Termes, Heros and Heros Cn (GUST Font License, an LPPL 1.3c instance): substitutes shaped like
# Times and Helvetica; TeX Gyre Termes Math: the mathematical symbols of a non-embedded Symbol font. Data only.
# Each file comes from CTAN, checked against its hash; if any is missing, from the foundry's archives.
set(_tg_dir ${CMAKE_BINARY_DIR}/_deps/tex-gyre)
set(_tg_files
  texgyretermes-regular.otf cc3fe7c707b81428d23d54df3eadd9228a2bf6a4d43125d94df56f5f63134659
  texgyretermes-bold.otf 2fb3e952065fa153c7e4e64e04b98b9d79225739b6025aa3f0f0782d299ff61e
  texgyretermes-italic.otf 6dd103a1672e50568cd2f8a706ccd48443d44d7d073a59d2286f4e6f746575d6
  texgyretermes-bolditalic.otf 1bf6af99cb0e26c12951317032d79b96ae009551e59ccf02a5b24f325ecfec87
  texgyreheros-regular.otf 6ae1a09d5a940367b7aaaa91ee8bd8a2c333bfe193e7096e23f931357d62081f
  texgyreheros-bold.otf b170162835f4efc288886dd4231406dc47e19b614cf4416836635599d44a7d60
  texgyreheros-italic.otf 6473df7fa107b3fb4be38973710afe22b0640c2ac076d5337cf126bed9aa108c
  texgyreheros-bolditalic.otf 166fc6d068d9c9974281555cb3d730365537a9b676ab269bb5163f5a75496505
  texgyreheroscn-regular.otf 1ecf653e4245d8e95e913fa43e3cf7cc8f25e2ff03ba16df7db1a9e83a401a7a
  texgyreheroscn-bold.otf ba3b1a5915994b4186d0debe81ed0a45f482fde1750a7bc59b4649f505e4c627
  texgyreheroscn-italic.otf bbafd5028dd4631d5320ee8c3caafccf34548dff79496f5373596ef164ada288
  texgyreheroscn-bolditalic.otf af68d9d2e51c756a7b3ea05bbfc8501d561cbab7efd1c57da4202daf92b693e9
  texgyretermes-math.otf e5ce42b4fe826b7ea4c0874359decf0b294439355c511a4794107a9924e2cd5a)
set(_tg_ok ON)
set(_tg_paths)
list(LENGTH _tg_files _tg_n)
math(EXPR _tg_last "${_tg_n} - 1")
foreach(_i RANGE 0 ${_tg_last} 2)
  math(EXPR _j "${_i} + 1")
  list(GET _tg_files ${_i} _f)
  list(GET _tg_files ${_j} _h)
  if(_f STREQUAL "texgyretermes-math.otf")
    set(_p fonts/tex-gyre-math/opentype/${_f})
  else()
    set(_p fonts/tex-gyre/opentype/${_f})
  endif()
  # The CTAN redirector picks a mirror per request; then two fixed mirrors.
  leyenda_fetch_file(_got ${_tg_dir}/${_f} ${_h} https://mirrors.ctan.org/${_p} https://mirrors.ctan.org/${_p}
    https://mirrors.ctan.org/${_p} https://ftp.math.utah.edu/pub/ctan/tex-archive/${_p} https://mirror.init7.net/ctan/${_p})
  if(_got)
    list(APPEND _tg_paths ${_tg_dir}/${_f})
  else()
    set(_tg_ok OFF)
  endif()
endforeach()
if(NOT _tg_ok)
  message(STATUS "TeX Gyre from CTAN incomplete: using the foundry's archives")
  FetchContent_Declare(tex_gyre_fonts
    URL https://www.gust.org.pl/projects/e-foundry/tex-gyre/whole/tg2_501otf.zip
    URL_HASH SHA256=d7f8be5317bec4e644cf16c5abf876abeeb83c43dbec0ccb4eee4516b73b1bbe
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR do-not-add)
  FetchContent_MakeAvailable(tex_gyre_fonts)
  FetchContent_Declare(tex_gyre_math
    URL https://www.gust.org.pl/projects/e-foundry/tg-math/download/texgyretermes-math-1543.zip
    URL_HASH SHA256=5875b39d3987cbe4258e5933a2292fbece870177053c5a8f495492769e2d4bb2
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR do-not-add)
  FetchContent_MakeAvailable(tex_gyre_math)
  file(GLOB _tg_paths ${tex_gyre_fonts_SOURCE_DIR}/texgyretermes-*.otf ${tex_gyre_fonts_SOURCE_DIR}/texgyreheros-*.otf
    ${tex_gyre_fonts_SOURCE_DIR}/texgyreheroscn-*.otf ${tex_gyre_math_SOURCE_DIR}/opentype/texgyretermes-math.otf)
endif()
# Noto Sans Symbols 2 and Noto Sans Symbols (SIL OFL 1.1, one licence): the dingbats of a non-embedded
# ZapfDingbats, the second for the few the first lacks. Data only.
set(_noto_ofl https://raw.githubusercontent.com/google/fonts/8b0a1d0f5983c89bc2b93f1b5fb55f9e252744b5/ofl)
set(_noto_dir ${CMAKE_BINARY_DIR}/_deps/noto-symbols)
set(_noto_raw https://github.com/google/fonts/raw/8b0a1d0f5983c89bc2b93f1b5fb55f9e252744b5/ofl)
foreach(_n "notosanssymbols2/NotoSansSymbols2-Regular.ttf;NotoSansSymbols2-Regular.ttf;7d5fb73b7ca67a6798101741f5d280a3d016a56a197afcd4199dbb57b4b82a21"
           "notosanssymbols/NotoSansSymbols%5Bwght%5D.ttf;NotoSansSymbols-Regular.ttf;f7e7e04b4a24b6c78893d50cbfd2b2f6cae49617ab047bfef668d252adb128f7"
           "notosanssymbols2/OFL.txt;NotoSansSymbols-OFL.txt;b118dd41337806a5d4797052c77caf3bd096aed783e5eb21b4d11154351e1ac0")
  list(GET _n 0 _src)
  list(GET _n 1 _dst)
  list(GET _n 2 _h)
  leyenda_fetch_file(_got ${_noto_dir}/${_dst} ${_h} ${_noto_ofl}/${_src} ${_noto_ofl}/${_src} ${_noto_raw}/${_src}
    ${_noto_ofl}/${_src})
  if(NOT _got)
    message(FATAL_ERROR "Could not download ${_src} with the expected hash")
  endif()
endforeach()
# URW base-35 D050000L (AGPL 3 with a font exception), the dingbats of a non-embedded ZapfDingbats, and its licence.
# Data only.
set(_urw_raw https://raw.githubusercontent.com/ArtifexSoftware/urw-base35-fonts/c15105598aa7eb256b1ebfcecd3d078801521e73)
set(_urw_dir ${CMAKE_BINARY_DIR}/_deps/urw-base35)
foreach(_n "fonts/D050000L.otf;D050000L.otf;a7bd946b69ae526328f26b5339fb31057dd40950d7b60598f36b2bd06542f105"
           "LICENSE;URW-base35-LICENSE.txt;772b1b47eead8722156abaed483154e1dd1137e7035290550cea6444192a2e3f"
           "COPYING;URW-base35-COPYING.txt;57c8ff33c9c0cfc3ef00e650a1cc910d7ee479a8bc509f6c9209a7c2a11399d6")
  list(GET _n 0 _src)
  list(GET _n 1 _dst)
  list(GET _n 2 _h)
  leyenda_fetch_file(_got ${_urw_dir}/${_dst} ${_h} ${_urw_raw}/${_src} ${_urw_raw}/${_src} ${_urw_raw}/${_src})
  if(NOT _got)
    message(FATAL_ERROR "Could not download ${_src} with the expected hash")
  endif()
endforeach()
# The substitute fonts in one folder, for lp_context_options.font_dir; visible to a parent project.
set(_subst_dir ${CMAKE_BINARY_DIR}/substitute-fonts)
file(GLOB _subst_files ${liberation_fonts_SOURCE_DIR}/*.ttf ${liberation_fonts_SOURCE_DIR}/LICENSE
  ${_noto_dir}/NotoSansSymbols2-Regular.ttf ${_noto_dir}/NotoSansSymbols-Regular.ttf ${_noto_dir}/NotoSansSymbols-OFL.txt
  ${_urw_dir}/D050000L.otf ${_urw_dir}/URW-base35-LICENSE.txt ${_urw_dir}/URW-base35-COPYING.txt)
list(APPEND _subst_files ${_tg_paths})
file(COPY ${_subst_files} DESTINATION ${_subst_dir})
configure_file(${CMAKE_CURRENT_LIST_DIR}/../third_party/tex-gyre/GUST-FONT-LICENSE.txt ${_subst_dir}/GUST-FONT-LICENSE.txt COPYONLY)
set(LEYENDA_SUBSTITUTE_FONT_DIR ${_subst_dir} CACHE INTERNAL "")
