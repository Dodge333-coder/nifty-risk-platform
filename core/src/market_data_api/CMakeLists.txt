# market_data_api: the market-data port that every market-data source
# implements (TPLAT-032; component-boundaries.md section 2, market-data;
# section 4). Header only: it accepts domain::MarketEvent and returns
# domain::MarketState snapshots. Depends only on domain_contracts
# (scripts/check_dependency_direction.py).
add_library(market_data_api INTERFACE)
target_sources(market_data_api
    INTERFACE
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/market_data/market_data_port.hpp
)
target_link_libraries(market_data_api INTERFACE domain_contracts)
target_compile_features(market_data_api INTERFACE cxx_std_20)
