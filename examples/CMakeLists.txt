set(FORGE_EXAMPLES
    example_basic_kv:basic_kv.cpp
    example_mvcc_snapshots:mvcc_snapshots.cpp
    example_crash_recovery:crash_recovery.cpp
    example_mini_timeseries:mini_timeseries.cpp
)

foreach(entry ${FORGE_EXAMPLES})
    string(REPLACE ":" ";" pair ${entry})
    list(GET pair 0 target_name)
    list(GET pair 1 source_file)

    add_executable(${target_name} ${source_file})
    target_link_libraries(${target_name} PRIVATE forge_lsm)
    target_compile_options(${target_name}
        PRIVATE
            $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall -Wextra -Wpedantic>
    )
    target_compile_features(${target_name} PRIVATE cxx_std_20)
endforeach()
