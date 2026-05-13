cmake_minimum_required(VERSION 3.20)
project(ftd LANGUAGES CXX
    DESCRIPTION "Firmware file-transfer demo (fservd + fget), C++20 rewrite")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ----------------------------------------------------------------------------
# Compile options
# ----------------------------------------------------------------------------
add_library(ftd_warnings INTERFACE)
target_compile_options(ftd_warnings INTERFACE
    -Wall -Wextra -Wpedantic -Werror
    -Wconversion -Wshadow -Wnon-virtual-dtor -Wold-style-cast
    -Wcast-align -Wunused -Woverloaded-virtual -Wdouble-promotion
)

option(FTD_SANITIZE "Enable AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
if(FTD_SANITIZE)
    message(STATUS "Sanitizers enabled (ASan + UBSan)")
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

find_package(Threads REQUIRED)
find_package(fmt REQUIRED)

# ----------------------------------------------------------------------------
# Common library
# ----------------------------------------------------------------------------
add_library(ftd_common STATIC
    src/common/crc32.cpp
    src/common/filename.cpp
    src/common/log_state.cpp
    src/common/protocol.cpp
    src/common/socket.cpp
)
target_include_directories(ftd_common PUBLIC include)
target_link_libraries(ftd_common PUBLIC Threads::Threads fmt::fmt)
target_link_libraries(ftd_common PRIVATE ftd_warnings)

# ----------------------------------------------------------------------------
# Executables
# ----------------------------------------------------------------------------
add_executable(fservd
    src/server/main.cpp
    src/server/server.cpp
    src/server/handler.cpp
)
target_link_libraries(fservd PRIVATE ftd_common ftd_warnings)

add_executable(fget
    src/client/main.cpp
    src/client/client.cpp
)
target_link_libraries(fget PRIVATE ftd_common ftd_warnings)

# ----------------------------------------------------------------------------
# Tests
# ----------------------------------------------------------------------------
option(FTD_BUILD_TESTS "Build unit and integration tests" ON)
if(FTD_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
