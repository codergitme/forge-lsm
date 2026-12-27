function(forge_add_test target_name source_file)
    add_executable(${target_name} ${source_file})
    target_link_libraries(${target_name} PRIVATE forge_lsm)
    target_include_directories(${target_name} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${PROJECT_SOURCE_DIR}/src
    )
    target_compile_options(${target_name} PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall -Wextra -Wpedantic>
    )
    target_compile_features(${target_name} PRIVATE cxx_std_20)
    add_test(NAME ${target_name} COMMAND ${target_name})
endfunction()

forge_add_test(util_test util_test.cpp)
forge_add_test(wal_mem_test wal_mem_test.cpp)
forge_add_test(sstable_test sstable_test.cpp)
forge_add_test(db_test db_test.cpp)
