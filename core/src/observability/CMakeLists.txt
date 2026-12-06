# observability: read-only metrics, alerts, and a deterministic text snapshot
# (TPLAT-041; system-context.md section 2, observability plane). Pure: no I/O,
# no clock reads (event timestamps only), no randomness, no threads. It reads
# typed domain values and journal records through the audit_api JournalReader
# port and reports alerts to an injected AlertSink; it never writes the
# journal. Depends only on domain_contracts and audit_api; it never links rms,
# execution_api, or kill_switch, so it has no write path to the control plane
# (scripts/check_dependency_direction.py; observability_test scan).
add_library(observability STATIC
    observability.cpp
)
target_sources(observability
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/observability/observability.hpp
)
target_link_libraries(observability
    PUBLIC
        domain_contracts
        audit_api
    PRIVATE
        tp_warnings
)
target_compile_features(observability PUBLIC cxx_std_20)
