cmake_minimum_required(VERSION 3.16)
project(flo-plugin-phone VERSION 0.0.6 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(flo-plugin-phone
  main.cpp
  qrcodegen.cpp
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(flo-plugin-phone PRIVATE
    -Wall -Wextra
    -ffunction-sections
    -fdata-sections
    -fno-exceptions
    -fno-asynchronous-unwind-tables
    $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:-Os>
  )
  if(APPLE)
    target_link_options(flo-plugin-phone PRIVATE -Wl,-dead_strip)
  else()
    target_link_options(flo-plugin-phone PRIVATE -Wl,--gc-sections -Wl,--as-needed)
  endif()
endif()

configure_file(manifest.json.in ${CMAKE_CURRENT_BINARY_DIR}/manifest.json @ONLY)
