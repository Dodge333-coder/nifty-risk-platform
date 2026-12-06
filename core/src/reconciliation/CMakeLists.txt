# reconciliation: compares internal orders and positions with an external
# (venue) view and produces ReconciliationResult, the trading state machine
# input, and the order resolutions (TPLAT-033; component-boundaries.md
# section 1; trading-state-machine.md RECONCILING). Pure: no I/O, no clock
# reads (the clock is injected), and no randomness. It uses the audit_api
# SHA-256 for its result digest. Depends only on domain_contracts and
# audit_api; no adapter or strategy may depend on it
# (scripts/check_dependency_direction.py).
add_library(reconciliation STATIC
    reconciliation_engine.cpp
)
target_sources(reconciliation
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/reconciliation/reconciliation_engine.hpp
)
target_link_libraries(reconciliation
    PUBLIC
        domain_contracts
        audit_api
    PRIVATE
        tp_warnings
)
target_compile_features(reconciliation PUBLIC cxx_std_20)
