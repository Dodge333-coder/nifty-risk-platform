# adapter_xts_socketio: the offline Symphony XTS v2 Socket.IO translation
# layer (TPLAT-062; ADR-0004 E1-E3, E5, E6). Pure translation between the
# platform's types and decoded stream frames, behind the abstract
# SocketIoTransportPort; every wire name and value is an UNCONFIRMED
# hypothesis citing its open question. No connection, no file or network I/O,
# no clock reads (the clock is injected), no threads, no assert. The
# namespace, event names, and venue values are injected configuration
# (ADR-0004 E3). It may use domain_contracts only (no audit_api: it journals
# nothing, so no session token can reach a journal; no adapter_xts_rest: the
# shared shapes are duplicated, TPLAT-062 Gate 0 B3), links no network
# library (ADR-0004 E4), and only tests may depend on it
# (scripts/check_dependency_direction.py; xts_socketio_translator_test scans).
add_library(adapter_xts_socketio STATIC
    xts_socketio_translator.cpp
)
target_sources(adapter_xts_socketio
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/adapters/socketio_transport_port.hpp
            ${PROJECT_SOURCE_DIR}/include/trading_platform/adapters/xts_socketio_translator.hpp
)
target_link_libraries(adapter_xts_socketio
    PUBLIC
        domain_contracts
    PRIVATE
        tp_warnings
)
target_compile_features(adapter_xts_socketio PUBLIC cxx_std_20)
