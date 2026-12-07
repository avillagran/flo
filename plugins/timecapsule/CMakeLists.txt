cmake_minimum_required(VERSION 3.20)
project(flo-plugin-timecapsule VERSION 0.0.3 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(FUSE3 REQUIRED IMPORTED_TARGET fuse3)
pkg_check_modules(SMBCLIENT REQUIRED IMPORTED_TARGET smbclient)

add_executable(flo-plugin-timecapsule main.cpp)
target_link_libraries(flo-plugin-timecapsule PRIVATE PkgConfig::FUSE3 PkgConfig::SMBCLIENT)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(flo-plugin-timecapsule PRIVATE -Wall -Wextra -Os)
endif()

configure_file(manifest.json.in ${CMAKE_CURRENT_BINARY_DIR}/manifest.json @ONLY)
