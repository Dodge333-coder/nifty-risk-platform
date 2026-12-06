# rms: pre-trade risk engine, risk config and its loader (TPLAT-021), and the only
# ExecutionRequestIssuer (TPLAT-020; rms-invariants.md; component-boundaries.md
# sections 2-4). It journals every decision through the audit_api
# JournalWriter port before it releases an ExecutionRequest (INV-14). No I/O
# and no clock reads; the clock and the journal are injected. Depends only on
# domain_contracts and audit_api (scripts/check_dependency_direction.py).
add_library(rms STATIC
    config_loader.cpp
    risk_engine.cpp
)
target_sources(rms
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/rms/config_loader.hpp
            ${PROJECT_SOURCE_DIR}/include/trading_platform/rms/issuer.hpp
            ${PROJECT_SOURCE_DIR}/include/trading_platform/rms/risk_config.hpp
            ${PROJECT_SOURCE_DIR}/include/trading_platform/rms/risk_engine.hpp
)
target_link_libraries(rms
    PUBLIC
        domain_contracts
        audit_api
    PRIVATE
        tp_warnings
)
target_compile_features(rms PUBLIC cxx_std_20)
