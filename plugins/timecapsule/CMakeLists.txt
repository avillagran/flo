cmake_minimum_required(VERSION 3.20)
project(flo-plugin-timecapsule VERSION 0.0.5 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(FUSE3 REQUIRED IMPORTED_TARGET fuse3)
pkg_check_modules(SMBCLIENT REQUIRED IMPORTED_TARGET smbclient)

add_executable(flo-plugin-timecapsule main.cpp)
# libfuse3 changed its soname (.so.3 to .so.4), so a build made on one
# distribution does not start on another. Release builds carry libfuse3.
option(FLO_STATIC_FUSE "Link libfuse3 statically" OFF)
if(FLO_STATIC_FUSE)
  find_library(FUSE3_STATIC libfuse3.a HINTS ${FUSE3_LIBRARY_DIRS} ${FUSE3_LIBDIR} REQUIRED)
  find_package(Threads REQUIRED)
  target_include_directories(flo-plugin-timecapsule PRIVATE ${FUSE3_INCLUDE_DIRS})
  target_compile_options(flo-plugin-timecapsule PRIVATE ${FUSE3_CFLAGS_OTHER})
  target_link_libraries(flo-plugin-timecapsule PRIVATE ${FUSE3_STATIC} Threads::Threads ${CMAKE_DL_LIBS}
                        PkgConfig::SMBCLIENT)
else()
  target_link_libraries(flo-plugin-timecapsule PRIVATE PkgConfig::FUSE3 PkgConfig::SMBCLIENT)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(flo-plugin-timecapsule PRIVATE -Wall -Wextra -Os)
endif()

configure_file(manifest.json.in ${CMAKE_CURRENT_BINARY_DIR}/manifest.json @ONLY)
