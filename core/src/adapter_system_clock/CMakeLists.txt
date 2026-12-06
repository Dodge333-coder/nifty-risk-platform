# adapter_system_clock: production wall-clock adapter implementing the domain
# Clock port (TPLAT-011). It reads the operating-system clock, so it is kept
# out of domain_contracts (component-boundaries.md section 2, rule 1; section
# 4). As an adapter_* target, only orchestration and tests may depend on it
# (scripts/check_dependency_direction.py); it is never injected into replay.
add_library(adapter_system_clock INTERFACE)
target_sources(adapter_system_clock
    INTERFACE
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/adapters/system_clock.hpp
)
target_link_libraries(adapter_system_clock INTERFACE domain_contracts)
target_compile_features(adapter_system_clock INTERFACE cxx_std_20)
