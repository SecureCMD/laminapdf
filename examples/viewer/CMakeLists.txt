# lamina-viewer: minimal viewer on the C API, with SDL3.
find_package(SDL3 3.2 CONFIG QUIET)
if(NOT SDL3_FOUND)
  include(FetchContent)
  FetchContent_Declare(SDL3
    URL https://github.com/libsdl-org/SDL/releases/download/release-3.4.18/SDL3-3.4.18.tar.gz
    URL_HASH SHA256=9c75cf16330322c217dedd2e0609f1124f1b54b8633e763467b4684d0f4334a3
    DOWNLOAD_EXTRACT_TIMESTAMP ON)
  set(SDL_SHARED OFF CACHE BOOL "" FORCE)
  set(SDL_STATIC ON CACHE BOOL "" FORCE)
  set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
  set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
  foreach(sub AUDIO CAMERA HAPTIC JOYSTICK GPU POWER SENSOR HIDAPI)
    set(SDL_${sub} OFF CACHE BOOL "" FORCE)
  endforeach()
  FetchContent_MakeAvailable(SDL3)
endif()

add_executable(lamina-viewer WIN32 MACOSX_BUNDLE viewer.c)
set_target_properties(lamina-viewer PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF
  MACOSX_BUNDLE_BUNDLE_NAME "LaminaPDF Viewer" MACOSX_BUNDLE_GUI_IDENTIFIER io.github.securecmd.laminapdf.viewer)
target_link_libraries(lamina-viewer PRIVATE LaminaPDF::laminapdf SDL3::SDL3)
if(MSVC)
  target_compile_options(lamina-viewer PRIVATE /W4 $<$<BOOL:${LAMINA_WERROR}>:/WX>)
else()
  target_compile_options(lamina-viewer PRIVATE -Wall -Wextra -Wpedantic $<$<BOOL:${LAMINA_WERROR}>:-Werror>)
endif()
