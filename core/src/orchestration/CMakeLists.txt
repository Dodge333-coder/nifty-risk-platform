# orchestration: the production event-handling path (TPLAT-053; ADR-0003
# D1-D8). It owns the order state machines, sends RMS-issued requests through
# the kill-switch send gate, applies execution events on arrival with fill
# de-duplication, the configured send/cancel/query timeouts, and authoritative
# query resolution, and journals every received event and transition. Pure:
# no I/O, no clock reads (the clock is injected), no randomness, no threads.
# Depends only on domain_contracts, execution_api, audit_api, and kill_switch;
# never rms, an adapter, or strategy (scripts/check_dependency_direction.py;
# orchestration_test scan).
add_library(orchestration STATIC
    orchestration.cpp
)
target_sources(orchestration
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/orchestration/orchestration.hpp
)
target_link_libraries(orchestration
    PUBLIC
        domain_contracts
        execution_api
        audit_api
        kill_switch
    PRIVATE
        tp_warnings
)
target_compile_features(orchestration PUBLIC cxx_std_20)
