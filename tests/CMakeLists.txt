# Core tests: a zero-dependency harness (tests/harness.h).
file(GLOB FLO_TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/test_*.cpp)
# The calculating mascot is pure and needs no toolkit.
add_executable(flo-tests harness.cpp ${FLO_TEST_SOURCES} ${PROJECT_SOURCE_DIR}/src/ui/omi.cpp)
target_link_libraries(flo-tests PRIVATE flo-thumbgen flo-core)
target_compile_definitions(flo-tests PRIVATE FLO_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_dependencies(flo-tests flo-thumbnailer flo flo-plugin-phone)

# Every run gets a fresh private 0700 directory under the build tree with
# its own TMPDIR, HOME and XDG_* (never deleted); see run-isolated.sh.
# In parts, each in its own private environment: `ctest -j` runs them side by
# side.
foreach(part RANGE 1 4)
  add_test(NAME flo-core-tests-${part}
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run-isolated.sh ${CMAKE_BINARY_DIR}/test-runs
                   $<TARGET_FILE:flo-tests> ${part}/4)
  set_tests_properties(flo-core-tests-${part} PROPERTIES
    ENVIRONMENT "FLO_THUMBNAILER=$<TARGET_FILE:flo-thumbnailer>;FLO_BIN=$<TARGET_FILE:flo>;FLO_PHONE_PLUGIN=$<TARGET_FILE:flo-plugin-phone>"
    TIMEOUT 300)
endforeach()

# The Python plugins, against stand-ins and local servers. What a machine
# has no program for is skipped and said so.
find_program(FLO_PYTHON3 python3)
if(FLO_PYTHON3)
  add_test(NAME flo-plugin-catalog COMMAND ${FLO_PYTHON3} ${PROJECT_SOURCE_DIR}/tools/plugin-catalog.py --check)
  foreach(suite tools:plugins/test_tools.py cloud:plugins/cloud/test_cloud.py gdrive:plugins/gdrive/test_gdrive.py)
    string(REPLACE ":" ";" suite ${suite})
    list(GET suite 0 name)
    list(GET suite 1 script)
    add_test(NAME flo-plugins-${name}
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run-isolated.sh ${CMAKE_BINARY_DIR}/test-runs
                     ${FLO_PYTHON3} ${PROJECT_SOURCE_DIR}/${script})
    set_tests_properties(flo-plugins-${name} PROPERTIES
      ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1" SKIP_RETURN_CODE 77 TIMEOUT 300)
  endforeach()
endif()
