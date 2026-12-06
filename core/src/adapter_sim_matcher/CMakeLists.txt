# adapter_sim_matcher: scripted simulated matcher implementing the execution
# port for PAPER and REPLAY (TPLAT-023; system-context.md section 3). No file
# or network I/O, no clock reads (the clock is injected), and no randomness.
# It uses the audit_api SHA-256 for its event digest. As an adapter_* target,
# only orchestration and tests may depend on it
# (scripts/check_dependency_direction.py).
add_library(adapter_sim_matcher STATIC
    simulated_matcher.cpp
)
target_sources(adapter_sim_matcher
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/adapters/simulated_matcher.hpp
)
target_link_libraries(adapter_sim_matcher
    PUBLIC
        domain_contracts
        execution_api
        audit_api
    PRIVATE
        tp_warnings
)
target_compile_features(adapter_sim_matcher PUBLIC cxx_std_20)
