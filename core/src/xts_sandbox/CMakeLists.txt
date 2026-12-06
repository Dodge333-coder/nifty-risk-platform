# xts_sandbox: the offline synthetic Symphony XTS v2 execution model (TPLAT-054;
# ADR-0003 D12-D14 and Addendum 1: Symphony XTS is the sole execution venue,
# DhanHQ v2 is market data only). It implements the execution port and the
# orchestration query port on top of the simulated matcher; every venue
# behaviour is an UNCONFIRMED fixture flag. Not a certified broker sandbox. No
# file or network I/O, no clock reads (the clock is injected), no randomness,
# no threads. It may use domain_contracts, execution_api, audit_api,
# adapter_sim_matcher, and orchestration only, links no network library, and
# only tests may depend on it (scripts/check_dependency_direction.py;
# xts_sandbox_test scans).
add_library(xts_sandbox STATIC
    synthetic_xts_v2.cpp
)
target_sources(xts_sandbox
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/sandbox/synthetic_xts_v2.hpp
)
target_link_libraries(xts_sandbox
    PUBLIC
        domain_contracts
        execution_api
        adapter_sim_matcher
        orchestration
    PRIVATE
        tp_warnings
)
target_compile_features(xts_sandbox PUBLIC cxx_std_20)
