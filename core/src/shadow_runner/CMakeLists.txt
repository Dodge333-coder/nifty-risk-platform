# shadow_runner: SHADOW-mode orchestration on recorded data (TPLAT-042;
# system-context.md section 3, SHADOW: intents computed, RMS evaluated, never
# sent). It wires the market-data port, an injected intent source, the real
# RiskEngine, the kill switch, the reconciliation engine, and the
# observability collector, and journals through the audit_api JournalWriter
# port. Pure: no I/O, no clock reads (the clock is injected), no randomness,
# no threads. It takes no execution port: its only port refuses and counts
# every call, so nothing can be sent (shadow_rehearsal_test). It depends on no
# adapter; nothing but tests may depend on it
# (scripts/check_dependency_direction.py). execution_api comes through
# kill_switch, which links it publicly.
add_library(shadow_runner STATIC
    shadow_runner.cpp
)
target_sources(shadow_runner
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/shadow/shadow_runner.hpp
)
target_link_libraries(shadow_runner
    PUBLIC
        domain_contracts
        market_data_api
        rms
        audit_api
        observability
        reconciliation
        kill_switch
    PRIVATE
        tp_warnings
)
target_compile_features(shadow_runner PUBLIC cxx_std_20)
