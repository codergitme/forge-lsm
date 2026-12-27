add_executable(forge_cli
    main.cpp
)

target_link_libraries(forge_cli
    PRIVATE
        forge_lsm
)

target_compile_options(forge_cli
    PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall -Wextra -Wpedantic>
)

target_compile_features(forge_cli PRIVATE cxx_std_20)
