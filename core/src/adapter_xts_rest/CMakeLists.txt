# adapter_xts_rest: the offline Symphony XTS v2 REST translation layer
# (TPLAT-061; ADR-0004 E1-E3, E5). Pure translation between the platform's
# types and HTTP request and response values, behind the abstract
# HttpTransportPort; every wire name and value is an UNCONFIRMED hypothesis
# citing its open question. No connection, no file or network I/O, no clock
# reads (the clock is injected), no threads, no assert. Endpoint paths, the
# base URI, and venue values are injected configuration (ADR-0004 E3). It may
# use domain_contracts only (no audit_api: it journals nothing, so no
# credential can reach a journal), links no network library (ADR-0004 E4),
# and only tests may depend on it (scripts/check_dependency_direction.py;
# xts_rest_translator_test scans).
add_library(adapter_xts_rest STATIC
    xts_rest_translator.cpp
)
target_sources(adapter_xts_rest
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/adapters/http_transport_port.hpp
            ${PROJECT_SOURCE_DIR}/include/trading_platform/adapters/xts_rest_translator.hpp
)
target_link_libraries(adapter_xts_rest
    PUBLIC
        domain_contracts
    PRIVATE
        tp_warnings
)
target_compile_features(adapter_xts_rest PUBLIC cxx_std_20)
