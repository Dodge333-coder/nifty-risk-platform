# adapter_dhan_market_data: the offline DhanHQ v2 market-data feed adapter
# (TPLAT-063; ADR-0003 Addendum 1: DhanHQ v2 is market data only; ADR-0004
# E1-E4 as extended by ADR-0004 Addendum 1). It implements the market-data
# port over binary feed packets read from the abstract DhanFeedTransportPort;
# every packet code, size, and offset is an UNCONFIRMED hypothesis citing its
# open questions. No connection, no file or network I/O, no clock reads (the
# clock is injected), no threads, no assert. The instrument table and every
# limit are injected configuration (ADR-0004 E3). It may use domain_contracts,
# market_data_api, and audit_api (for SHA-256) only; it links neither XTS
# adapter nor any other adapter, links no network library (ADR-0004 E4), and
# only tests may depend on it (scripts/check_dependency_direction.py;
# dhan_market_data_test scans).
add_library(adapter_dhan_market_data STATIC
    dhan_market_data_adapter.cpp
)
target_sources(adapter_dhan_market_data
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/adapters/dhan_feed_transport_port.hpp
            ${PROJECT_SOURCE_DIR}/include/trading_platform/adapters/dhan_market_data_adapter.hpp
)
target_link_libraries(adapter_dhan_market_data
    PUBLIC
        domain_contracts
        market_data_api
        audit_api
    PRIVATE
        tp_warnings
)
target_compile_features(adapter_dhan_market_data PUBLIC cxx_std_20)
