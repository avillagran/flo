# Linux platform configuration for Flo.

add_compile_definitions(_GNU_SOURCE)

pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0 gio-unix-2.0)

set(FLO_PLATFORM_CORE_SOURCES
  src/platform/linux/dbus_service.cpp
  src/platform/linux/portal_service.cpp
  src/platform/linux/sys.cpp
  src/platform/linux/watcher.cpp
)

set(FLO_PLATFORM_UI_SOURCES
  src/platform/linux/desktop.cpp
)

function(flo_platform_prepare_fltk)
endfunction()

function(flo_platform_post_build)
endfunction()
