# adapter_xts_market_data: the offline Symphony XTS Market Data API binary-feed
# adapter (TPLAT-085; ADR-0004 E1-A2 and E2-A2, Addendum 2). It implements the
# market-data port over the binary attachments of Socket.IO events read from
# the abstract SocketIoTransportPort, with an in-tree raw DEFLATE inflater
# (Gate 0 ruling 1: no third-party dependency); every message code, size,
# offset, and encoding is an UNCONFIRMED hypothesis citing its open questions.
# No connection, no file or network I/O, no clock reads (the clock is
# injected), no threads, no assert. The instrument table, price encoding and
# divisors, event names, venue clock offset, and every limit are injected
# configuration (ADR-0004 E3; ADR-0005 H8). It may use domain_contracts,
# market_data_api, and audit_api (for SHA-256) only; it links no other adapter
# (it includes the transport port header, which is header only), links no
# network library (ADR-0004 E4), and only tests may depend on it
# (scripts/check_dependency_direction.py; xts_market_data_test scans).
add_library(adapter_xts_market_data STATIC
    raw_inflate.cpp
    xts_market_data_adapter.cpp
)
target_sources(adapter_xts_market_data
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/adapters/raw_inflate.hpp
            ${PROJECT_SOURCE_DIR}/include/trading_platform/adapters/xts_market_data_adapter.hpp
)
target_link_libraries(adapter_xts_market_data
    PUBLIC
        domain_contracts
        market_data_api
        audit_api
    PRIVATE
        tp_warnings
)
target_compile_features(adapter_xts_market_data PUBLIC cxx_std_20)
