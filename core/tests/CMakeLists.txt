add_executable(smoke_test test_smoke.cpp)
target_link_libraries(smoke_test
    PRIVATE
        domain_contracts
        tp_warnings
)
add_test(NAME smoke_test COMMAND smoke_test)

# Domain primitives and contracts (TPLAT-010). The docs directory is passed at
# run time so enum names can be checked against the documented tables without
# embedding a source path in the binary.
add_executable(domain_contracts_test test_domain_contracts.cpp)
target_link_libraries(domain_contracts_test
    PRIVATE
        domain_contracts
        tp_warnings
)
add_test(NAME domain_contracts_test
    COMMAND domain_contracts_test "${PROJECT_SOURCE_DIR}/docs"
)

# Clock port, ManualClock, time-reliability monitor, and the wall-clock adapter
# (TPLAT-011). The include directory is passed at run time so the domain
# headers can be scanned for ambient time calls.
add_executable(clock_test test_clock.cpp)
target_link_libraries(clock_test
    PRIVATE
        domain_contracts
        adapter_system_clock
        tp_warnings
)
add_test(NAME clock_test
    COMMAND clock_test "${PROJECT_SOURCE_DIR}/include"
)

# Order state machine (TPLAT-012). The docs directory is passed at run time so
# the states and the transition table can be checked against
# order-state-machine.md.
add_executable(order_state_machine_test test_order_state_machine.cpp)
target_link_libraries(order_state_machine_test
    PRIVATE
        domain_contracts
        tp_warnings
)
add_test(NAME order_state_machine_test
    COMMAND order_state_machine_test "${PROJECT_SOURCE_DIR}/docs"
)

# Global trading state machine (TPLAT-013). The docs directory is passed at
# run time so the states, the transition table, and the fail-closed triggers
# can be checked against trading-state-machine.md.
add_executable(trading_state_machine_test test_trading_state_machine.cpp)
target_link_libraries(trading_state_machine_test
    PRIVATE
        domain_contracts
        tp_warnings
)
add_test(NAME trading_state_machine_test
    COMMAND trading_state_machine_test "${PROJECT_SOURCE_DIR}/docs"
)

# Audit journal, SHA-256, and the file journal adapter (TPLAT-014). The
# repository root is passed so the audit_api sources can be scanned for I/O and
# ambient time; the test writes journal files only in its own subdirectory of
# the given build directory.
add_executable(audit_journal_test test_audit_journal.cpp)
target_link_libraries(audit_journal_test
    PRIVATE
        audit_api
        adapter_file_journal
        domain_contracts
        tp_warnings
)
add_test(NAME audit_journal_test
    COMMAND audit_journal_test "${PROJECT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}"
)

# RMS core (TPLAT-020). The repository root is passed so the rejection codes
# can be checked against rejection-taxonomy.md and the rms sources scanned for
# I/O, ambient time, forbidden includes, and ExecutionRequestIssuer
# definitions. The test writes no files.
add_executable(rms_test test_rms.cpp)
target_link_libraries(rms_test
    PRIVATE
        rms
        audit_api
        domain_contracts
        tp_warnings
)
add_test(NAME rms_test
    COMMAND rms_test "${PROJECT_SOURCE_DIR}"
)

# Risk-config loader and validator (TPLAT-021). The repository root is passed
# so risk-limit-schema.md can be checked and the rms and audit_api sources
# scanned for I/O and ambient time. The test writes no files.
add_executable(config_loader_test test_config_loader.cpp)
target_link_libraries(config_loader_test
    PRIVATE
        rms
        audit_api
        domain_contracts
        tp_warnings
)
add_test(NAME config_loader_test
    COMMAND config_loader_test "${PROJECT_SOURCE_DIR}"
)

# Deterministic replay engine (TPLAT-022). The repository root is passed so the
# replay sources can be scanned for I/O, ambient time, and randomness. Journals
# and configs are synthetic and built in memory; the test writes no files.
add_executable(replay_test test_replay.cpp)
target_link_libraries(replay_test
    PRIVATE
        replay
        rms
        audit_api
        domain_contracts
        tp_warnings
)
add_test(NAME replay_test
    COMMAND replay_test "${PROJECT_SOURCE_DIR}"
)

# Execution port and simulated matcher (TPLAT-023). The repository root is
# passed so the port and matcher sources can be scanned for file and network
# I/O, ambient time, randomness, and request issuance. Requests and scripts are
# synthetic and built in memory; the test writes no files.
add_executable(sim_matcher_test test_simulated_matcher.cpp)
target_link_libraries(sim_matcher_test
    PRIVATE
        adapter_sim_matcher
        execution_api
        audit_api
        domain_contracts
        tp_warnings
)
add_test(NAME sim_matcher_test
    COMMAND sim_matcher_test "${PROJECT_SOURCE_DIR}"
)

# RMS property and fuzz tests (TPLAT-024). The repository root is passed so the
# risk documents can be read and the rms sources scanned. Inputs and configs are
# generated in memory from a fixed master seed; the test writes no files. An
# optional second argument reruns a single case seed printed by a failure.
add_executable(rms_property_test test_rms_properties.cpp)
target_link_libraries(rms_property_test
    PRIVATE
        rms
        audit_api
        domain_contracts
        tp_warnings
)
add_test(NAME rms_property_test
    COMMAND rms_property_test "${PROJECT_SOURCE_DIR}"
)

# Market-data port and recorded synthetic source (TPLAT-032). The repository
# root is passed so the port and source files can be scanned for ambient time,
# file and network I/O, randomness, and request issuance. Recordings are
# synthetic fixtures embedded in the test; the test writes no files.
add_executable(market_data_test test_market_data.cpp)
target_link_libraries(market_data_test
    PRIVATE
        adapter_recorded_market_data
        market_data_api
        audit_api
        domain_contracts
        tp_warnings
)
add_test(NAME market_data_test
    COMMAND market_data_test "${PROJECT_SOURCE_DIR}"
)

# Reconciliation engine, simulated venue timeout and disconnect, and INV-15
# (TPLAT-033). The repository root is passed so the reconciliation sources can
# be scanned for ambient time, file and network I/O, randomness, and request
# issuance. The simulated matcher, the order and trading state machines, and
# the real RiskEngine run on synthetic data in memory; the test writes no files.
add_executable(reconciliation_test test_reconciliation.cpp)
target_link_libraries(reconciliation_test
    PRIVATE
        reconciliation
        adapter_sim_matcher
        execution_api
        rms
        audit_api
        domain_contracts
        tp_warnings
)
add_test(NAME reconciliation_test
    COMMAND reconciliation_test "${PROJECT_SOURCE_DIR}"
)

# Kill switch (TPLAT-040): activation from every source and trading state, the
# PAPER/SHADOW cancel policy, the human-only reset and two-step recovery,
# INV-13 as a property, and every kill-switch-and-recovery.md section 2
# scenario with the real RMS, simulated matcher, state machines, and
# reconciliation engine. The repository root is passed so the runbook's
# scenario table can be read and the sources scanned. Everything else is
# synthetic and built in memory; the test writes no files.
add_executable(kill_switch_test test_kill_switch.cpp)
target_link_libraries(kill_switch_test
    PRIVATE
        kill_switch
        reconciliation
        adapter_sim_matcher
        execution_api
        rms
        audit_api
        domain_contracts
        tp_warnings
)
add_test(NAME kill_switch_test
    COMMAND kill_switch_test "${PROJECT_SOURCE_DIR}"
)

# Observability (TPLAT-041): metric accumulation from every typed domain value
# and from journal records, every RejectionCode, alert severity mapping, the
# deterministic snapshot, compile-time proof that the collector has no write
# path to the control plane, and source scans. The repository root is passed
# so the sources can be scanned. Everything is synthetic and built in memory;
# the test writes no files.
add_executable(observability_test test_observability.cpp)
target_link_libraries(observability_test
    PRIVATE
        observability
        audit_api
        domain_contracts
        tp_warnings
)
add_test(NAME observability_test
    COMMAND observability_test "${PROJECT_SOURCE_DIR}"
)

# End-to-end SHADOW rehearsal (TPLAT-042): a full synthetic trading day from a
# parsed recording through the ShadowRunner with the real RMS, kill switch,
# reconciliation engine, and observability collector; zero sends; bit-for-bit
# replay of the journal; fault injection; and source scans. The repository root
# is passed so the sources can be scanned. Everything else is synthetic and
# built in memory; the test writes no files.
add_executable(shadow_rehearsal_test test_shadow_rehearsal.cpp)
target_link_libraries(shadow_rehearsal_test
    PRIVATE
        shadow_runner
        replay
        adapter_recorded_market_data
        observability
        kill_switch
        reconciliation
        rms
        market_data_api
        execution_api
        audit_api
        domain_contracts
        tp_warnings
)
add_test(NAME shadow_rehearsal_test
    COMMAND shadow_rehearsal_test "${PROJECT_SOURCE_DIR}"
)

# Execution port interface proof (TPLAT-030; INV-01; component-boundaries.md
# section 3, rules R2 and R3): type traits and concepts on the request, the
# passkey, the issuer, and ExecutionPort::submit; a request issued by the real
# RiskEngine and submitted through an ExecutionPort reference; every
# ExecutionError passed back to the caller; and source scans of the production
# tree. The repository root is passed so the sources can be scanned. The test
# writes no files.
add_executable(execution_port_test test_execution_port.cpp)
target_link_libraries(execution_port_test
    PRIVATE
        adapter_sim_matcher
        execution_api
        rms
        audit_api
        domain_contracts
        tp_warnings
)
add_test(NAME execution_port_test
    COMMAND execution_port_test "${PROJECT_SOURCE_DIR}"
)

# Compile-fail proof (TPLAT-030). Each case below is written into the build
# tree at configure time from one shared prelude and compiled by ctest with
# /Zs (full front-end check, no output files). A case passes only if the
# compiler reports the named diagnostic in the case's own file; the `control`
# case uses the same prelude, must compile without any error or warning, and
# shows that the other cases fail only because of their one forbidden line.
# ctest must run in the MSVC developer environment (as verify_offline.ps1
# does); outside it every case fails closed.
set(tp_execution_port_compile_dir "${CMAKE_CURRENT_BINARY_DIR}/execution_port_compile_checks")
set(tp_execution_port_compile_prelude [=[
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/execution/execution_port.hpp>
#include <trading_platform/rms/issuer.hpp>

#include <array>
#include <bit>
#include <optional>
#include <utility>

namespace d = trading_platform::domain;
namespace ex = trading_platform::execution;
namespace r = trading_platform::rms;
]=])

# name: case name; diagnostic: expected MSVC error code, or NONE for the
# control; top: declarations at namespace scope; body: statements inside a
# function that holds a port, an issued request, and the inputs to issue().
function(tp_execution_port_compile_check name diagnostic top body)
    set(source "${tp_execution_port_compile_dir}/${name}.cpp")
    file(WRITE "${source}" "${tp_execution_port_compile_prelude}${top}
void probe([[maybe_unused]] ex::ExecutionPort& port,
           [[maybe_unused]] const d::ExecutionRequest& request,
           [[maybe_unused]] d::ContractHeader header, [[maybe_unused]] d::OrderId id,
           [[maybe_unused]] const d::RiskDecision& decision, [[maybe_unused]] d::Timestamp now,
           [[maybe_unused]] const d::OrderIntent& intent)
{
${body}
}
")
    add_test(NAME execution_port_compile_${name}
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++20 /permissive- /EHsc /W4 /WX /Zs
                "/I${PROJECT_SOURCE_DIR}/include" "${source}"
    )
    if(diagnostic STREQUAL "NONE")
        set_tests_properties(execution_port_compile_${name} PROPERTIES
            FAIL_REGULAR_EXPRESSION "error|warning"
        )
    else()
        set_tests_properties(execution_port_compile_${name} PROPERTIES
            PASS_REGULAR_EXPRESSION "${name}[.]cpp[(][0-9]+[)]: error ${diagnostic}:"
        )
    endif()
endfunction()

tp_execution_port_compile_check(control NONE "" [=[
    (void)port.submit(request);
    d::ExecutionRequest copy = request;
    (void)port.submit(copy);
    (void)port.submit(std::move(copy));
    (void)port.submit(d::ExecutionRequest{request});
]=])
# The passkey cannot be created, forwarded, or derived from outside the issuer.
tp_execution_port_compile_check(key_default C2248 "" [=[
    d::ExecutionIssuanceKey key;
]=])
tp_execution_port_compile_check(key_braced C2248 "" [=[
    (void)d::ExecutionRequest::issue(d::ExecutionIssuanceKey{}, header, id, decision,
                                     d::KillSwitchEpoch{1}, now);
]=])
tp_execution_port_compile_check(key_empty_list C2248 "" [=[
    (void)d::ExecutionRequest::issue({}, header, id, decision, d::KillSwitchEpoch{1}, now);
]=])
tp_execution_port_compile_check(key_forwarded C2280 "" [=[
    auto forward = [&](d::ExecutionIssuanceKey& key) {
        return d::ExecutionRequest::issue(std::move(key), header, id, decision,
                                          d::KillSwitchEpoch{1}, now);
    };
    (void)forward;
]=])
tp_execution_port_compile_check(key_derived C3246 [=[
struct ForgedKey : d::ExecutionIssuanceKey {};
]=] "")
# The request cannot be constructed, aggregate-initialized, derived from, or
# produced from raw bytes.
tp_execution_port_compile_check(request_ctor C2248 "" [=[
    const d::ExecutionRequest forged{header, id, decision.decision_id(), decision.intent_id(),
                                     *decision.config(), now, decision.terms(),
                                     d::KillSwitchEpoch{1}};
]=])
tp_execution_port_compile_check(request_default C2512 "" [=[
    d::ExecutionRequest forged;
]=])
tp_execution_port_compile_check(request_empty_list C2512 "" [=[
    const d::ExecutionRequest forged{};
]=])
tp_execution_port_compile_check(request_derived C3246 [=[
struct ForgedRequest : d::ExecutionRequest {};
]=] "")
tp_execution_port_compile_check(request_bit_cast C2672 "" [=[
    const auto forged = std::bit_cast<d::ExecutionRequest>(
        std::array<unsigned char, sizeof(d::ExecutionRequest)>{});
]=])
# The issuer cannot be called, constructed, or redefined where it is visible.
tp_execution_port_compile_check(issuer_call C2248 "" [=[
    (void)r::ExecutionRequestIssuer::issue(header, id, decision, d::KillSwitchEpoch{1}, now);
]=])
tp_execution_port_compile_check(issuer_construct C2280 "" [=[
    r::ExecutionRequestIssuer issuer;
]=])
tp_execution_port_compile_check(issuer_redefine C2011 [=[
namespace trading_platform::rms {
class ExecutionRequestIssuer {};
}  // namespace trading_platform::rms
]=] "")
# The port accepts nothing but an ExecutionRequest.
tp_execution_port_compile_check(submit_intent C2280 "" [=[
    (void)port.submit(intent);
]=])
tp_execution_port_compile_check(submit_decision C2280 "" [=[
    (void)port.submit(decision);
]=])
tp_execution_port_compile_check(submit_terms C2280 "" [=[
    (void)port.submit(decision.terms());
]=])
tp_execution_port_compile_check(submit_optional C2280 "" [=[
    const std::optional<d::ExecutionRequest> maybe{request};
    (void)port.submit(maybe);
]=])
tp_execution_port_compile_check(submit_pointer C2280 "" [=[
    (void)port.submit(&request);
]=])
tp_execution_port_compile_check(submit_converting C2280 [=[
struct ConvertsToRequest {
    const d::ExecutionRequest* source;
    operator d::ExecutionRequest() const { return *source; }
};
]=] [=[
    (void)port.submit(ConvertsToRequest{&request});
]=])

# Scriptable mock execution adapter (TPLAT-031): cancel silence, adversarial
# delivery lags and redeliveries, scripted order queries, and restart in the
# simulated matcher; every order-state-machine.md section 2 row driven end to
# end; every unsolicited event in every order state against the parsed table;
# the unknown-state policy (section 4.1, U1-U5) with the real RMS, trading
# state machine, and reconciliation engine; and source scans. The repository
# root is passed so the document can be read and the matcher sources scanned.
# Time comes only from a ManualClock; the test writes no files.
add_executable(mock_adapter_test test_mock_adapter.cpp)
target_link_libraries(mock_adapter_test
    PRIVATE
        reconciliation
        adapter_sim_matcher
        execution_api
        rms
        audit_api
        domain_contracts
        tp_warnings
)
add_test(NAME mock_adapter_test
    COMMAND mock_adapter_test "${PROJECT_SOURCE_DIR}"
)

# Production orchestration engine (TPLAT-053; ADR-0003 D1-D8): the venue fill
# identifier and the ORDER_EVENT, transition, and DUPLICATE_SUPPRESSED
# payloads; the checksummed configuration; fill de-duplication; the engine end
# to end with the real RMS, kill switch, simulated matcher, trading state
# machine, and reconciliation engine (timeouts at +/-1 ns, every query answer,
# kill-switch trips with orders in flight, a journal failure at every write);
# the unknown-state policy U1-U5 as acceptance tests; rebuild from the journal
# and restore; determinism; the TPLAT-079 execution circuit breaker (its halt
# observed through the observability AlertSink); and source scans. The
# repository root is passed so the sources can be scanned. Time comes only
# from a ManualClock; the test writes no files.
add_executable(orchestration_test test_orchestration.cpp)
target_link_libraries(orchestration_test
    PRIVATE
        orchestration
        kill_switch
        observability
        reconciliation
        adapter_sim_matcher
        execution_api
        rms
        audit_api
        domain_contracts
        tp_warnings
)
add_test(NAME orchestration_test
    COMMAND orchestration_test "${PROJECT_SOURCE_DIR}"
)

# Synthetic Symphony XTS v2 execution model (TPLAT-054; ADR-0003 D12-D14 and
# Addendum 1): the fixture checks and the UNCONFIRMED flag citations (checked
# against the sandbox header); the sandbox port
# alone (venue fill identifiers, response latency, rate limits, cancel and
# query modes); every combination of the fixture flags end to end with the
# real RMS, kill switch, orchestration engine, trading state machine, and
# reconciliation engine; kill-switch trips under each flag; determinism; and
# the D14 source scans (no network, host names, endpoint paths, or
# credential-shaped strings). The repository root is passed so the sources and
# documents can be read. Time comes only from a ManualClock; the test writes
# no files.
add_executable(xts_sandbox_test test_xts_sandbox.cpp)
target_link_libraries(xts_sandbox_test
    PRIVATE
        xts_sandbox
        orchestration
        kill_switch
        reconciliation
        adapter_sim_matcher
        execution_api
        rms
        audit_api
        domain_contracts
        tp_warnings
)
add_test(NAME xts_sandbox_test
    COMMAND xts_sandbox_test "${PROJECT_SOURCE_DIR}"
)

# Offline Symphony XTS v2 REST translation layer (TPLAT-061; ADR-0004 E1-E3,
# E5): configuration checks; session, placement, cancel, and order book
# requests and responses through an in-memory mock transport (no socket);
# fail-closed parsing (malformed JSON, missing fields, wrong types, unknown
# statuses, inconsistent records, inexact numbers); outcome classification
# (only a transport NOT_SENT is "not sent"); credential and token opacity;
# clock regression; the UNCONFIRMED wire citations (well-formed and covering
# every mapped status); and source scans (no network, host
# names, endpoint paths, ambient time, I/O, or assert). The repository root is
# passed so the sources and documents can be read. Time comes only from a
# ManualClock; every host is an RFC 2606 reserved name; the test writes no
# files.
add_executable(xts_rest_translator_test test_xts_rest_translator.cpp)
target_link_libraries(xts_rest_translator_test
    PRIVATE
        adapter_xts_rest
        domain_contracts
        tp_warnings
)
add_test(NAME xts_rest_translator_test
    COMMAND xts_rest_translator_test "${PROJECT_SOURCE_DIR}"
)

# Offline Symphony XTS v2 Socket.IO translation layer (TPLAT-062; ADR-0004
# E1-E3, E5, E6): configuration checks; the subscription value; order status
# and trade events through an in-memory mock transport (no socket); venue
# fill identifiers passed through unchanged; connection signals (disconnect,
# heartbeat timeout at +/-1 ns, unannounced reconnect, frames outside a
# connection) as stream gaps; fail-closed parsing (malformed JSON, missing
# fields, wrong types, unknown statuses and events, foreign orders,
# inconsistent trades); session token opacity; clock regression and sequence
# exhaustion; the UNCONFIRMED wire citations (well-formed and covering every
# mapped status); and source scans (no network, host
# names, endpoint paths, ambient time, I/O, or assert). The repository root is
# passed so the sources and documents can be read. Time comes only from a
# ManualClock; every name is synthetic; the test writes no files.
add_executable(xts_socketio_translator_test test_xts_socketio_translator.cpp)
target_link_libraries(xts_socketio_translator_test
    PRIVATE
        adapter_xts_socketio
        domain_contracts
        tp_warnings
)
add_test(NAME xts_socketio_translator_test
    COMMAND xts_socketio_translator_test "${PROJECT_SOURCE_DIR}"
)

# Offline DhanHQ v2 market-data feed adapter (TPLAT-063; ADR-0003 Addendum 1;
# ADR-0004 E1-E4 and Addendum 1): configuration checks; little-endian packet
# decoding (Ticker, Quote, Full, Disconnect) with exact lengths (short,
# trailing, and wrong length fields refused); binary32 prices (exact
# conversion, rounding, NaN, infinities, zero, negative, out of range);
# unknown codes, mode mismatches, and unmapped instruments dropped; the
# market-data port rules (subscription, sequence, staleness, crossed book,
# clock regression, identity exhaustion); connection gaps (disconnect, venue
# Disconnect packet, heartbeat silence at the timeout and one nanosecond past
# it, unannounced reconnect) and fresh data after a gap; an end-to-end flow
# through an in-memory mock transport (no socket); digest determinism; the
# UNCONFIRMED wire citations (well-formed, each decoder constant cited with
# its value); and source scans (no network, host names, endpoint
# paths, ambient time, I/O, threads, or assert). The repository root is passed
# so the sources and documents can be read. Time comes only from a
# ManualClock; every instrument key is synthetic; the test writes no files.
add_executable(dhan_market_data_test test_dhan_market_data.cpp)
target_link_libraries(dhan_market_data_test
    PRIVATE
        adapter_dhan_market_data
        market_data_api
        domain_contracts
        tp_warnings
)
add_test(NAME dhan_market_data_test
    COMMAND dhan_market_data_test "${PROJECT_SOURCE_DIR}"
)

# Offline Symphony XTS Market Data API binary-feed adapter (TPLAT-085; ADR-0004
# Addendum 2, E1-A2 and E2-A2): raw DEFLATE inflation (known-answer vectors,
# every malformed-input refusal, the output cap, a deterministic mutation
# sweep); binary64 and integer-with-divisor prices; venue times; packet
# framing; message decoding in both encodings with exact lengths (never
# inferred); sanitized real slices of a 2026-10-06 capture cross-checked
# against the DhanHQ recording; the adapter (configuration, connection rules,
# change-only emission, adapter feed sequences, venue sequence regressions,
# the market-data port rules, gaps, latches, a mock-transport flow with a
# frame budget, digest determinism); the additive Socket.IO port change; the
# UNCONFIRMED wire citations; and source scans (no network, host names,
# endpoint paths, ambient time, I/O, threads, or assert). The repository root
# is passed so the sources and documents can be read. Time comes only from a
# ManualClock; the test writes no files.
add_executable(xts_market_data_test test_xts_market_data.cpp)
target_link_libraries(xts_market_data_test
    PRIVATE
        adapter_xts_market_data
        market_data_api
        domain_contracts
        tp_warnings
)
add_test(NAME xts_market_data_test
    COMMAND xts_market_data_test "${PROJECT_SOURCE_DIR}"
)

# Dual-feed market-data merge (TPLAT-086; ADR-0004 Addendum 2, A2-3; Gate 0
# rulings 1-6): configuration checks; first arrival per instrument and event
# type; confirmations and leads; repeats; a late value never reverts the book
# (the remembered-value window, its expiry, and its depth); invalid values;
# trade disagreements; freshness per feed, unchanged reports, and gaps; the
# failover switch off and on; direct events; the port rules (subscription,
# future events, staleness, crossed books, merged feed sequences); latches;
# the statistics (lead histogram, p50 and p90, silence); an end-to-end flow
# with the DhanHQ and XTS adapters, each driven by an in-memory mock
# transport, reporting through the merge's sinks; digest determinism; and
# source scans (no network, ambient time, I/O, threads, assert, or adapter
# include). The repository root is passed so the sources can be read. Time
# comes only from a ManualClock; every value is synthetic; the test writes no
# files.
add_executable(dual_feed_market_data_test test_dual_feed_market_data.cpp)
target_link_libraries(dual_feed_market_data_test
    PRIVATE
        market_data_merge
        adapter_dhan_market_data
        adapter_xts_market_data
        market_data_api
        domain_contracts
        audit_api
        tp_warnings
)
add_test(NAME dual_feed_market_data_test
    COMMAND dual_feed_market_data_test "${PROJECT_SOURCE_DIR}"
)

# Offline composition root and operator console (TPLAT-064; ADR-0004 E2 and
# E2-A1; Gate 0 rulings C1-C7): the wiring (risk config, RMS, kill switch,
# orchestration engine with the synthetic XTS v2 sandbox in PAPER, the
# refusing port in SHADOW, recorded and DhanHQ market-data ports,
# reconciliation, observability); the start-up path to PAPER and SHADOW; the
# six self-tests, including the XTS REST and Socket.IO round trips through
# in-memory mock transports, each failing closed to DISABLED; a PAPER order
# filled and reconciled; zero sends in SHADOW; the status query and its
# determinism; the emergency halt (cause KILL_SWITCH, source
# OPERATOR_COMMAND); the two-step recovery walk-through (DRYRUN-043-01 step 5)
# with every refusal failing closed; no path to LIMITED_LIVE or LIVE;
# fail-closed handling of stale data, a feed gap, a clock jump, a journal
# failure, and a venue disconnect; the console session; the board, ADR, and
# runbook updates; and source scans (no network, ambient time, or assert; one
# OperatorConsole definition and one grant() caller). The repository root is
# passed so the sources and documents can be read. Time comes only from a
# ManualClock; every value is synthetic; the test writes no files.
add_executable(platform_runner_test test_platform_runner.cpp)
target_link_libraries(platform_runner_test
    PRIVATE
        platform_runner
        adapter_recorded_market_data
        adapter_dhan_market_data
        adapter_xts_rest
        adapter_xts_socketio
        xts_sandbox
        orchestration
        kill_switch
        reconciliation
        observability
        rms
        market_data_api
        execution_api
        audit_api
        domain_contracts
        tp_warnings
)
add_test(NAME platform_runner_test
    COMMAND platform_runner_test "${PROJECT_SOURCE_DIR}"
)

# demo_scenario_test: the repository's one-command offline demo (the demo
# directory at the repository root) run through trading_platform_runner: the
# scenario (start-up safeguard, a PAPER fill, price-band, order-size, and
# stale-data rejections, the kill switch cancelling a working order) and a
# restart on the same journal, whose hash chain FileJournal verifies on open.
# Checks the exit status and the key transcript lines
# (tests/demo_scenario_check.cmake). Synthetic data only; the journal goes
# under the build tree. The demo directory is not part of the core: its path
# comes from the preset (TPLAT_DEMO_DIR, like the harness's
# TPLAT_CORE_EXPORT), and the test is registered only when it is present.
set(TPLAT_DEMO_DIR "" CACHE PATH "Repository demo directory (optional); set by the preset")
if(NOT TPLAT_DEMO_DIR STREQUAL "" AND EXISTS "${TPLAT_DEMO_DIR}/scenario.txt")
    add_test(NAME demo_scenario_test
        COMMAND "${CMAKE_COMMAND}"
            "-DRUNNER=$<TARGET_FILE:trading_platform_runner>"
            "-DDEMO_DIR=${TPLAT_DEMO_DIR}"
            "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/demo_scenario_test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/demo_scenario_check.cmake"
    )
endif()
