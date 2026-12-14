# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
# Third-party libraries, fetched at configure time from pinned release archives (verified by SHA-256)
# and built from source with the project's flags. Licences: third_party/README.md.
include(FetchContent)
set(FETCHCONTENT_QUIET ON)

# libdeflate (MIT): fast whole-buffer zlib decompression.
FetchContent_Declare(libdeflate
  URL https://github.com/ebiggers/libdeflate/releases/download/v1.24/libdeflate-1.24.tar.gz
  URL_HASH SHA256=a0dda1c4b804742066db07b9510876edd09cc0ca06cdc32c5dfe1b2016a26463
  DOWNLOAD_EXTRACT_TIMESTAMP ON)
set(LIBDEFLATE_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_BUILD_STATIC_LIB ON CACHE BOOL "" FORCE)
set(LIBDEFLATE_BUILD_GZIP OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_COMPRESSION_SUPPORT OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_GZIP_SUPPORT OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_ZLIB_SUPPORT ON CACHE BOOL "" FORCE)
set(LIBDEFLATE_DECOMPRESSION_SUPPORT ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(libdeflate)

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
target_include_directories(lamina_zlib SYSTEM PUBLIC ${_z})
if(NOT MSVC)
  target_compile_definitions(lamina_zlib PRIVATE HAVE_UNISTD_H)
endif()
add_library(Lamina::zlib ALIAS lamina_zlib)
