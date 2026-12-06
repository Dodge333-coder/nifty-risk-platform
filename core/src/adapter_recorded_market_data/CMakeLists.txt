# adapter_recorded_market_data: recorded synthetic market-data source
# implementing the market-data port for tests, PAPER, and REPLAY (TPLAT-032).
# No file or network I/O (the caller supplies the recording), no clock reads
# (the clock is injected), and no randomness. It uses the audit_api SHA-256
# for its digest. As an adapter_* target, only orchestration and tests may
# depend on it (scripts/check_dependency_direction.py).
add_library(adapter_recorded_market_data STATIC
    recorded_market_data.cpp
)
target_sources(adapter_recorded_market_data
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/adapters/recorded_market_data.hpp
)
target_link_libraries(adapter_recorded_market_data
    PUBLIC
        domain_contracts
        market_data_api
        audit_api
    PRIVATE
        tp_warnings
)
target_compile_features(adapter_recorded_market_data PUBLIC cxx_std_20)
