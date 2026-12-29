cmake_minimum_required(VERSION 3.19)
project(flo VERSION 0.0.10 LANGUAGES C CXX)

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
add_compile_definitions(FLO_VERSION="${PROJECT_VERSION}")

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)

if(APPLE)
  include(cmake/macos.cmake)
else()
  include(cmake/linux.cmake)
endif()
# Decoders only go into the thumbnail worker process, never into `flo`.
pkg_check_modules(PNG REQUIRED IMPORTED_TARGET libpng)
pkg_check_modules(JPEG REQUIRED IMPORTED_TARGET libjpeg)

option(FLO_BUILD_TESTS "Build the core tests" ON)
option(FLO_ENABLE_LTO "Enable link-time optimization for Release/MinSizeRel builds" ON)
option(FLO_SELF_UPDATE "Enable GitHub release update checks and in-app self-update" ON)
if(NOT FLO_SELF_UPDATE)
  add_compile_definitions(FLO_DISABLE_SELF_UPDATE=1)
endif()
# Distribution packages offer only the plugins marked as tested.
option(FLO_BETA_PLUGINS "Offer the plugins that are still in beta" ${FLO_SELF_UPDATE})
if(NOT FLO_BETA_PLUGINS)
  add_compile_definitions(FLO_NO_BETA_PLUGINS=1)
endif()
# In a distribution package the plugins are the ones reviewed with it: the
# list in Flo's repository can only take plugins out, and they are always
# those of this version.
option(FLO_LIVE_PLUGINS "Let the list in Flo's repository add plugins to this build's" ${FLO_SELF_UPDATE})
if(NOT FLO_LIVE_PLUGINS)
  add_compile_definitions(FLO_FIXED_PLUGINS=1)
endif()
# A distribution package installs packaging/omarchy-icons beside Omarchy's own
# icon sets, so Flo writes nothing in the user's Omarchy configuration.
option(FLO_USER_ICONS "Write Flo's icon templates in ~/.config/omarchy/icons" ${FLO_SELF_UPDATE})
if(NOT FLO_USER_ICONS)
  add_compile_definitions(FLO_NO_USER_ICONS=1)
endif()

# Code-size and link hygiene for all product targets (tests keep exceptions
# enabled for tests/harness.cpp).
set(FLO_PRODUCT_COMPILE_OPTIONS "")
set(FLO_PRODUCT_LINK_OPTIONS "")
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  list(APPEND FLO_PRODUCT_COMPILE_OPTIONS
    -ffunction-sections
    -fdata-sections
    -fno-exceptions
    -fno-asynchronous-unwind-tables
    $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:-Os>
  )
  if(APPLE)
    list(APPEND FLO_PRODUCT_LINK_OPTIONS -Wl,-dead_strip)
  else()
    list(APPEND FLO_PRODUCT_LINK_OPTIONS
      -Wl,--gc-sections
      -Wl,--as-needed
    )
    # Relative relocations packed (DT_RELR, glibc 2.36+): about 170 KiB less
    # in the binary.
    include(CheckCXXSourceCompiles)
    set(CMAKE_REQUIRED_LINK_OPTIONS -Wl,-z,pack-relative-relocs -Wl,--fatal-warnings)
    check_cxx_source_compiles("int main() { return 0; }" FLO_HAVE_RELR)
    unset(CMAKE_REQUIRED_LINK_OPTIONS)
    if(FLO_HAVE_RELR)
      list(APPEND FLO_PRODUCT_LINK_OPTIONS -Wl,-z,pack-relative-relocs)
    endif()
  endif()
  if(FLO_ENABLE_LTO)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
      set(_flo_lto_flag -flto=auto)
    else()
      set(_flo_lto_flag -flto)
    endif()
    list(APPEND FLO_PRODUCT_COMPILE_OPTIONS $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:${_flo_lto_flag}>)
    list(APPEND FLO_PRODUCT_LINK_OPTIONS $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:${_flo_lto_flag}>)
  endif()
endif()

function(flo_configure_product_target target)
  target_compile_options(${target} PRIVATE ${FLO_PRODUCT_COMPILE_OPTIONS})
  get_target_property(_type ${target} TYPE)
  if(_type STREQUAL "EXECUTABLE")
    target_link_options(${target} PRIVATE ${FLO_PRODUCT_LINK_OPTIONS})
  endif()
endfunction()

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

include(cmake/plugin_catalog.cmake)
# What is new in every version, for Preferences.
file(READ CHANGELOG.md FLO_CHANGELOG)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS CHANGELOG.md)
configure_file(src/core/changelog_data.cpp.in ${CMAKE_CURRENT_BINARY_DIR}/changelog_data.cpp @ONLY)

add_library(flo-core STATIC
  src/core/changelog.cpp
  ${CMAKE_CURRENT_BINARY_DIR}/changelog_data.cpp
  src/core/clipboard.cpp
  src/core/default_apps.cpp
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
  src/core/plugin_catalog.cpp
  src/core/plugin_session.cpp
  src/core/plugin_tools.cpp
  src/core/plugins.cpp
  src/core/portal_common.cpp
  src/core/rail_order.cpp
  src/core/process.cpp
  src/core/recents.cpp
  src/core/row_index.cpp
  src/core/search.cpp
  src/core/text_preview.cpp
  src/core/server_scan.cpp
  src/core/session.cpp
  src/core/settings.cpp
  src/core/shortcuts.cpp
  src/core/properties.cpp
  src/core/starred.cpp
  src/core/terminal.cpp
  src/core/thumbnail_cache.cpp
  src/core/thumbnail_service.cpp
  src/core/thumbnailers.cpp
  src/core/trash.cpp
  src/core/tree_size.cpp
  src/core/undo.cpp
  src/core/updater.cpp
  src/core/uri.cpp
  src/core/ws_discovery.cpp
  src/core/xdg.cpp
  ${FLO_PLATFORM_CORE_SOURCES}
)
target_include_directories(flo-core PUBLIC src PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(flo-core PUBLIC PkgConfig::GIO Threads::Threads)
flo_configure_product_target(flo-core)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  # Keep hot listing, sorting, filtering and search loops at -O2 while the rest
  # of the binary optimizes for code size (-Os) to minimize paged-in .text PSS.
  set_source_files_properties(
    src/core/entry.cpp
    src/core/lister.cpp
    src/core/name_filter.cpp
    src/core/natural_sort.cpp
    src/core/search.cpp
    PROPERTIES COMPILE_OPTIONS "$<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:-O2>"
  )
endif()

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
flo_configure_product_target(flo-thumbgen)

add_executable(flo-thumbnailer src/thumbnailer/main.cpp)
target_link_libraries(flo-thumbnailer PRIVATE flo-thumbgen)
flo_configure_product_target(flo-thumbnailer)

# ---------------------------------------------------------------------------
# flo: the application: the CLI (src/cli.cpp), the window and the preview
# process (src/ui/, when FLO_BUILD_GUI is on).
# ---------------------------------------------------------------------------
add_executable(flo src/main.cpp src/cli.cpp)
target_link_libraries(flo PRIVATE flo-core)
flo_configure_product_target(flo)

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
  flo_platform_prepare_fltk()
  find_package(FLTK 1.4 CONFIG REQUIRED)
  if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lib-fltk-omarchy/CMakeLists.txt)
    message(FATAL_ERROR "The toolkit submodule is missing: git submodule update --init")
  endif()
  set(FO_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(FO_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(FLTK_OMARCHY_SHARED_FLTK ${FLO_SHARED_FLTK} CACHE BOOL "" FORCE)
  add_subdirectory(third_party/lib-fltk-omarchy EXCLUDE_FROM_ALL)
  flo_configure_product_target(fltk-omarchy)
  file(GLOB FLO_UI_SOURCES CONFIGURE_DEPENDS src/ui/*.cpp)
  target_sources(flo PRIVATE ${FLO_UI_SOURCES} ${FLO_PLATFORM_UI_SOURCES})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(
      src/ui/thumbs.cpp
      PROPERTIES COMPILE_OPTIONS "$<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:-O2>"
    )
  endif()
  # Translation catalogs (i18n/<language>.json), compressed with zlib and
  # decompressed lazily for the active language only.
  add_executable(flo-pack-catalogs cmake/pack_catalogs.cpp)
  target_link_libraries(flo-pack-catalogs PRIVATE ZLIB::ZLIB)
  file(GLOB FLO_CATALOGS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/i18n/*.json)
  add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/flo_catalogs.cpp
    COMMAND flo-pack-catalogs ${CMAKE_CURRENT_SOURCE_DIR}/i18n ${CMAKE_CURRENT_BINARY_DIR}/flo_catalogs.cpp
    DEPENDS flo-pack-catalogs ${FLO_CATALOGS}
    COMMENT "Compressing and embedding translation catalogs")
  target_sources(flo PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/flo_catalogs.cpp)
  target_link_libraries(flo PRIVATE fltk-omarchy::fltk-omarchy ZLIB::ZLIB)
  target_compile_definitions(flo PRIVATE FLO_HAVE_GUI=1)
endif()

flo_platform_post_build()

install(TARGETS flo flo-thumbnailer RUNTIME DESTINATION bin)

if(FLO_BUILD_TESTS)
  add_subdirectory(plugins/phone EXCLUDE_FROM_ALL)
  enable_testing()
  add_subdirectory(tests)
endif()
