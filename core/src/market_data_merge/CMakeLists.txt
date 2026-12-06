# market_data_merge: the dual-feed market-data merge (TPLAT-086; ADR-0004
# Addendum 2, A2-3). It implements the market-data port over the reports of
# two feed sources (DhanHQ primary, XTS secondary) given through
# market_data::MarketEventSink: first arrival per instrument and event type, a
# late value never reverts the book, failover behind an injected switch, and
# per-feed coverage and lead statistics. It is not an adapter: it reads no
# wire and knows no venue. No file or network I/O, no clock reads (the clock
# is injected), no threads, no assert. It may use domain_contracts,
# market_data_api, and audit_api (for SHA-256) only; it links no adapter and
# no network library, and only tests may depend on it until a composition
# root wires it (scripts/check_dependency_direction.py; dual_feed_market_data_test
# scans).
add_library(market_data_merge STATIC
    dual_feed_market_data.cpp
)
target_sources(market_data_merge
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/market_data_merge/dual_feed_market_data.hpp
)
target_link_libraries(market_data_merge
    PUBLIC
        domain_contracts
        market_data_api
        audit_api
    PRIVATE
        tp_warnings
)
target_compile_features(market_data_merge PUBLIC cxx_std_20)
