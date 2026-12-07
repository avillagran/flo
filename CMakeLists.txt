cmake_minimum_required(VERSION 3.16)
project(flo VERSION 0.0.2 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR "Build out of tree: cmake -S . -B build")
endif()

add_compile_options(-Wall -Wextra)
add_compile_definitions(_GNU_SOURCE FLO_VERSION="${PROJECT_VERSION}")

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)

# Homebrew's libffi.pc can reference an older/newer CommandLineTools SDK path
# that is not installed on the machine. Generate a build-local libffi.pc
# pointing at the active macOS SDK so pkg-config resolves glib/gio cleanly
# without modifying /opt/homebrew.
if(APPLE AND PKG_CONFIG_EXECUTABLE)
  execute_process(
    COMMAND ${PKG_CONFIG_EXECUTABLE} --cflags-only-I libffi
    OUTPUT_VARIABLE _flo_ffi_cflags
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
  set(_flo_ffi_broken FALSE)
  if(_flo_ffi_cflags)
    separate_arguments(_flo_ffi_flags UNIX_COMMAND "${_flo_ffi_cflags}")
    foreach(_f ${_flo_ffi_flags})
      if(_f MATCHES "^-I(.+)")
        if(NOT EXISTS "${CMAKE_MATCH_1}")
          set(_flo_ffi_broken TRUE)
        endif()
      endif()
    endforeach()
  endif()
  if(_flo_ffi_broken)
    execute_process(
      COMMAND xcrun --show-sdk-path
      OUTPUT_VARIABLE _flo_macos_sdk
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET)
    if(_flo_macos_sdk AND EXISTS "${_flo_macos_sdk}/usr/include/ffi")
      file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/pkgconfig")
      file(WRITE "${CMAKE_BINARY_DIR}/pkgconfig/libffi.pc"
        "prefix=${_flo_macos_sdk}/usr\n"
        "exec_prefix=/usr\n"
        "libdir=\${exec_prefix}/lib\n"
        "includedir=\${prefix}/include/ffi\n"
        "\n"
        "Name: libffi\n"
        "Description: Library supporting Foreign Function Interfaces\n"
        "Version: 3.4-rc1\n"
        "Libs: -L\${libdir} -lffi\n"
        "Cflags: -I\${includedir}\n")
      if(DEFINED ENV{PKG_CONFIG_PATH} AND NOT "$ENV{PKG_CONFIG_PATH}" STREQUAL "")
        set(ENV{PKG_CONFIG_PATH} "${CMAKE_BINARY_DIR}/pkgconfig:$ENV{PKG_CONFIG_PATH}")
      else()
        set(ENV{PKG_CONFIG_PATH} "${CMAKE_BINARY_DIR}/pkgconfig")
      endif()
      message(STATUS "Using build-local libffi.pc shim for macOS SDK: ${_flo_macos_sdk}")
    endif()
  endif()
endif()

pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0 gio-unix-2.0)
# Decoders only go into the thumbnail worker process, never into `flo`.
pkg_check_modules(PNG REQUIRED IMPORTED_TARGET libpng)
pkg_check_modules(JPEG REQUIRED IMPORTED_TARGET libjpeg)

option(FLO_BUILD_TESTS "Build the core tests" ON)

# ---------------------------------------------------------------------------
# flo-core: the non-UI core (no FLTK, no toolkit). See docs/CORE.md.
# ---------------------------------------------------------------------------
# Flo's icon and its templates for Omarchy's icon sets, compiled in
# (core/omarchy_icons.h).
foreach(f packaging/flo.svg packaging/omarchy-icons/papercraft/flo.svg.tpl packaging/omarchy-icons/arcade/flo.svg.tpl)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/${f})
endforeach()
file(READ packaging/flo.svg FLO_ICON_SVG)
file(READ packaging/omarchy-icons/papercraft/flo.svg.tpl FLO_TPL_PAPERCRAFT)
file(READ packaging/omarchy-icons/arcade/flo.svg.tpl FLO_TPL_ARCADE)
configure_file(src/core/omarchy_icons_data.cpp.in ${CMAKE_CURRENT_BINARY_DIR}/omarchy_icons_data.cpp @ONLY)

add_library(flo-core STATIC
  src/core/clipboard.cpp
  src/core/default_apps.cpp
  src/core/dbus_service.cpp
  src/core/entry.cpp
  src/core/event_queue.cpp
  src/core/fileops.cpp
  src/core/folder_views.cpp
  src/core/fsutil.cpp
  src/core/gmain_thread.cpp
  src/core/gvfs_fuse.cpp
  src/core/json.cpp
  src/core/lister.cpp
  src/core/mounter.cpp
  src/core/name_filter.cpp
  src/core/natural_sort.cpp
  src/core/omarchy_icons.cpp
  ${CMAKE_CURRENT_BINARY_DIR}/omarchy_icons_data.cpp
  src/core/path_completion.cpp
  src/core/network.cpp
  src/core/places.cpp
  src/core/plugins.cpp
  src/core/portal_service.cpp
  src/core/rail_order.cpp
  src/core/process.cpp
  src/core/recents.cpp
  src/core/search.cpp
  src/core/text_preview.cpp
  src/core/server_scan.cpp
  src/core/session.cpp
  src/core/settings.cpp
  src/core/shortcuts.cpp
  src/core/properties.cpp
  src/core/starred.cpp
  src/core/thumbnail_cache.cpp
  src/core/thumbnail_service.cpp
  src/core/thumbnailers.cpp
  src/core/trash.cpp
  src/core/tree_size.cpp
  src/core/undo.cpp
  src/core/uri.cpp
  src/core/watcher.cpp
  src/core/xdg.cpp
)
target_include_directories(flo-core PUBLIC src)
target_link_libraries(flo-core PUBLIC PkgConfig::GIO Threads::Threads)

# ---------------------------------------------------------------------------
# flo-thumbnailer: the sandboxed thumbnail worker process. It decodes JPEG
# and PNG itself and runs the installed .thumbnailer entries for the rest.
# ---------------------------------------------------------------------------
add_library(flo-thumbgen STATIC
  src/thumbnailer/decode.cpp
  src/thumbnailer/generate.cpp
  src/thumbnailer/png_write.cpp
)
target_link_libraries(flo-thumbgen PUBLIC flo-core PkgConfig::PNG PkgConfig::JPEG)

add_executable(flo-thumbnailer src/thumbnailer/main.cpp)
target_link_libraries(flo-thumbnailer PRIVATE flo-thumbgen)

# ---------------------------------------------------------------------------
# flo: the application: the CLI (src/cli.cpp), the window and the preview
# process (src/ui/, when FLO_BUILD_GUI is on).
# ---------------------------------------------------------------------------
add_executable(flo src/main.cpp src/cli.cpp)
target_link_libraries(flo PRIVATE flo-core)

# ===========================================================================
# FLTK for the GUI. The `flo` binary links FLTK statically by default
# (libfltk.a), so FLTK is a build-time dependency only and users don't need
# the fltk package at runtime. -DFLO_SHARED_FLTK=ON links libfltk.so instead.
# flo-core and flo-thumbnailer never link FLTK.
# ===========================================================================
option(FLO_SHARED_FLTK "Link the flo binary against shared FLTK instead of libfltk.a" OFF)
option(FLO_BUILD_GUI "Build the FLTK GUI (src/ui/ and the toolkit submodule)" ON)

# ===========================================================================
# The GUI: src/ui/ on top of the lib-fltk-omarchy toolkit (a submodule in
# third_party/). flo-core keeps building without any of this.
# ===========================================================================
if(FLO_BUILD_GUI)
  find_package(FLTK 1.4 CONFIG QUIET)
  if(NOT FLTK_FOUND AND APPLE)
    # Homebrew's fltk 1.4 bottle ships fltk-config rather than FLTKConfig.cmake.
    # Synthesize a build-local FLTKConfig.cmake so both flo and the toolkit
    # submodule resolve FLTK 1.4 CONFIG targets cleanly.
    find_program(FLTK_CONFIG_EXECUTABLE NAMES fltk-config
      HINTS /opt/homebrew/opt/fltk/bin /usr/local/opt/fltk/bin)
    if(FLTK_CONFIG_EXECUTABLE)
      execute_process(COMMAND ${FLTK_CONFIG_EXECUTABLE} --version
        OUTPUT_VARIABLE _fltk_ver OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
      execute_process(COMMAND ${FLTK_CONFIG_EXECUTABLE} --includedir
        OUTPUT_VARIABLE _fltk_inc OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
      execute_process(COMMAND ${FLTK_CONFIG_EXECUTABLE} --ldflags
        OUTPUT_VARIABLE _fltk_ldflags OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
      if(_fltk_ver VERSION_GREATER_EQUAL "1.4" AND EXISTS "${_fltk_inc}")
        set(_fltk_libdir "")
        set(_fltk_link_opts "")
        separate_arguments(_fltk_flag_list UNIX_COMMAND "${_fltk_ldflags}")
        set(_expect_fw "")
        foreach(_tok ${_fltk_flag_list})
          if(_expect_fw)
            list(APPEND _fltk_link_opts "SHELL:${_expect_fw} ${_tok}")
            set(_expect_fw "")
          elseif(_tok STREQUAL "-framework" OR _tok STREQUAL "-weak_framework")
            set(_expect_fw "${_tok}")
          elseif(_tok MATCHES "^-L(.+)" AND NOT _fltk_libdir)
            set(_fltk_libdir "${CMAKE_MATCH_1}")
          endif()
        endforeach()
        if(EXISTS "${_fltk_libdir}/libfltk.a" AND EXISTS "${_fltk_libdir}/libfltk_images.a")
          file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/cmake")
          file(WRITE "${CMAKE_BINARY_DIR}/cmake/FLTKConfigVersion.cmake"
            "set(PACKAGE_VERSION \"${_fltk_ver}\")\n"
            "if(PACKAGE_VERSION VERSION_LESS PACKAGE_FIND_VERSION)\n"
            "  set(PACKAGE_VERSION_COMPATIBLE FALSE)\n"
            "else()\n"
            "  set(PACKAGE_VERSION_COMPATIBLE TRUE)\n"
            "  if(PACKAGE_FIND_VERSION STREQUAL PACKAGE_VERSION)\n"
            "    set(PACKAGE_VERSION_EXACT TRUE)\n"
            "  endif()\n"
            "endif()\n")
          string(CONCAT _fltk_cfg
            "if(NOT TARGET fltk::fltk)\n"
            "  add_library(fltk::fltk STATIC IMPORTED GLOBAL)\n"
            "  set_target_properties(fltk::fltk PROPERTIES\n"
            "    IMPORTED_LOCATION \"${_fltk_libdir}/libfltk.a\"\n"
            "    INTERFACE_INCLUDE_DIRECTORIES \"${_fltk_inc}\"\n"
            "    INTERFACE_LINK_LIBRARIES \"Threads::Threads\"\n"
            "    INTERFACE_LINK_OPTIONS \"${_fltk_link_opts}\")\n"
            "endif()\n"
            "if(NOT TARGET fltk::images)\n"
            "  add_library(fltk::images STATIC IMPORTED GLOBAL)\n"
            "  set_target_properties(fltk::images PROPERTIES\n"
            "    IMPORTED_LOCATION \"${_fltk_libdir}/libfltk_images.a\"\n"
            "    INTERFACE_INCLUDE_DIRECTORIES \"${_fltk_inc}\"\n"
            "    INTERFACE_LINK_LIBRARIES \"fltk::fltk;PkgConfig::PNG;PkgConfig::JPEG;z\")\n"
            "endif()\n")
          if(EXISTS "${_fltk_libdir}/libfltk.dylib" AND EXISTS "${_fltk_libdir}/libfltk_images.dylib")
            string(APPEND _fltk_cfg
              "if(NOT TARGET fltk::fltk-shared)\n"
              "  add_library(fltk::fltk-shared SHARED IMPORTED GLOBAL)\n"
              "  set_target_properties(fltk::fltk-shared PROPERTIES\n"
              "    IMPORTED_LOCATION \"${_fltk_libdir}/libfltk.dylib\"\n"
              "    INTERFACE_INCLUDE_DIRECTORIES \"${_fltk_inc}\"\n"
              "    INTERFACE_LINK_LIBRARIES \"Threads::Threads\"\n"
              "    INTERFACE_LINK_OPTIONS \"${_fltk_link_opts}\")\n"
              "endif()\n"
              "if(NOT TARGET fltk::images-shared)\n"
              "  add_library(fltk::images-shared SHARED IMPORTED GLOBAL)\n"
              "  set_target_properties(fltk::images-shared PROPERTIES\n"
              "    IMPORTED_LOCATION \"${_fltk_libdir}/libfltk_images.dylib\"\n"
              "    INTERFACE_INCLUDE_DIRECTORIES \"${_fltk_inc}\"\n"
              "    INTERFACE_LINK_LIBRARIES \"fltk::fltk-shared;PkgConfig::PNG;PkgConfig::JPEG;z\")\n"
              "endif()\n")
          endif()
          file(WRITE "${CMAKE_BINARY_DIR}/cmake/FLTKConfig.cmake" "${_fltk_cfg}")
          set(FLTK_DIR "${CMAKE_BINARY_DIR}/cmake" CACHE PATH "Generated FLTK config dir" FORCE)
          message(STATUS "Using fltk-config (${_fltk_ver}) via build-local FLTKConfig.cmake")
        endif()
      endif()
    endif()
  endif()
  find_package(FLTK 1.4 CONFIG REQUIRED)
  if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lib-fltk-omarchy/CMakeLists.txt)
    message(FATAL_ERROR "The toolkit submodule is missing: git submodule update --init")
  endif()
  set(FO_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(FO_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(FLTK_OMARCHY_SHARED_FLTK ${FLO_SHARED_FLTK} CACHE BOOL "" FORCE)
  add_subdirectory(third_party/lib-fltk-omarchy EXCLUDE_FROM_ALL)
  file(GLOB FLO_UI_SOURCES CONFIGURE_DEPENDS src/ui/*.cpp)
  target_sources(flo PRIVATE ${FLO_UI_SOURCES})
  # Translation catalogs (i18n/<language>.json), embedded as read-only data.
  file(GLOB FLO_CATALOGS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/i18n/*.json)
  add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/flo_catalogs.cpp
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/i18n
            -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/flo_catalogs.cpp
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed-catalogs.cmake
    DEPENDS ${FLO_CATALOGS} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed-catalogs.cmake
    COMMENT "Embedding translation catalogs")
  target_sources(flo PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/flo_catalogs.cpp)
  target_link_libraries(flo PRIVATE fltk-omarchy::fltk-omarchy)
  target_compile_definitions(flo PRIVATE FLO_HAVE_GUI=1)
endif()

install(TARGETS flo flo-thumbnailer RUNTIME DESTINATION bin)

if(FLO_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
