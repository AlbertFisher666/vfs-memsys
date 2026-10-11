cmake_minimum_required(VERSION 3.20)

project(vfs
    VERSION 0.1.0
    DESCRIPTION "In-memory virtual file system"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# --- Library ---

add_library(vfs_lib STATIC
    src/vfs.cpp
)

# MemorySystem lives in a sibling project. It is included
# at compile time by vfs_memsys.hpp; no separate compilation
# is needed because it is header-only in practice.
target_include_directories(vfs_lib
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
           ${CMAKE_CURRENT_SOURCE_DIR}/../memory-system
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(vfs_lib PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow
    )
endif()

# --- Tests ---

option(VFS_BUILD_TESTS "Build the self-test executable" ON)

if(VFS_BUILD_TESTS)
    enable_testing()

    add_executable(vfs_test
        src/vfs_test.cpp
    )

    target_link_libraries(vfs_test PRIVATE vfs_lib)

    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(vfs_test PRIVATE
            -Wall -Wextra -Wpedantic -Wshadow
        )
    endif()

    add_test(NAME vfs_test COMMAND vfs_test)
endif()

# --- CLI tool ---

add_executable(mfs tools/mfs_main.cpp)
target_link_libraries(mfs PRIVATE vfs_lib)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(mfs PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow
    )
endif()