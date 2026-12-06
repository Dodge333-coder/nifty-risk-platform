# execution_api: the execution port that every execution adapter implements
# (TPLAT-023; component-boundaries.md section 2, execution-api; section 3,
# rules R3 and R4). Header only: it accepts domain::ExecutionRequest and
# returns domain::OrderEvent values. Depends only on domain_contracts
# (scripts/check_dependency_direction.py).
add_library(execution_api INTERFACE)
target_sources(execution_api
    INTERFACE
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/execution/execution_port.hpp
)
target_link_libraries(execution_api INTERFACE domain_contracts)
target_compile_features(execution_api INTERFACE cxx_std_20)
