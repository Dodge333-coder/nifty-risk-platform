# platform_runner: the offline composition root and operator console
# (TPLAT-064; ADR-0004 E2 and E2-A1; Gate 0 rulings C1-C7). PlatformRunner
# wires the risk config loader and RiskEngine, the kill switch (the only send
# path), the production orchestration engine with the synthetic XTS v2
# sandbox (PAPER) or a refusing port (SHADOW), the injected market-data port,
# reconciliation, and observability, and checks the two XTS translation
# layers with one offline round trip each at SELF_TEST.
# kill_switch::OperatorConsole is the operator-control plane (the only code
# that creates an OperatorAuthority), and ConsoleSession drives both from text
# commands. Pure: no I/O, no clock reads (the clock is injected), no
# randomness, no threads, no assert; it links no network library and no file
# or market-data adapter (sources, transports, and the journal are injected).
# Only the trading_platform_runner executable and tests may depend on it
# (scripts/check_dependency_direction.py).
add_library(platform_runner STATIC
    platform_runner.cpp
    operator_console.cpp
)
target_sources(platform_runner
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/runner/platform_runner.hpp
            ${PROJECT_SOURCE_DIR}/include/trading_platform/runner/operator_console.hpp
)
target_link_libraries(platform_runner
    PUBLIC
        domain_contracts
        audit_api
        rms
        kill_switch
        orchestration
        execution_api
        market_data_api
        reconciliation
        observability
        xts_sandbox
        adapter_sim_matcher
        adapter_xts_rest
        adapter_xts_socketio
    PRIVATE
        tp_warnings
)
target_compile_features(platform_runner PUBLIC cxx_std_20)

# trading_platform_runner: the console binary (main.cpp), the only file of the
# composition root that reads or writes anything: the risk config and approval
# files, the script, standard input and output, and the journal file. Time
# comes only from a ManualClock moved by the script's `advance` command; the
# XTS round trips use in-process loopback transports; market data comes from
# the recorded-data adapter fed by `tick` commands. No network library.
add_executable(trading_platform_runner
    main.cpp
)
target_link_libraries(trading_platform_runner
    PRIVATE
        platform_runner
        adapter_recorded_market_data
        adapter_file_journal
        adapter_xts_rest
        adapter_xts_socketio
        rms
        audit_api
        domain_contracts
        tp_warnings
)
