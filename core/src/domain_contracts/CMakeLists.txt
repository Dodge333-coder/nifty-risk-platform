# domain_contracts: header-only domain primitives and immutable contracts with
# no dependencies (component-boundaries.md section 2, rule 1; TPLAT-010).
# The header file set also puts include/ on consumers' include path.
add_library(domain_contracts INTERFACE)
target_sources(domain_contracts
    INTERFACE
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/version.hpp
            ${PROJECT_SOURCE_DIR}/include/trading_platform/domain/primitives.hpp
            ${PROJECT_SOURCE_DIR}/include/trading_platform/domain/contracts.hpp
            ${PROJECT_SOURCE_DIR}/include/trading_platform/domain/clock.hpp
            ${PROJECT_SOURCE_DIR}/include/trading_platform/domain/order_state_machine.hpp
            ${PROJECT_SOURCE_DIR}/include/trading_platform/domain/trading_state_machine.hpp
)
target_compile_features(domain_contracts INTERFACE cxx_std_20)
