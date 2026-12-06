cmake_minimum_required(VERSION 3.25)

# Out-of-tree live transport harness (LIVE-TR-001; ADR-0005 H1-H11 and
# docs/architecture/live-transport-harness-spec.md of the core).
#
# Consumes only the public headers of the core in the sibling ../core
# directory (TPLAT_CORE_EXPORT, set by the preset). Nothing here
# names, includes, links, or writes to the core repository itself. The only
# network library is winhttp, linked by the harness library target alone
# (spec section 2). No third-party dependency and no package manager.

project(trading_platform_live_transport LANGUAGES CXX)

if(NOT MSVC)
    message(FATAL_ERROR "The harness is built with MSVC only (spec section 2).")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(TPLAT_CORE_EXPORT "" CACHE PATH "Core directory (read-only, ../core); set by the preset")
set(TPLAT_CORE_PORT_HEADER
    "${TPLAT_CORE_EXPORT}/include/trading_platform/adapters/http_transport_port.hpp")
if(TPLAT_CORE_EXPORT STREQUAL "" OR NOT EXISTS "${TPLAT_CORE_PORT_HEADER}")
    message(FATAL_ERROR "TPLAT_CORE_EXPORT must point at the core directory (../core).")
endif()

add_compile_options(/W4 /WX /permissive- /utf-8 /EHsc)
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX)

add_library(live_transport STATIC
    src/atm_selection.cpp
    src/backoff.cpp
    src/canary_drill.cpp
    src/credential.cpp
    src/crash_policy.cpp
    src/endpoint.cpp
    src/handshake_drill.cpp
    src/instrument_mapper.cpp
    src/iron_condor.cpp
    src/redaction.cpp
    src/risk_dashboard.cpp
    src/strategy_drill.cpp
    src/transport_config.cpp
    src/win_dhan_feed_transport.cpp
    src/win_http_rest_transport.cpp
    src/win_websocket_io_transport.cpp
    src/xts_md_feed.cpp
)
target_include_directories(live_transport
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${TPLAT_CORE_EXPORT}/include"
)
# The only network library in this build (ADR-0005 H2; spec section 4 step 4).
target_link_libraries(live_transport PRIVATE winhttp)

# Off-hours handshake drill (LIVE-TR-002). Links the harness library only; it
# never links a network library itself (verify_transport.ps1 step 4).
add_executable(live_handshake_drill tools/live_handshake_drill.cpp)
target_link_libraries(live_handshake_drill PRIVATE live_transport)

# 1-lot options canary drill (LIVE-TR-004). Same rule: the harness library
# only; no core library and no network library of its own.
add_executable(live_canary_drill tools/live_canary_drill.cpp)
target_link_libraries(live_canary_drill PRIVATE live_transport)

# 1-lot short option strategy drill (LIVE-TR-005; core TPLAT-082). Same rule:
# the harness library only.
add_executable(live_strategy_drill tools/live_strategy_drill.cpp)
target_link_libraries(live_strategy_drill PRIVATE live_transport)

# Read-only positions and risk surveillance dashboard (LIVE-TR-007). Same
# rule: the harness library only.
add_executable(live_risk_dashboard tools/live_risk_dashboard.cpp src/xts_gateway.cpp src/xts_gateway_pipe.cpp)
target_link_libraries(live_risk_dashboard PRIVATE live_transport advapi32)

# Offline rendering of the same dashboard for a synthetic NIFTY option book
# (docs/images/risk-dashboard.png at the repository root). No transport, no
# credential, no file or network input: it writes one HTML page and prints the
# console frame. Same rule: the harness library only.
add_executable(demo_risk_dashboard tools/demo_risk_dashboard.cpp)
target_link_libraries(demo_risk_dashboard PRIVATE live_transport)

# Read-only XTS market-data feed session (LIVE-TR-008). Same rule: the
# harness library only. Running it is the TPLAT-088 run gate.
add_executable(live_xts_md_feed tools/live_xts_md_feed.cpp)
target_link_libraries(live_xts_md_feed PRIVATE live_transport)

# 5-lot ATM iron condor / iron fly (LIVE-TR-009; core TPLAT-089). Same rule:
# the harness library only.
add_executable(live_iron_condor tools/live_iron_condor.cpp src/xts_gateway.cpp src/xts_gateway_pipe.cpp)
target_link_libraries(live_iron_condor PRIVATE live_transport advapi32)

# Strategy 2/3 (trending iron fly). Its logic is compiled into this binary and
# its test only, not the library, so Strategy 1's binary is never relinked by it.
add_executable(live_trending_fly tools/live_trending_fly.cpp src/trending_fly.cpp src/xts_gateway.cpp src/xts_gateway_pipe.cpp)
target_link_libraries(live_trending_fly PRIVATE live_transport advapi32)

# Strategy 4/5 (single-sided vol capture); same isolation as Strategy 2/3.
add_executable(live_vol_capture tools/live_vol_capture.cpp src/vol_capture.cpp src/xts_gateway.cpp src/xts_gateway_pipe.cpp)
target_link_libraries(live_vol_capture PRIVATE live_transport advapi32)

# XTS session gateway (design approved 2026-10-07): the only process that logs
# in; strategies reach it over a local named pipe. Same isolation as above.
add_executable(live_xts_gateway tools/live_xts_gateway.cpp src/xts_gateway.cpp src/xts_gateway_pipe.cpp)
target_link_libraries(live_xts_gateway PRIVATE live_transport advapi32)

# Gateway test probe (2026-10-07): 1-lot long OTM option, exits on the kill switch.
add_executable(live_gateway_probe tools/live_gateway_probe.cpp src/long_probe.cpp src/xts_gateway.cpp src/xts_gateway_pipe.cpp)
target_link_libraries(live_gateway_probe PRIVATE live_transport advapi32)

# V6 ITM scalp executor (LIVE-TR-020). Its own library so that the resident V6
# process and the standalone tool link the same code; no other binary links it.
add_library(live_itm_scalp_core STATIC src/itm_scalp.cpp)
target_link_libraries(live_itm_scalp_core PUBLIC live_transport)
add_executable(live_itm_scalp tools/live_itm_scalp.cpp src/xts_gateway.cpp src/xts_gateway_pipe.cpp)
target_link_libraries(live_itm_scalp PRIVATE live_itm_scalp_core advapi32)

# V6 resident process (LIVE-TR-020): own Dhan feed -> signal engine -> ITM
# scalp executor -> session gateway pipe, one loop for the day.
add_library(live_v6_core STATIC src/v6_signal.cpp src/v6_live.cpp)
target_link_libraries(live_v6_core PUBLIC live_itm_scalp_core)
add_executable(live_v6 tools/live_v6.cpp src/xts_gateway.cpp src/xts_gateway_pipe.cpp)
target_link_libraries(live_v6 PRIVATE live_v6_core advapi32 winmm)

enable_testing()
add_subdirectory(tests)
