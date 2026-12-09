# macOS platform configuration for Flo.

# Homebrew's libffi.pc can reference an older/newer CommandLineTools SDK path
# that is not installed on the machine. Generate a build-local libffi.pc
# pointing at the active macOS SDK so pkg-config resolves glib/gio cleanly
# without modifying /opt/homebrew.
if(PKG_CONFIG_EXECUTABLE)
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

pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)

set(FLO_PLATFORM_CORE_SOURCES
  src/platform/macos/dbus_service.cpp
  src/platform/macos/mounter.cpp
  src/platform/macos/portal_service.cpp
  src/platform/macos/sys.cpp
  src/platform/macos/watcher.cpp
)

set(FLO_PLATFORM_UI_SOURCES
  src/platform/macos/desktop.cpp
)

# Homebrew's fltk 1.4 bottle ships fltk-config rather than FLTKConfig.cmake.
# Synthesize a build-local FLTKConfig.cmake with Apple frameworks (Cocoa,
# weak UniformTypeIdentifiers, weak ScreenCaptureKit) so both flo and the
# toolkit submodule resolve FLTK 1.4 CONFIG targets cleanly.
function(flo_platform_prepare_fltk)
  find_package(FLTK 1.4 CONFIG QUIET)
  if(FLTK_FOUND)
    return()
  endif()
  find_program(FLTK_CONFIG_EXECUTABLE NAMES fltk-config
    HINTS /opt/homebrew/opt/fltk/bin /usr/local/opt/fltk/bin)
  if(NOT FLTK_CONFIG_EXECUTABLE)
    return()
  endif()
  execute_process(COMMAND ${FLTK_CONFIG_EXECUTABLE} --version
    OUTPUT_VARIABLE _fltk_ver OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  execute_process(COMMAND ${FLTK_CONFIG_EXECUTABLE} --includedir
    OUTPUT_VARIABLE _fltk_inc OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  execute_process(COMMAND ${FLTK_CONFIG_EXECUTABLE} --ldflags
    OUTPUT_VARIABLE _fltk_ldflags OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  if(NOT (_fltk_ver VERSION_GREATER_EQUAL "1.4" AND EXISTS "${_fltk_inc}"))
    return()
  endif()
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
  if(NOT (EXISTS "${_fltk_libdir}/libfltk.a" AND EXISTS "${_fltk_libdir}/libfltk_images.a"))
    return()
  endif()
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
endfunction()

# Assemble a native macOS application bundle at build/Flo.app containing both
# `flo` and `flo-thumbnailer`, while keeping build/flo usable directly as a CLI.
function(flo_platform_post_build)
  if(NOT FLO_BUILD_GUI)
    return()
  endif()
  if(CMAKE_OSX_DEPLOYMENT_TARGET)
    set(FLO_MACOS_MIN_VERSION "${CMAKE_OSX_DEPLOYMENT_TARGET}")
  else()
    set(FLO_MACOS_MIN_VERSION "14.0")
  endif()
  set(_plist_in "${CMAKE_SOURCE_DIR}/packaging/macos/Info.plist.in")
  set(_plist_gen "${CMAKE_BINARY_DIR}/macos/Info.plist")
  configure_file("${_plist_in}" "${_plist_gen}" @ONLY)
  set(_bundle "${CMAKE_BINARY_DIR}/Flo.app")
  add_custom_target(flo-app ALL
    DEPENDS flo flo-thumbnailer "${_plist_gen}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_bundle}/Contents/MacOS" "${_bundle}/Contents/Resources"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_plist_gen}" "${_bundle}/Contents/Info.plist"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:flo>" "${_bundle}/Contents/MacOS/flo"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:flo-thumbnailer>" "${_bundle}/Contents/MacOS/flo-thumbnailer"
    COMMENT "Assembling Flo.app bundle")
endfunction()
