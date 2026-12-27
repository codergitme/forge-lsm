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
    src/util/arena.cpp
    src/util/bloom.cpp
    src/util/cache.cpp
    src/util/coding.cpp
    src/util/crc32c.cpp
    src/util/env.cpp
    src/util/filename.cpp
    src/util/hash.cpp
    src/util/internal_key.cpp
    src/util/iterator.cpp
    src/util/status.cpp
    src/util/write_batch.cpp
)

set(FORGE_WAL_SOURCES
    src/wal/log_reader.cpp
    src/wal/log_writer.cpp
)

set(FORGE_MEMTABLE_SOURCES
    src/memtable/memtable.cpp
)

set(FORGE_SSTABLE_SOURCES
    src/sstable/block.cpp
    src/sstable/block_builder.cpp
    src/sstable/filter_block.cpp
    src/sstable/format.cpp
    src/sstable/merger.cpp
    src/sstable/table.cpp
    src/sstable/table_builder.cpp
    src/sstable/table_cache.cpp
    src/sstable/two_level_iterator.cpp
)

set(FORGE_ENGINE_SOURCES
    src/engine/builder.cpp
    src/engine/db_impl.cpp
    src/engine/db_iter.cpp
    src/engine/version_edit.cpp
    src/engine/version_set.cpp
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
