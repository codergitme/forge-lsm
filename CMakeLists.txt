cmake_minimum_required(VERSION 3.16)
project(forge_lsm VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(FORGE_BUILD_TESTS "Build forge-lsm unit and integration tests" ON)
option(FORGE_BUILD_CLI "Build forge-lsm CLI tool" ON)
option(FORGE_BUILD_EXAMPLES "Build forge-lsm examples" ON)

find_package(Threads REQUIRED)

# -----------------------------------------------------------------------------
# Module source lists
# Downstream modules should append their .cpp files to the corresponding list.
# -----------------------------------------------------------------------------
set(FORGE_UTIL_SOURCES
    # Populated by core-arch in src/util/
)

set(FORGE_WAL_SOURCES
    # Add src/wal/*.cpp here
)

set(FORGE_MEMTABLE_SOURCES
    # Add src/memtable/*.cpp here
)

set(FORGE_SSTABLE_SOURCES
    # Add src/sstable/*.cpp here
)

set(FORGE_ENGINE_SOURCES
    # Add src/engine/*.cpp here
)

set(FORGE_ALL_SOURCES
    ${FORGE_UTIL_SOURCES}
    ${FORGE_WAL_SOURCES}
    ${FORGE_MEMTABLE_SOURCES}
    ${FORGE_SSTABLE_SOURCES}
    ${FORGE_ENGINE_SOURCES}
)

# -----------------------------------------------------------------------------
# Core static library: forge_lsm
# -----------------------------------------------------------------------------
if(FORGE_ALL_SOURCES)
    add_library(forge_lsm STATIC ${FORGE_ALL_SOURCES})
    target_include_directories(forge_lsm
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(forge_lsm PUBLIC Threads::Threads)
    target_compile_options(forge_lsm PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall -Wextra -Wpedantic>
    )
    target_compile_features(forge_lsm PUBLIC cxx_std_20)
endif()

# -----------------------------------------------------------------------------
# Optional subdirectories / downstream targets
# -----------------------------------------------------------------------------
if(FORGE_BUILD_CLI AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/CMakeLists.txt")
    add_subdirectory(src/cli)
endif()

if(FORGE_BUILD_EXAMPLES AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples/CMakeLists.txt")
    add_subdirectory(examples)
endif()

if(FORGE_BUILD_TESTS)
    enable_testing()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
        add_subdirectory(tests)
    endif()
endif()
