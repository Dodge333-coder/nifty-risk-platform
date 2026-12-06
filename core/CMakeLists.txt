cmake_minimum_required(VERSION 3.25...4.4)

# Out-of-source builds only (ADR-0002 decision 2; build-and-reproducibility.md
# section 3.1). Checked before project() so no compiler detection runs in-tree.
function(tp_require_out_of_source_build)
    file(REAL_PATH "${CMAKE_SOURCE_DIR}" source_dir)
    file(REAL_PATH "${CMAKE_BINARY_DIR}" binary_dir)
    if(CMAKE_HOST_WIN32)
        string(TOLOWER "${source_dir}" source_dir)
        string(TOLOWER "${binary_dir}" binary_dir)
    endif()

    if(source_dir STREQUAL binary_dir)
        message(FATAL_ERROR
            "In-source builds are forbidden. Use a preset, for example:\n"
            "  cmake --preset windows-msvc-debug\n"
            "Remove any CMakeCache.txt and CMakeFiles/ created in the source tree.")
    endif()

    # A binary dir inside the source tree must be under the git-ignored
    # build/ or out/ directories.
    cmake_path(IS_PREFIX source_dir "${binary_dir}" NORMALIZE binary_in_source)
    if(binary_in_source)
        set(build_root "${source_dir}/build")
        set(out_root "${source_dir}/out")
        cmake_path(IS_PREFIX build_root "${binary_dir}" NORMALIZE under_build)
        cmake_path(IS_PREFIX out_root "${binary_dir}" NORMALIZE under_out)
        if(NOT under_build AND NOT under_out)
            message(FATAL_ERROR
                "Binary directory '${CMAKE_BINARY_DIR}' is inside the source tree but "
                "not under build/ or out/.")
        endif()
    endif()
endfunction()
tp_require_out_of_source_build()

project(TradingPlatform LANGUAGES CXX)

# ISO C++20 baseline, ratified in ADR-0002 (TPLAT-BR-003).
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Warnings-as-errors profile (build-and-reproducibility.md section 5.1), applied
# per target by linking tp_warnings PRIVATE. Only the MSVC profile is defined
# and verified in TPLAT-004; other compilers fail closed rather than build
# without the required warnings.
add_library(tp_warnings INTERFACE)
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(tp_warnings INTERFACE
        /W4
        /WX
        /permissive-
        /w14242
        /w14254
        /w14263
        /w14265
        /w14287
        /we4289
        /w14296
        /w14311
        /w14545
        /w14546
        /w14547
        /w14549
        /w14555
        /w14619
        /w14640
        /w14826
        /w14905
        /w14906
        /w14928
    )
else()
    message(FATAL_ERROR
        "No warnings-as-errors profile is defined for compiler "
        "'${CMAKE_CXX_COMPILER_ID}'. Only MSVC is supported in TPLAT-004.")
endif()

add_subdirectory(src/domain_contracts)
add_subdirectory(src/adapter_system_clock)
add_subdirectory(src/audit_api)
add_subdirectory(src/adapter_file_journal)
add_subdirectory(src/rms)
add_subdirectory(src/replay)
add_subdirectory(src/execution_api)
add_subdirectory(src/adapter_sim_matcher)
add_subdirectory(src/market_data_api)
add_subdirectory(src/adapter_recorded_market_data)
add_subdirectory(src/reconciliation)
add_subdirectory(src/kill_switch)
add_subdirectory(src/observability)
add_subdirectory(src/shadow_runner)
add_subdirectory(src/orchestration)
add_subdirectory(src/xts_sandbox)
add_subdirectory(src/adapter_xts_rest)
add_subdirectory(src/adapter_xts_socketio)
add_subdirectory(src/adapter_dhan_market_data)
add_subdirectory(src/adapter_xts_market_data)
add_subdirectory(src/market_data_merge)
add_subdirectory(src/platform_runner)

enable_testing()
add_subdirectory(tests)
