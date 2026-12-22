# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
# libleyendapdf_jni: the JNI library of the Kotlin bindings, with the C library linked in.
add_library(leyendapdf_jni SHARED jni/leyendapdf_jni.c)
target_link_libraries(leyendapdf_jni PRIVATE LeyendaPDF::leyendapdf)
if(NOT WIN32)
  find_package(Threads REQUIRED)
  target_link_libraries(leyendapdf_jni PRIVATE Threads::Threads)
endif()
set_target_properties(leyendapdf_jni PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF
                                               C_VISIBILITY_PRESET hidden)
if(NOT ANDROID)
  find_package(JNI QUIET)  # only the headers are used
  if(NOT JAVA_INCLUDE_PATH OR NOT JAVA_INCLUDE_PATH2)
    message(FATAL_ERROR "LEYENDA_KOTLIN needs the JNI headers of a JDK; set JAVA_HOME")
  endif()
  target_include_directories(leyendapdf_jni SYSTEM PRIVATE ${JAVA_INCLUDE_PATH} ${JAVA_INCLUDE_PATH2})
endif()
if(CMAKE_SYSTEM_NAME MATCHES "Linux|Android")
  # Only the JNI functions are exported; the library is not unloaded once loaded.
  target_link_options(leyendapdf_jni PRIVATE "LINKER:--exclude-libs,ALL" "LINKER:--no-undefined" "LINKER:-z,nodelete")
endif()
if(APPLE)
  target_link_options(leyendapdf_jni PRIVATE "LINKER:-exported_symbol,_Java_*" "LINKER:-exported_symbol,_JNI_OnLoad")
endif()
if(ANDROID)
  target_link_options(leyendapdf_jni PRIVATE "LINKER:-z,max-page-size=16384")
endif()
if(MSVC)
  target_compile_options(leyendapdf_jni PRIVATE /W4 $<$<BOOL:${LEYENDA_WERROR}>:/WX>)
else()
  target_compile_options(leyendapdf_jni PRIVATE -Wall -Wextra -Wpedantic -Wshadow $<$<BOOL:${LEYENDA_WERROR}>:-Werror>)
endif()

# The Kotlin test program, run on the desktop JVM against this library.
if(LEYENDA_TESTS AND NOT ANDROID AND NOT CMAKE_CROSSCOMPILING)
  find_package(Java 11 COMPONENTS Runtime)
  find_program(LEYENDA_KOTLINC kotlinc)
  if(Java_JAVA_EXECUTABLE AND LEYENDA_KOTLINC)
    get_filename_component(_java "${Java_JAVA_EXECUTABLE}" REALPATH)
    get_filename_component(_java_home "${_java}" DIRECTORY)
    get_filename_component(_java_home "${_java_home}" DIRECTORY)
    file(GLOB_RECURSE _kotlin_sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.kt)
    set(_jar ${CMAKE_CURRENT_BINARY_DIR}/leyendapdf-test.jar)
    add_custom_command(OUTPUT ${_jar}
      COMMAND ${CMAKE_COMMAND} -E env JAVA_HOME=${_java_home} ${LEYENDA_KOTLINC} -Werror -jvm-target 11
              -include-runtime -d ${_jar} ${CMAKE_CURRENT_SOURCE_DIR}/src/main/kotlin
              ${CMAKE_CURRENT_SOURCE_DIR}/src/test/kotlin
      DEPENDS ${_kotlin_sources}
      COMMENT "Compiling the Kotlin bindings and their test"
      VERBATIM)
    add_custom_target(leyendapdf_kotlin_test ALL DEPENDS ${_jar})
    # java.io is opened to the test for the descriptor of an open file.
    add_test(NAME leyenda_kotlin COMMAND ${Java_JAVA_EXECUTABLE} -Xcheck:jni --add-opens=java.base/java.io=ALL-UNNAMED
             -Dleyendapdf.library=$<TARGET_FILE:leyendapdf_jni> -jar ${_jar} ${CMAKE_CURRENT_BINARY_DIR})
  else()
    message(STATUS "Kotlin test not built: needs kotlinc and a Java runtime")
  endif()
endif()
