include(FetchContent)
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.14.0
)
# Avoid GoogleTest forcing its own runtime selection on us.
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

include(GoogleTest)

add_executable(ftd_unit_tests
    unit/test_crc32.cpp
    unit/test_byte_io.cpp
    unit/test_filename.cpp
    unit/test_protocol.cpp
)
target_link_libraries(ftd_unit_tests PRIVATE ftd_common GTest::gtest_main)
# GoogleTest emits some warnings we don't want to inherit as -Werror.
target_compile_options(ftd_unit_tests PRIVATE -Wall -Wextra)
gtest_discover_tests(ftd_unit_tests)

# Python integration suite: invokes the compiled binaries via env vars.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(
        NAME integration
        COMMAND ${Python3_EXECUTABLE} -u
                ${CMAKE_CURRENT_SOURCE_DIR}/integration/test_integration.py
    )
    set_tests_properties(integration PROPERTIES
        ENVIRONMENT "FSERVD_BIN=$<TARGET_FILE:fservd>;FGET_BIN=$<TARGET_FILE:fget>"
        TIMEOUT 120
    )
else()
    message(WARNING "Python3 not found; integration tests will not be registered.")
endif()
