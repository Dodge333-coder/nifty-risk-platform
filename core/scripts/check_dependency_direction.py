#!/usr/bin/env python3
"""Dependency-direction check stub (TPLAT-004).

Reads the CMake target graph written by `cmake --graphviz=<file>` and verifies
link edges against docs/architecture/component-boundaries.md section 2:

  - every target must be covered by a rule (unknown targets fail closed);
  - each component may depend only on its allowed components;
  - the graph must be acyclic (rule 5).

Rules exist for every component named in the architecture; the targets built
today are domain_contracts, audit_api, rms, replay, execution_api,
market_data_api, the adapter_* targets, and tests. `rms` may use `audit_api` because RMS must journal each decision before
it releases an ExecutionRequest (INV-14; build-and-reproducibility.md section
8.2 rule 5; TPLAT-020). `replay` (TPLAT-022; component-boundaries.md section 4,
"Replay must be bit-for-bit reproducible") re-evaluates journaled inputs
through `rms`, so it may use `domain_contracts`, `audit_api`, and `rms`, but no
adapter, strategy, or execution component; nothing but tests and orchestration
may depend on it. `execution_api` (TPLAT-023) is the execution port and
depends only on `domain_contracts`; `adapter_sim_matcher` implements it under
the adapter rule. `market_data_api` (TPLAT-032) is the market-data port and
depends only on `domain_contracts`; `adapter_recorded_market_data` implements
it and may use `domain_contracts`, `market_data_api`, and `audit_api` (for
SHA-256) only. `reconciliation` (TPLAT-033) compares internal and external
views and may use `domain_contracts` and `audit_api` (for SHA-256) only; no
adapter, strategy, rms, or execution component may depend on it. `kill_switch`
(TPLAT-040) owns the kill-switch latch; it may use `domain_contracts`,
`audit_api` (journal), and `execution_api` (cancels) only; no adapter,
strategy, rms, or execution component may depend on it. `observability`
(TPLAT-041) is the read-only observability plane (system-context.md section 2):
it may use `domain_contracts` and `audit_api` (journal reader) only, never
`rms`, `execution_api`, or `kill_switch`, so it has no write path to the
control plane; no adapter, strategy, rms, execution, or kill-switch component
may depend on it. `shadow_runner` (TPLAT-042) orchestrates a SHADOW session
(system-context.md section 3: intents computed, RMS evaluated, never sent): it
may use `domain_contracts`, `market_data_api`, `rms`, `audit_api`,
`observability`, `reconciliation`, `kill_switch`, `replay`, and
`execution_api`, but no adapter or strategy; no component but tests may
depend on it. `orchestration` (TPLAT-053; ADR-0003 D1) is the production
event-handling path: it may use `domain_contracts`, `execution_api`,
`audit_api`, and `kill_switch` only (no rms: requests come from its caller;
no adapter, reconciliation, or strategy); no component but tests and
`xts_sandbox` may depend on it. `xts_sandbox` (TPLAT-054; ADR-0003 D12-D14 and
Addendum 1) is the offline synthetic Symphony XTS v2 model: it implements the
execution port and orchestration's query port on top of the simulated
matcher, so it may use `domain_contracts`, `execution_api`, `audit_api`,
`adapter_sim_matcher`, and `orchestration` only; no component but tests may
depend on it. `adapter_xts_rest` (TPLAT-061; ADR-0004 E1-E5) is the offline
Symphony XTS v2 REST translation layer behind `HttpTransportPort`: it may use
`domain_contracts` only (not even `audit_api`: it journals nothing, so no
credential can reach a journal); only tests may depend on it.
`adapter_xts_socketio` (TPLAT-062; ADR-0004 E1-E6) is the offline Symphony
XTS v2 Socket.IO translation layer behind `SocketIoTransportPort`: it may use
`domain_contracts` only (no `audit_api`, and not `adapter_xts_rest`: neither
XTS adapter links the other); only tests may depend on it.
`adapter_dhan_market_data` (TPLAT-063; ADR-0003 Addendum 1; ADR-0004 E1-E4
and Addendum 1) is the offline DhanHQ v2 market-data feed adapter behind
`DhanFeedTransportPort`: it implements the market-data port, so it may use
`domain_contracts`, `market_data_api`, and `audit_api` (for SHA-256) only; it
links neither XTS adapter nor any other adapter, and only tests may depend on
it. `adapter_xts_market_data` (TPLAT-085; ADR-0004 Addendum 2, E1-A2 and
E2-A2) is the offline Symphony XTS Market Data API binary-feed adapter behind
`SocketIoTransportPort`: it implements the market-data port, so it may use
`domain_contracts`, `market_data_api`, and `audit_api` (for SHA-256) only; it
links no other adapter (not `adapter_xts_socketio`, whose header-only port it
reads, and not the DhanHQ adapter), and only tests may depend on it.
`market_data_merge` (TPLAT-086; ADR-0004 Addendum 2, A2-3) is the dual-feed
market-data merge: it implements the market-data port over the reports of two
feed sources received through the header-only `MarketEventSink`, so it may use
`domain_contracts`, `market_data_api`, and `audit_api` (for SHA-256) only; it
is not an adapter, links no adapter (the sources are injected), and only
tests may depend on it until a composition root wires it.
`platform_runner` (TPLAT-064; ADR-0004 E2 and E2-A1; Gate 0 rulings C3,
C4) is the offline composition root and operator console: it wires RMS, the
kill switch, orchestration with `xts_sandbox` (PAPER), reconciliation,
observability, and the market-data port, and checks the two XTS translation
layers at SELF_TEST, so it may use `domain_contracts`, `audit_api`, `rms`,
`kill_switch`, `orchestration`, `execution_api`, `market_data_api`,
`reconciliation`, `observability`, `xts_sandbox`, `adapter_sim_matcher`,
`adapter_xts_rest`, and `adapter_xts_socketio` only (no file, clock, or
market-data adapter: those are injected; no replay, shadow_runner, or
strategy). It is the composition root that the "only tests may depend on it"
rules above anticipate (ADR-0004 E2): besides tests, only it may depend on
`xts_sandbox` and the two XTS adapters. `trading_platform_runner` is its
console executable, the I/O edge: it may use `platform_runner` and the
components and adapters it injects (`adapter_recorded_market_data`,
`adapter_file_journal`, `adapter_xts_rest`, `adapter_xts_socketio`, `rms`,
`audit_api`, `domain_contracts`) only; nothing may depend on it. No target,
tests included, may link a network library (ADR-0003 D13, D14; ADR-0004 E4):
see NETWORK_LIBRARIES. Standard library only; no network.

Usage:
  python scripts/check_dependency_direction.py --dot build/debug/graphviz/targets.dot
  python scripts/check_dependency_direction.py --self-test
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ANY = None  # Marker: component may depend on any known target.

# Build-policy targets carry compiler flags only; any target may link them.
POLICY_TARGETS = frozenset({"tp_warnings"})

# Allowed direct dependencies per component (component-boundaries.md section 2).
COMPONENT_RULES: dict[str, frozenset[str] | None] = {
    "domain_contracts": frozenset(),
    "market_data": frozenset({"domain_contracts"}),
    "strategy": frozenset({"domain_contracts"}),
    # RMS journals decisions (INV-14); it must never use strategy, execution_api,
    # or an adapter (build-and-reproducibility.md section 8.2 rule 3).
    "rms": frozenset({"domain_contracts", "audit_api"}),
    "execution_api": frozenset({"domain_contracts"}),
    "audit_api": frozenset({"domain_contracts"}),
    # Replay re-evaluates journaled inputs through RMS (TPLAT-022). No adapter:
    # the journal reader and the clock are injected.
    "replay": frozenset({"domain_contracts", "audit_api", "rms"}),
    # Market-data port (TPLAT-032) and its recorded synthetic source. The
    # source is an adapter: nothing but orchestration and tests may use it.
    "market_data_api": frozenset({"domain_contracts"}),
    "adapter_recorded_market_data": frozenset({"domain_contracts", "market_data_api",
                                               "audit_api"}),
    # Reconciliation (TPLAT-033): pure comparison of injected views; SHA-256
    # from audit_api for its result digest. Adapters (ADAPTER_ALLOWED) and
    # strategy cannot depend on it.
    "reconciliation": frozenset({"domain_contracts", "audit_api"}),
    # Kill switch (TPLAT-040): journals through audit_api and sends cancels
    # through the execution port; never rms, an adapter, or strategy.
    "kill_switch": frozenset({"domain_contracts", "audit_api", "execution_api"}),
    # Observability (TPLAT-041): read-only; reads journal records through the
    # audit_api reader port. No write path: never rms, execution_api,
    # kill_switch, an adapter, or strategy.
    "observability": frozenset({"domain_contracts", "audit_api"}),
    # SHADOW orchestration (TPLAT-042): wires the market-data port, RMS, the
    # kill switch, reconciliation, and observability. No adapter (sources and
    # the journal are injected) and no strategy (intents come from a port).
    "shadow_runner": frozenset({"domain_contracts", "market_data_api", "rms", "audit_api",
                                "observability", "reconciliation", "kill_switch", "replay",
                                "execution_api"}),
    # Production orchestration (TPLAT-053; ADR-0003 D1): sends through the
    # kill-switch gate, reads events from the execution port, and journals.
    # Requests come from its caller, so never rms; never an adapter,
    # reconciliation, replay, observability, or strategy.
    "orchestration": frozenset({"domain_contracts", "execution_api", "audit_api",
                                "kill_switch"}),
    # Synthetic Symphony XTS v2 model (TPLAT-054; ADR-0003 D12 and Addendum 1):
    # implements the execution port and orchestration's query port on the
    # simulated matcher. Never rms, kill_switch, reconciliation, replay,
    # observability, shadow_runner, another adapter, or strategy; only tests
    # may depend on it.
    "xts_sandbox": frozenset({"domain_contracts", "execution_api", "audit_api",
                              "adapter_sim_matcher", "orchestration"}),
    # Offline Symphony XTS v2 REST translation layer (TPLAT-061; ADR-0004
    # E1-E5): pure translation behind HttpTransportPort. domain_contracts
    # only: no audit_api (nothing journaled, so no credential reaches a
    # journal), no port, no other adapter; only tests may depend on it.
    "adapter_xts_rest": frozenset({"domain_contracts"}),
    # Offline Symphony XTS v2 Socket.IO translation layer (TPLAT-062; ADR-0004
    # E1-E6): pure event translation behind SocketIoTransportPort.
    # domain_contracts only: no audit_api, no port, and no other adapter (not
    # even adapter_xts_rest; shared shapes are duplicated, Gate 0 B3); only
    # tests may depend on it.
    "adapter_xts_socketio": frozenset({"domain_contracts"}),
    # Offline DhanHQ v2 market-data feed adapter (TPLAT-063; ADR-0003
    # Addendum 1; ADR-0004 E1-E4 and Addendum 1): implements the market-data
    # port over packets from DhanFeedTransportPort; SHA-256 from audit_api for
    # its digest. No execution path, no other adapter (neither XTS adapter);
    # only tests may depend on it.
    "adapter_dhan_market_data": frozenset({"domain_contracts", "market_data_api", "audit_api"}),
    # Offline Symphony XTS Market Data API binary-feed adapter (TPLAT-085;
    # ADR-0004 Addendum 2, E1-A2 and E2-A2): implements the market-data port
    # over binary attachments from SocketIoTransportPort (a header-only port)
    # with its own raw DEFLATE inflater; SHA-256 from audit_api for its digest.
    # No execution path, no other adapter (not adapter_xts_socketio, not the
    # DhanHQ adapter), no third-party library; only tests may depend on it.
    "adapter_xts_market_data": frozenset({"domain_contracts", "market_data_api", "audit_api"}),
    # Dual-feed market-data merge (TPLAT-086; ADR-0004 Addendum 2, A2-3):
    # implements the market-data port over the sink reports of two injected
    # feed sources; SHA-256 from audit_api for its digest. Not an adapter: no
    # adapter, no execution path, no network library; only tests may depend
    # on it.
    "market_data_merge": frozenset({"domain_contracts", "market_data_api", "audit_api"}),
    # Offline composition root and operator console (TPLAT-064; ADR-0004 E2,
    # E2-A1; Gate 0 rulings C3, C4): wires the components, the XTS sandbox
    # (PAPER), and the two XTS translation layers (SELF_TEST round trips).
    # Sources, transports, the clock, and the journal are injected: no file,
    # clock, or market-data adapter; no replay, shadow_runner, or strategy.
    "platform_runner": frozenset({"domain_contracts", "audit_api", "rms", "kill_switch",
                                  "orchestration", "execution_api", "market_data_api",
                                  "reconciliation", "observability", "xts_sandbox",
                                  "adapter_sim_matcher", "adapter_xts_rest",
                                  "adapter_xts_socketio"}),
    # The console executable (the composition root's I/O edge): the runner and
    # what it injects. No clock adapter (ManualClock only), no Dhan adapter.
    "trading_platform_runner": frozenset({"platform_runner", "adapter_recorded_market_data",
                                          "adapter_file_journal", "adapter_xts_rest",
                                          "adapter_xts_socketio", "rms", "audit_api",
                                          "domain_contracts"}),
}

# Network libraries (ADR-0003 D13, D14; TPLAT-054). No target may link one,
# whatever its rule: not a component, an adapter, or a test. A library is
# matched by its file stem, ignoring case, a directory, a `lib` prefix, and a
# library extension (so `WS2_32.lib` and `C:/x/libcurl.so` both match).
NETWORK_LIBRARIES = frozenset({
    "ws2_32", "wsock32", "mswsock", "winhttp", "wininet", "httpapi", "websocket",
    "urlmon", "iphlpapi", "dnsapi", "curl", "cpprest", "ssl", "socket", "nsl",
})

# Concrete adapters (mock / sim / future broker) implement execution_api and
# write to audit_api (rule 4). Only tests may depend on them (the composition
# root injects them; orchestration sees only the ports).
ADAPTER_PREFIX = "adapter_"
ADAPTER_ALLOWED = frozenset({"domain_contracts", "execution_api", "audit_api"})

# Test executables may depend on any known target.
TEST_SUFFIX = "_test"

NODE_RE = re.compile(r'^\s*"(node\d+)"\s*\[\s*label\s*=\s*"([^"]+)"')
EDGE_RE = re.compile(r'^\s*"(node\d+)"\s*->\s*"(node\d+)"')


def parse_dot(text: str) -> tuple[set[str], set[tuple[str, str]]]:
    """Returns (target names, (from, to) edges). Legend nodes are ignored."""
    labels: dict[str, str] = {}
    raw_edges: list[tuple[str, str]] = []
    for line in text.splitlines():
        node = NODE_RE.match(line)
        if node:
            labels[node.group(1)] = node.group(2)
            continue
        edge = EDGE_RE.match(line)
        if edge:
            raw_edges.append((edge.group(1), edge.group(2)))
    edges: set[tuple[str, str]] = set()
    for src, dst in raw_edges:
        if src not in labels or dst not in labels:
            raise ValueError(f"edge references undeclared node: {src} -> {dst}")
        # CMake 4.x adds synthetic nodes such as "@cmake_cxx_std" for compile
        # features; they are not project targets, so no rule applies to them.
        if labels[src].startswith("@") or labels[dst].startswith("@"):
            continue
        edges.add((labels[src], labels[dst]))
    return {name for name in labels.values() if not name.startswith("@")}, edges


def allowed_dependencies(target: str) -> tuple[bool, frozenset[str] | None]:
    """Returns (known, allowed). allowed is None when any target is permitted."""
    if target in POLICY_TARGETS:
        return True, frozenset()
    if target in COMPONENT_RULES:
        return True, COMPONENT_RULES[target]
    if target.startswith(ADAPTER_PREFIX):
        return True, ADAPTER_ALLOWED
    if target.endswith(TEST_SUFFIX):
        return True, ANY
    return False, frozenset()


def is_network_library(name: str) -> bool:
    stem = re.split(r"[\\/]", name)[-1].lower()
    stem = re.sub(r"\.(lib|dll|a|so|dylib)$", "", stem)
    if stem.startswith("lib") and stem[3:] in NETWORK_LIBRARIES:
        return True
    return stem in NETWORK_LIBRARIES


def find_cycle(targets: set[str], edges: set[tuple[str, str]]) -> list[str] | None:
    graph: dict[str, list[str]] = {t: [] for t in targets}
    for src, dst in sorted(edges):
        graph[src].append(dst)
    white, grey, black = 0, 1, 2
    colour = {t: white for t in targets}
    stack: list[str] = []

    def visit(node: str) -> list[str] | None:
        colour[node] = grey
        stack.append(node)
        for nxt in graph[node]:
            if colour[nxt] == grey:
                return stack[stack.index(nxt):] + [nxt]
            if colour[nxt] == white:
                found = visit(nxt)
                if found:
                    return found
        stack.pop()
        colour[node] = black
        return None

    for target in sorted(targets):
        if colour[target] == white:
            found = visit(target)
            if found:
                return found
    return None


def check(targets: set[str], edges: set[tuple[str, str]]) -> list[str]:
    """Returns a sorted list of violations; empty means the graph passes."""
    violations: list[str] = []
    for target in sorted(targets):
        known, _ = allowed_dependencies(target)
        if not known:
            violations.append(f"unknown target '{target}': add a rule before introducing it")
    for src, dst in sorted(edges):
        if is_network_library(dst):
            violations.append(f"network library linked (ADR-0003 D14): {src} -> {dst}")
        known, allowed = allowed_dependencies(src)
        if not known or allowed is ANY:
            continue
        if dst in POLICY_TARGETS:
            continue
        if dst not in allowed:
            violations.append(f"forbidden dependency: {src} -> {dst}")
    cycle = find_cycle(targets, edges)
    if cycle:
        violations.append("dependency cycle: " + " -> ".join(cycle))
    return violations


def self_test() -> int:
    cases: list[tuple[str, set[str], set[tuple[str, str]], bool]] = [
        (
            "current skeleton passes",
            {"domain_contracts", "smoke_test", "tp_warnings"},
            {("smoke_test", "domain_contracts"), ("smoke_test", "tp_warnings")},
            True,
        ),
        (
            "full allowed architecture passes",
            {"domain_contracts", "strategy", "rms", "execution_api", "audit_api",
             "adapter_mock", "kill_switch", "orchestration", "tp_warnings"},
            {("strategy", "domain_contracts"), ("rms", "domain_contracts"),
             ("execution_api", "domain_contracts"), ("audit_api", "domain_contracts"),
             ("adapter_mock", "execution_api"), ("adapter_mock", "audit_api"),
             ("kill_switch", "execution_api"), ("kill_switch", "audit_api"),
             ("orchestration", "kill_switch"), ("orchestration", "execution_api"),
             ("rms", "audit_api"), ("rms", "tp_warnings")},
            True,
        ),
        ("rms -> audit_api passes (INV-14)",
         {"rms", "audit_api", "domain_contracts"},
         {("rms", "audit_api"), ("rms", "domain_contracts"), ("audit_api", "domain_contracts")},
         True),
        ("rms -> execution_api fails",
         {"rms", "execution_api"}, {("rms", "execution_api")}, False),
        ("rms -> adapter fails",
         {"rms", "adapter_file_journal"}, {("rms", "adapter_file_journal")}, False),
        ("audit_api -> rms fails",
         {"audit_api", "rms"}, {("audit_api", "rms")}, False),
        ("replay -> rms, audit_api, domain_contracts passes (TPLAT-022)",
         {"replay", "rms", "audit_api", "domain_contracts", "tp_warnings"},
         {("replay", "rms"), ("replay", "audit_api"), ("replay", "domain_contracts"),
          ("replay", "tp_warnings"), ("rms", "audit_api"), ("rms", "domain_contracts"),
          ("audit_api", "domain_contracts")},
         True),
        ("replay -> adapter fails",
         {"replay", "adapter_file_journal"}, {("replay", "adapter_file_journal")}, False),
        ("replay -> execution_api fails",
         {"replay", "execution_api"}, {("replay", "execution_api")}, False),
        ("replay -> strategy fails", {"replay", "strategy"}, {("replay", "strategy")}, False),
        ("rms -> replay fails", {"rms", "replay"}, {("rms", "replay")}, False),
        ("audit_api -> replay fails",
         {"audit_api", "replay"}, {("audit_api", "replay")}, False),
        ("adapter_sim_matcher -> execution_api, audit_api, domain_contracts passes (TPLAT-023)",
         {"adapter_sim_matcher", "execution_api", "audit_api", "domain_contracts",
          "sim_matcher_test", "tp_warnings"},
         {("adapter_sim_matcher", "execution_api"), ("adapter_sim_matcher", "audit_api"),
          ("adapter_sim_matcher", "domain_contracts"), ("adapter_sim_matcher", "tp_warnings"),
          ("execution_api", "domain_contracts"), ("audit_api", "domain_contracts"),
          ("sim_matcher_test", "adapter_sim_matcher")},
         True),
        ("adapter_sim_matcher -> rms fails",
         {"adapter_sim_matcher", "rms"}, {("adapter_sim_matcher", "rms")}, False),
        ("adapter_sim_matcher -> replay fails",
         {"adapter_sim_matcher", "replay"}, {("adapter_sim_matcher", "replay")}, False),
        ("adapter_sim_matcher -> strategy fails",
         {"adapter_sim_matcher", "strategy"}, {("adapter_sim_matcher", "strategy")}, False),
        ("adapter_sim_matcher -> other adapter fails",
         {"adapter_sim_matcher", "adapter_file_journal"},
         {("adapter_sim_matcher", "adapter_file_journal")}, False),
        ("execution_api -> audit_api fails",
         {"execution_api", "audit_api"}, {("execution_api", "audit_api")}, False),
        ("execution_api -> adapter_sim_matcher fails",
         {"execution_api", "adapter_sim_matcher"},
         {("execution_api", "adapter_sim_matcher")}, False),
        ("rms -> adapter_sim_matcher fails",
         {"rms", "adapter_sim_matcher"}, {("rms", "adapter_sim_matcher")}, False),
        ("replay -> adapter_sim_matcher fails",
         {"replay", "adapter_sim_matcher"}, {("replay", "adapter_sim_matcher")}, False),
        ("domain_contracts -> execution_api fails",
         {"domain_contracts", "execution_api"}, {("domain_contracts", "execution_api")}, False),
        ("adapter_recorded_market_data -> market_data_api, audit_api, domain_contracts "
         "passes (TPLAT-032)",
         {"adapter_recorded_market_data", "market_data_api", "audit_api", "domain_contracts",
          "market_data_test", "tp_warnings"},
         {("adapter_recorded_market_data", "market_data_api"),
          ("adapter_recorded_market_data", "audit_api"),
          ("adapter_recorded_market_data", "domain_contracts"),
          ("adapter_recorded_market_data", "tp_warnings"),
          ("market_data_api", "domain_contracts"), ("audit_api", "domain_contracts"),
          ("market_data_test", "adapter_recorded_market_data")},
         True),
        ("market_data_api -> audit_api fails",
         {"market_data_api", "audit_api"}, {("market_data_api", "audit_api")}, False),
        ("market_data_api -> execution_api fails",
         {"market_data_api", "execution_api"}, {("market_data_api", "execution_api")}, False),
        ("market_data_api -> adapter_recorded_market_data fails",
         {"market_data_api", "adapter_recorded_market_data"},
         {("market_data_api", "adapter_recorded_market_data")}, False),
        ("adapter_recorded_market_data -> execution_api fails",
         {"adapter_recorded_market_data", "execution_api"},
         {("adapter_recorded_market_data", "execution_api")}, False),
        ("adapter_recorded_market_data -> rms fails",
         {"adapter_recorded_market_data", "rms"}, {("adapter_recorded_market_data", "rms")}, False),
        ("adapter_recorded_market_data -> other adapter fails",
         {"adapter_recorded_market_data", "adapter_sim_matcher"},
         {("adapter_recorded_market_data", "adapter_sim_matcher")}, False),
        ("adapter_sim_matcher -> market_data_api fails",
         {"adapter_sim_matcher", "market_data_api"},
         {("adapter_sim_matcher", "market_data_api")}, False),
        ("rms -> market_data_api fails",
         {"rms", "market_data_api"}, {("rms", "market_data_api")}, False),
        ("rms -> adapter_recorded_market_data fails",
         {"rms", "adapter_recorded_market_data"},
         {("rms", "adapter_recorded_market_data")}, False),
        ("replay -> adapter_recorded_market_data fails",
         {"replay", "adapter_recorded_market_data"},
         {("replay", "adapter_recorded_market_data")}, False),
        ("reconciliation -> domain_contracts, audit_api passes (TPLAT-033)",
         {"reconciliation", "audit_api", "domain_contracts", "reconciliation_test",
          "adapter_sim_matcher", "execution_api", "rms", "tp_warnings"},
         {("reconciliation", "domain_contracts"), ("reconciliation", "audit_api"),
          ("reconciliation", "tp_warnings"), ("audit_api", "domain_contracts"),
          ("reconciliation_test", "reconciliation"), ("reconciliation_test", "adapter_sim_matcher"),
          ("reconciliation_test", "rms"), ("adapter_sim_matcher", "execution_api"),
          ("execution_api", "domain_contracts"), ("rms", "audit_api")},
         True),
        ("reconciliation -> rms fails",
         {"reconciliation", "rms"}, {("reconciliation", "rms")}, False),
        ("reconciliation -> execution_api fails",
         {"reconciliation", "execution_api"}, {("reconciliation", "execution_api")}, False),
        ("reconciliation -> adapter fails",
         {"reconciliation", "adapter_sim_matcher"},
         {("reconciliation", "adapter_sim_matcher")}, False),
        ("reconciliation -> strategy fails",
         {"reconciliation", "strategy"}, {("reconciliation", "strategy")}, False),
        ("reconciliation -> replay fails",
         {"reconciliation", "replay"}, {("reconciliation", "replay")}, False),
        ("reconciliation -> market_data_api fails",
         {"reconciliation", "market_data_api"}, {("reconciliation", "market_data_api")}, False),
        ("adapter_sim_matcher -> reconciliation fails",
         {"adapter_sim_matcher", "reconciliation"},
         {("adapter_sim_matcher", "reconciliation")}, False),
        ("strategy -> reconciliation fails",
         {"strategy", "reconciliation"}, {("strategy", "reconciliation")}, False),
        ("rms -> reconciliation fails",
         {"rms", "reconciliation"}, {("rms", "reconciliation")}, False),
        ("audit_api -> reconciliation fails",
         {"audit_api", "reconciliation"}, {("audit_api", "reconciliation")}, False),
        ("execution_api -> reconciliation fails",
         {"execution_api", "reconciliation"}, {("execution_api", "reconciliation")}, False),
        ("kill_switch -> domain_contracts, audit_api, execution_api passes (TPLAT-040)",
         {"kill_switch", "domain_contracts", "audit_api", "execution_api", "kill_switch_test",
          "adapter_sim_matcher", "rms", "reconciliation", "tp_warnings"},
         {("kill_switch", "domain_contracts"), ("kill_switch", "audit_api"),
          ("kill_switch", "execution_api"), ("kill_switch", "tp_warnings"),
          ("audit_api", "domain_contracts"), ("execution_api", "domain_contracts"),
          ("kill_switch_test", "kill_switch"), ("kill_switch_test", "adapter_sim_matcher"),
          ("kill_switch_test", "rms"), ("kill_switch_test", "reconciliation"),
          ("adapter_sim_matcher", "execution_api"), ("rms", "audit_api")},
         True),
        ("kill_switch -> rms fails",
         {"kill_switch", "rms"}, {("kill_switch", "rms")}, False),
        ("kill_switch -> adapter fails",
         {"kill_switch", "adapter_sim_matcher"}, {("kill_switch", "adapter_sim_matcher")}, False),
        ("kill_switch -> strategy fails",
         {"kill_switch", "strategy"}, {("kill_switch", "strategy")}, False),
        ("kill_switch -> replay fails",
         {"kill_switch", "replay"}, {("kill_switch", "replay")}, False),
        ("kill_switch -> reconciliation fails",
         {"kill_switch", "reconciliation"}, {("kill_switch", "reconciliation")}, False),
        ("kill_switch -> market_data_api fails",
         {"kill_switch", "market_data_api"}, {("kill_switch", "market_data_api")}, False),
        ("rms -> kill_switch fails",
         {"rms", "kill_switch"}, {("rms", "kill_switch")}, False),
        ("audit_api -> kill_switch fails",
         {"audit_api", "kill_switch"}, {("audit_api", "kill_switch")}, False),
        ("execution_api -> kill_switch fails",
         {"execution_api", "kill_switch"}, {("execution_api", "kill_switch")}, False),
        ("adapter_sim_matcher -> kill_switch fails",
         {"adapter_sim_matcher", "kill_switch"}, {("adapter_sim_matcher", "kill_switch")}, False),
        ("strategy -> kill_switch fails",
         {"strategy", "kill_switch"}, {("strategy", "kill_switch")}, False),
        ("observability -> domain_contracts, audit_api passes (TPLAT-041)",
         {"observability", "domain_contracts", "audit_api", "observability_test", "tp_warnings"},
         {("observability", "domain_contracts"), ("observability", "audit_api"),
          ("observability", "tp_warnings"), ("audit_api", "domain_contracts"),
          ("observability_test", "observability"), ("observability_test", "audit_api")},
         True),
        ("observability -> execution_api fails",
         {"observability", "execution_api"}, {("observability", "execution_api")}, False),
        ("observability -> rms fails",
         {"observability", "rms"}, {("observability", "rms")}, False),
        ("observability -> kill_switch fails",
         {"observability", "kill_switch"}, {("observability", "kill_switch")}, False),
        ("observability -> reconciliation fails",
         {"observability", "reconciliation"}, {("observability", "reconciliation")}, False),
        ("observability -> replay fails",
         {"observability", "replay"}, {("observability", "replay")}, False),
        ("observability -> adapter fails",
         {"observability", "adapter_sim_matcher"},
         {("observability", "adapter_sim_matcher")}, False),
        ("observability -> market_data_api fails",
         {"observability", "market_data_api"}, {("observability", "market_data_api")}, False),
        ("rms -> observability fails",
         {"rms", "observability"}, {("rms", "observability")}, False),
        ("execution_api -> observability fails",
         {"execution_api", "observability"}, {("execution_api", "observability")}, False),
        ("kill_switch -> observability fails",
         {"kill_switch", "observability"}, {("kill_switch", "observability")}, False),
        ("audit_api -> observability fails",
         {"audit_api", "observability"}, {("audit_api", "observability")}, False),
        ("adapter_sim_matcher -> observability fails",
         {"adapter_sim_matcher", "observability"},
         {("adapter_sim_matcher", "observability")}, False),
        ("strategy -> observability fails",
         {"strategy", "observability"}, {("strategy", "observability")}, False),
        ("shadow_runner -> its nine allowed components passes (TPLAT-042)",
         {"shadow_runner", "domain_contracts", "market_data_api", "rms", "audit_api",
          "observability", "reconciliation", "kill_switch", "replay", "execution_api",
          "shadow_rehearsal_test", "adapter_recorded_market_data", "tp_warnings"},
         {("shadow_runner", "domain_contracts"), ("shadow_runner", "market_data_api"),
          ("shadow_runner", "rms"), ("shadow_runner", "audit_api"),
          ("shadow_runner", "observability"), ("shadow_runner", "reconciliation"),
          ("shadow_runner", "kill_switch"), ("shadow_runner", "replay"),
          ("shadow_runner", "execution_api"), ("shadow_runner", "tp_warnings"),
          ("rms", "audit_api"), ("replay", "rms"), ("kill_switch", "execution_api"),
          ("observability", "audit_api"), ("reconciliation", "audit_api"),
          ("shadow_rehearsal_test", "shadow_runner"),
          ("shadow_rehearsal_test", "adapter_recorded_market_data"),
          ("adapter_recorded_market_data", "market_data_api")},
         True),
        ("shadow_runner -> adapter_sim_matcher fails",
         {"shadow_runner", "adapter_sim_matcher"}, {("shadow_runner", "adapter_sim_matcher")}, False),
        ("shadow_runner -> adapter_recorded_market_data fails",
         {"shadow_runner", "adapter_recorded_market_data"},
         {("shadow_runner", "adapter_recorded_market_data")}, False),
        ("shadow_runner -> adapter_file_journal fails",
         {"shadow_runner", "adapter_file_journal"},
         {("shadow_runner", "adapter_file_journal")}, False),
        ("shadow_runner -> strategy fails",
         {"shadow_runner", "strategy"}, {("shadow_runner", "strategy")}, False),
        ("rms -> shadow_runner fails", {"rms", "shadow_runner"}, {("rms", "shadow_runner")}, False),
        ("audit_api -> shadow_runner fails",
         {"audit_api", "shadow_runner"}, {("audit_api", "shadow_runner")}, False),
        ("execution_api -> shadow_runner fails",
         {"execution_api", "shadow_runner"}, {("execution_api", "shadow_runner")}, False),
        ("kill_switch -> shadow_runner fails",
         {"kill_switch", "shadow_runner"}, {("kill_switch", "shadow_runner")}, False),
        ("observability -> shadow_runner fails",
         {"observability", "shadow_runner"}, {("observability", "shadow_runner")}, False),
        ("reconciliation -> shadow_runner fails",
         {"reconciliation", "shadow_runner"}, {("reconciliation", "shadow_runner")}, False),
        ("replay -> shadow_runner fails",
         {"replay", "shadow_runner"}, {("replay", "shadow_runner")}, False),
        ("market_data_api -> shadow_runner fails",
         {"market_data_api", "shadow_runner"}, {("market_data_api", "shadow_runner")}, False),
        ("adapter_sim_matcher -> shadow_runner fails",
         {"adapter_sim_matcher", "shadow_runner"},
         {("adapter_sim_matcher", "shadow_runner")}, False),
        ("strategy -> shadow_runner fails",
         {"strategy", "shadow_runner"}, {("strategy", "shadow_runner")}, False),
        ("orchestration -> its four allowed components passes (TPLAT-053)",
         {"orchestration", "domain_contracts", "execution_api", "audit_api", "kill_switch",
          "tp_warnings", "orchestration_test", "rms", "adapter_sim_matcher"},
         {("orchestration", "domain_contracts"), ("orchestration", "execution_api"),
          ("orchestration", "audit_api"), ("orchestration", "kill_switch"),
          ("orchestration", "tp_warnings"), ("kill_switch", "domain_contracts"),
          ("kill_switch", "audit_api"), ("kill_switch", "execution_api"),
          ("execution_api", "domain_contracts"), ("audit_api", "domain_contracts"),
          ("rms", "audit_api"), ("rms", "domain_contracts"),
          ("adapter_sim_matcher", "execution_api"), ("adapter_sim_matcher", "audit_api"),
          ("orchestration_test", "orchestration"), ("orchestration_test", "rms"),
          ("orchestration_test", "adapter_sim_matcher")},
         True),
        ("orchestration -> rms fails",
         {"orchestration", "rms"}, {("orchestration", "rms")}, False),
        ("orchestration -> adapter_sim_matcher fails",
         {"orchestration", "adapter_sim_matcher"},
         {("orchestration", "adapter_sim_matcher")}, False),
        ("orchestration -> adapter_file_journal fails",
         {"orchestration", "adapter_file_journal"},
         {("orchestration", "adapter_file_journal")}, False),
        ("orchestration -> adapter_system_clock fails",
         {"orchestration", "adapter_system_clock"},
         {("orchestration", "adapter_system_clock")}, False),
        ("orchestration -> strategy fails",
         {"orchestration", "strategy"}, {("orchestration", "strategy")}, False),
        ("orchestration -> reconciliation fails",
         {"orchestration", "reconciliation"}, {("orchestration", "reconciliation")}, False),
        ("orchestration -> replay fails",
         {"orchestration", "replay"}, {("orchestration", "replay")}, False),
        ("orchestration -> observability fails",
         {"orchestration", "observability"}, {("orchestration", "observability")}, False),
        ("orchestration -> market_data_api fails",
         {"orchestration", "market_data_api"}, {("orchestration", "market_data_api")}, False),
        ("orchestration -> shadow_runner fails",
         {"orchestration", "shadow_runner"}, {("orchestration", "shadow_runner")}, False),
        ("kill_switch -> orchestration fails",
         {"kill_switch", "orchestration"}, {("kill_switch", "orchestration")}, False),
        ("rms -> orchestration fails",
         {"rms", "orchestration"}, {("rms", "orchestration")}, False),
        ("execution_api -> orchestration fails",
         {"execution_api", "orchestration"}, {("execution_api", "orchestration")}, False),
        ("audit_api -> orchestration fails",
         {"audit_api", "orchestration"}, {("audit_api", "orchestration")}, False),
        ("adapter_sim_matcher -> orchestration fails",
         {"adapter_sim_matcher", "orchestration"},
         {("adapter_sim_matcher", "orchestration")}, False),
        ("shadow_runner -> orchestration fails",
         {"shadow_runner", "orchestration"}, {("shadow_runner", "orchestration")}, False),
        ("strategy -> orchestration fails",
         {"strategy", "orchestration"}, {("strategy", "orchestration")}, False),
        ("xts_sandbox -> its five allowed components passes (TPLAT-054)",
         {"xts_sandbox", "domain_contracts", "execution_api", "audit_api",
          "adapter_sim_matcher", "orchestration", "kill_switch", "rms", "reconciliation",
          "xts_sandbox_test", "tp_warnings"},
         {("xts_sandbox", "domain_contracts"), ("xts_sandbox", "execution_api"),
          ("xts_sandbox", "audit_api"), ("xts_sandbox", "adapter_sim_matcher"),
          ("xts_sandbox", "orchestration"), ("xts_sandbox", "tp_warnings"),
          ("orchestration", "domain_contracts"), ("orchestration", "execution_api"),
          ("orchestration", "audit_api"), ("orchestration", "kill_switch"),
          ("kill_switch", "execution_api"), ("kill_switch", "audit_api"),
          ("adapter_sim_matcher", "execution_api"), ("adapter_sim_matcher", "audit_api"),
          ("adapter_sim_matcher", "domain_contracts"), ("execution_api", "domain_contracts"),
          ("audit_api", "domain_contracts"), ("rms", "audit_api"),
          ("reconciliation", "audit_api"), ("xts_sandbox_test", "xts_sandbox"),
          ("xts_sandbox_test", "orchestration"), ("xts_sandbox_test", "kill_switch"),
          ("xts_sandbox_test", "rms"), ("xts_sandbox_test", "reconciliation"),
          ("xts_sandbox_test", "adapter_sim_matcher")},
         True),
        ("xts_sandbox -> rms fails",
         {"xts_sandbox", "rms"}, {("xts_sandbox", "rms")}, False),
        ("xts_sandbox -> kill_switch fails",
         {"xts_sandbox", "kill_switch"}, {("xts_sandbox", "kill_switch")}, False),
        ("xts_sandbox -> reconciliation fails",
         {"xts_sandbox", "reconciliation"}, {("xts_sandbox", "reconciliation")}, False),
        ("xts_sandbox -> replay fails",
         {"xts_sandbox", "replay"}, {("xts_sandbox", "replay")}, False),
        ("xts_sandbox -> observability fails",
         {"xts_sandbox", "observability"}, {("xts_sandbox", "observability")}, False),
        ("xts_sandbox -> shadow_runner fails",
         {"xts_sandbox", "shadow_runner"}, {("xts_sandbox", "shadow_runner")}, False),
        ("xts_sandbox -> market_data_api fails",
         {"xts_sandbox", "market_data_api"}, {("xts_sandbox", "market_data_api")}, False),
        ("xts_sandbox -> other adapter fails",
         {"xts_sandbox", "adapter_file_journal"},
         {("xts_sandbox", "adapter_file_journal")}, False),
        ("xts_sandbox -> adapter_system_clock fails",
         {"xts_sandbox", "adapter_system_clock"},
         {("xts_sandbox", "adapter_system_clock")}, False),
        ("xts_sandbox -> strategy fails",
         {"xts_sandbox", "strategy"}, {("xts_sandbox", "strategy")}, False),
        ("orchestration -> xts_sandbox fails",
         {"orchestration", "xts_sandbox"}, {("orchestration", "xts_sandbox")}, False),
        ("adapter_sim_matcher -> xts_sandbox fails",
         {"adapter_sim_matcher", "xts_sandbox"},
         {("adapter_sim_matcher", "xts_sandbox")}, False),
        ("execution_api -> xts_sandbox fails",
         {"execution_api", "xts_sandbox"}, {("execution_api", "xts_sandbox")}, False),
        ("kill_switch -> xts_sandbox fails",
         {"kill_switch", "xts_sandbox"}, {("kill_switch", "xts_sandbox")}, False),
        ("rms -> xts_sandbox fails",
         {"rms", "xts_sandbox"}, {("rms", "xts_sandbox")}, False),
        ("shadow_runner -> xts_sandbox fails",
         {"shadow_runner", "xts_sandbox"}, {("shadow_runner", "xts_sandbox")}, False),
        ("strategy -> xts_sandbox fails",
         {"strategy", "xts_sandbox"}, {("strategy", "xts_sandbox")}, False),
        ("xts_sandbox -> ws2_32 fails (D14)",
         {"xts_sandbox", "ws2_32"}, {("xts_sandbox", "ws2_32")}, False),
        ("xts_sandbox -> winhttp fails (D14)",
         {"xts_sandbox", "winhttp"}, {("xts_sandbox", "winhttp")}, False),
        ("xts_sandbox -> wininet fails (D14)",
         {"xts_sandbox", "wininet"}, {("xts_sandbox", "wininet")}, False),
        ("xts_sandbox_test -> ws2_32 fails although tests may use any target (D14)",
         {"xts_sandbox_test", "ws2_32"}, {("xts_sandbox_test", "ws2_32")}, False),
        ("orchestration -> WS2_32.lib fails (D14, any target, any spelling)",
         {"orchestration", "WS2_32.lib"}, {("orchestration", "WS2_32.lib")}, False),
        ("adapter_sim_matcher -> C:/sdk/libcurl.so fails (D14)",
         {"adapter_sim_matcher", "C:/sdk/libcurl.so"},
         {("adapter_sim_matcher", "C:/sdk/libcurl.so")}, False),
        ("adapter_xts_rest -> domain_contracts passes (TPLAT-061)",
         {"adapter_xts_rest", "domain_contracts", "xts_rest_translator_test", "tp_warnings"},
         {("adapter_xts_rest", "domain_contracts"), ("adapter_xts_rest", "tp_warnings"),
          ("xts_rest_translator_test", "adapter_xts_rest"),
          ("xts_rest_translator_test", "domain_contracts")},
         True),
        ("adapter_xts_rest -> audit_api fails (TPLAT-061: no journal path)",
         {"adapter_xts_rest", "audit_api"}, {("adapter_xts_rest", "audit_api")}, False),
        ("adapter_xts_rest -> execution_api fails",
         {"adapter_xts_rest", "execution_api"}, {("adapter_xts_rest", "execution_api")}, False),
        ("adapter_xts_rest -> orchestration fails",
         {"adapter_xts_rest", "orchestration"}, {("adapter_xts_rest", "orchestration")}, False),
        ("adapter_xts_rest -> rms fails",
         {"adapter_xts_rest", "rms"}, {("adapter_xts_rest", "rms")}, False),
        ("adapter_xts_rest -> other adapter fails",
         {"adapter_xts_rest", "adapter_sim_matcher"},
         {("adapter_xts_rest", "adapter_sim_matcher")}, False),
        ("adapter_xts_rest -> xts_sandbox fails",
         {"adapter_xts_rest", "xts_sandbox"}, {("adapter_xts_rest", "xts_sandbox")}, False),
        ("adapter_xts_rest -> ws2_32 fails (ADR-0004 E4)",
         {"adapter_xts_rest", "ws2_32"}, {("adapter_xts_rest", "ws2_32")}, False),
        ("adapter_xts_rest -> winhttp fails (ADR-0004 E4)",
         {"adapter_xts_rest", "winhttp"}, {("adapter_xts_rest", "winhttp")}, False),
        ("xts_rest_translator_test -> libcurl fails (ADR-0004 E4)",
         {"xts_rest_translator_test", "libcurl"},
         {("xts_rest_translator_test", "libcurl")}, False),
        ("orchestration -> adapter_xts_rest fails",
         {"orchestration", "adapter_xts_rest"}, {("orchestration", "adapter_xts_rest")}, False),
        ("kill_switch -> adapter_xts_rest fails",
         {"kill_switch", "adapter_xts_rest"}, {("kill_switch", "adapter_xts_rest")}, False),
        ("execution_api -> adapter_xts_rest fails",
         {"execution_api", "adapter_xts_rest"}, {("execution_api", "adapter_xts_rest")}, False),
        ("xts_sandbox -> adapter_xts_rest fails",
         {"xts_sandbox", "adapter_xts_rest"}, {("xts_sandbox", "adapter_xts_rest")}, False),
        ("shadow_runner -> adapter_xts_rest fails",
         {"shadow_runner", "adapter_xts_rest"}, {("shadow_runner", "adapter_xts_rest")}, False),
        ("rms -> adapter_xts_rest fails",
         {"rms", "adapter_xts_rest"}, {("rms", "adapter_xts_rest")}, False),
        ("adapter_xts_socketio -> domain_contracts passes (TPLAT-062)",
         {"adapter_xts_socketio", "domain_contracts", "xts_socketio_translator_test",
          "tp_warnings"},
         {("adapter_xts_socketio", "domain_contracts"), ("adapter_xts_socketio", "tp_warnings"),
          ("xts_socketio_translator_test", "adapter_xts_socketio"),
          ("xts_socketio_translator_test", "domain_contracts")},
         True),
        ("adapter_xts_socketio -> adapter_xts_rest fails (TPLAT-062 B3: no cross-adapter link)",
         {"adapter_xts_socketio", "adapter_xts_rest"},
         {("adapter_xts_socketio", "adapter_xts_rest")}, False),
        ("adapter_xts_rest -> adapter_xts_socketio fails (TPLAT-062 B3)",
         {"adapter_xts_rest", "adapter_xts_socketio"},
         {("adapter_xts_rest", "adapter_xts_socketio")}, False),
        ("adapter_xts_socketio -> audit_api fails (no journal path)",
         {"adapter_xts_socketio", "audit_api"}, {("adapter_xts_socketio", "audit_api")}, False),
        ("adapter_xts_socketio -> execution_api fails",
         {"adapter_xts_socketio", "execution_api"},
         {("adapter_xts_socketio", "execution_api")}, False),
        ("adapter_xts_socketio -> orchestration fails",
         {"adapter_xts_socketio", "orchestration"},
         {("adapter_xts_socketio", "orchestration")}, False),
        ("adapter_xts_socketio -> rms fails",
         {"adapter_xts_socketio", "rms"}, {("adapter_xts_socketio", "rms")}, False),
        ("adapter_xts_socketio -> other adapter fails",
         {"adapter_xts_socketio", "adapter_sim_matcher"},
         {("adapter_xts_socketio", "adapter_sim_matcher")}, False),
        ("adapter_xts_socketio -> xts_sandbox fails",
         {"adapter_xts_socketio", "xts_sandbox"}, {("adapter_xts_socketio", "xts_sandbox")},
         False),
        ("adapter_xts_socketio -> ws2_32 fails (ADR-0004 E4)",
         {"adapter_xts_socketio", "ws2_32"}, {("adapter_xts_socketio", "ws2_32")}, False),
        ("adapter_xts_socketio -> websocket fails (ADR-0004 E4)",
         {"adapter_xts_socketio", "websocket"}, {("adapter_xts_socketio", "websocket")}, False),
        ("adapter_xts_socketio -> libssl.a fails (ADR-0004 E4)",
         {"adapter_xts_socketio", "libssl.a"}, {("adapter_xts_socketio", "libssl.a")}, False),
        ("xts_socketio_translator_test -> winhttp fails (ADR-0004 E4)",
         {"xts_socketio_translator_test", "winhttp"},
         {("xts_socketio_translator_test", "winhttp")}, False),
        ("orchestration -> adapter_xts_socketio fails",
         {"orchestration", "adapter_xts_socketio"},
         {("orchestration", "adapter_xts_socketio")}, False),
        ("kill_switch -> adapter_xts_socketio fails",
         {"kill_switch", "adapter_xts_socketio"},
         {("kill_switch", "adapter_xts_socketio")}, False),
        ("execution_api -> adapter_xts_socketio fails",
         {"execution_api", "adapter_xts_socketio"},
         {("execution_api", "adapter_xts_socketio")}, False),
        ("xts_sandbox -> adapter_xts_socketio fails",
         {"xts_sandbox", "adapter_xts_socketio"},
         {("xts_sandbox", "adapter_xts_socketio")}, False),
        ("shadow_runner -> adapter_xts_socketio fails",
         {"shadow_runner", "adapter_xts_socketio"},
         {("shadow_runner", "adapter_xts_socketio")}, False),
        ("reconciliation -> adapter_xts_socketio fails",
         {"reconciliation", "adapter_xts_socketio"},
         {("reconciliation", "adapter_xts_socketio")}, False),
        ("rms -> adapter_xts_socketio fails",
         {"rms", "adapter_xts_socketio"}, {("rms", "adapter_xts_socketio")}, False),
        ("adapter_dhan_market_data -> domain_contracts, market_data_api, audit_api passes "
         "(TPLAT-063)",
         {"adapter_dhan_market_data", "domain_contracts", "market_data_api", "audit_api",
          "dhan_market_data_test", "tp_warnings"},
         {("adapter_dhan_market_data", "domain_contracts"),
          ("adapter_dhan_market_data", "market_data_api"),
          ("adapter_dhan_market_data", "audit_api"), ("adapter_dhan_market_data", "tp_warnings"),
          ("market_data_api", "domain_contracts"), ("audit_api", "domain_contracts"),
          ("dhan_market_data_test", "adapter_dhan_market_data"),
          ("dhan_market_data_test", "market_data_api"),
          ("dhan_market_data_test", "domain_contracts")},
         True),
        ("adapter_dhan_market_data -> adapter_xts_rest fails (no cross-broker link)",
         {"adapter_dhan_market_data", "adapter_xts_rest"},
         {("adapter_dhan_market_data", "adapter_xts_rest")}, False),
        ("adapter_dhan_market_data -> adapter_xts_socketio fails (no cross-broker link)",
         {"adapter_dhan_market_data", "adapter_xts_socketio"},
         {("adapter_dhan_market_data", "adapter_xts_socketio")}, False),
        ("adapter_xts_rest -> adapter_dhan_market_data fails",
         {"adapter_xts_rest", "adapter_dhan_market_data"},
         {("adapter_xts_rest", "adapter_dhan_market_data")}, False),
        ("adapter_xts_socketio -> adapter_dhan_market_data fails",
         {"adapter_xts_socketio", "adapter_dhan_market_data"},
         {("adapter_xts_socketio", "adapter_dhan_market_data")}, False),
        ("adapter_dhan_market_data -> adapter_recorded_market_data fails",
         {"adapter_dhan_market_data", "adapter_recorded_market_data"},
         {("adapter_dhan_market_data", "adapter_recorded_market_data")}, False),
        ("adapter_dhan_market_data -> execution_api fails (market data only)",
         {"adapter_dhan_market_data", "execution_api"},
         {("adapter_dhan_market_data", "execution_api")}, False),
        ("adapter_dhan_market_data -> orchestration fails",
         {"adapter_dhan_market_data", "orchestration"},
         {("adapter_dhan_market_data", "orchestration")}, False),
        ("adapter_dhan_market_data -> rms fails",
         {"adapter_dhan_market_data", "rms"}, {("adapter_dhan_market_data", "rms")}, False),
        ("adapter_dhan_market_data -> kill_switch fails",
         {"adapter_dhan_market_data", "kill_switch"},
         {("adapter_dhan_market_data", "kill_switch")}, False),
        ("adapter_dhan_market_data -> xts_sandbox fails",
         {"adapter_dhan_market_data", "xts_sandbox"},
         {("adapter_dhan_market_data", "xts_sandbox")}, False),
        ("adapter_dhan_market_data -> adapter_system_clock fails",
         {"adapter_dhan_market_data", "adapter_system_clock"},
         {("adapter_dhan_market_data", "adapter_system_clock")}, False),
        ("adapter_dhan_market_data -> ws2_32 fails (ADR-0004 E4)",
         {"adapter_dhan_market_data", "ws2_32"}, {("adapter_dhan_market_data", "ws2_32")}, False),
        ("adapter_dhan_market_data -> websocket fails (ADR-0004 E4)",
         {"adapter_dhan_market_data", "websocket"},
         {("adapter_dhan_market_data", "websocket")}, False),
        ("adapter_dhan_market_data -> libssl.a fails (ADR-0004 E4)",
         {"adapter_dhan_market_data", "libssl.a"},
         {("adapter_dhan_market_data", "libssl.a")}, False),
        ("dhan_market_data_test -> winhttp fails (ADR-0004 E4)",
         {"dhan_market_data_test", "winhttp"}, {("dhan_market_data_test", "winhttp")}, False),
        ("market_data_api -> adapter_dhan_market_data fails",
         {"market_data_api", "adapter_dhan_market_data"},
         {("market_data_api", "adapter_dhan_market_data")}, False),
        ("shadow_runner -> adapter_dhan_market_data fails",
         {"shadow_runner", "adapter_dhan_market_data"},
         {("shadow_runner", "adapter_dhan_market_data")}, False),
        ("orchestration -> adapter_dhan_market_data fails",
         {"orchestration", "adapter_dhan_market_data"},
         {("orchestration", "adapter_dhan_market_data")}, False),
        ("rms -> adapter_dhan_market_data fails",
         {"rms", "adapter_dhan_market_data"}, {("rms", "adapter_dhan_market_data")}, False),
        ("replay -> adapter_dhan_market_data fails",
         {"replay", "adapter_dhan_market_data"}, {("replay", "adapter_dhan_market_data")}, False),
        ("adapter_xts_market_data -> domain_contracts, market_data_api, audit_api passes "
         "(TPLAT-085)",
         {"adapter_xts_market_data", "domain_contracts", "market_data_api", "audit_api",
          "xts_market_data_test", "tp_warnings"},
         {("adapter_xts_market_data", "domain_contracts"),
          ("adapter_xts_market_data", "market_data_api"),
          ("adapter_xts_market_data", "audit_api"), ("adapter_xts_market_data", "tp_warnings"),
          ("market_data_api", "domain_contracts"), ("audit_api", "domain_contracts"),
          ("xts_market_data_test", "adapter_xts_market_data"),
          ("xts_market_data_test", "market_data_api"),
          ("xts_market_data_test", "domain_contracts")},
         True),
        ("adapter_xts_market_data -> adapter_xts_socketio fails (header-only port, no link)",
         {"adapter_xts_market_data", "adapter_xts_socketio"},
         {("adapter_xts_market_data", "adapter_xts_socketio")}, False),
        ("adapter_xts_market_data -> adapter_dhan_market_data fails (no cross-feed link)",
         {"adapter_xts_market_data", "adapter_dhan_market_data"},
         {("adapter_xts_market_data", "adapter_dhan_market_data")}, False),
        ("adapter_dhan_market_data -> adapter_xts_market_data fails",
         {"adapter_dhan_market_data", "adapter_xts_market_data"},
         {("adapter_dhan_market_data", "adapter_xts_market_data")}, False),
        ("adapter_xts_socketio -> adapter_xts_market_data fails",
         {"adapter_xts_socketio", "adapter_xts_market_data"},
         {("adapter_xts_socketio", "adapter_xts_market_data")}, False),
        ("adapter_xts_market_data -> adapter_xts_rest fails",
         {"adapter_xts_market_data", "adapter_xts_rest"},
         {("adapter_xts_market_data", "adapter_xts_rest")}, False),
        ("adapter_xts_market_data -> adapter_recorded_market_data fails",
         {"adapter_xts_market_data", "adapter_recorded_market_data"},
         {("adapter_xts_market_data", "adapter_recorded_market_data")}, False),
        ("adapter_xts_market_data -> execution_api fails (market data only)",
         {"adapter_xts_market_data", "execution_api"},
         {("adapter_xts_market_data", "execution_api")}, False),
        ("adapter_xts_market_data -> orchestration fails",
         {"adapter_xts_market_data", "orchestration"},
         {("adapter_xts_market_data", "orchestration")}, False),
        ("adapter_xts_market_data -> rms fails",
         {"adapter_xts_market_data", "rms"}, {("adapter_xts_market_data", "rms")}, False),
        ("adapter_xts_market_data -> kill_switch fails",
         {"adapter_xts_market_data", "kill_switch"},
         {("adapter_xts_market_data", "kill_switch")}, False),
        ("adapter_xts_market_data -> adapter_system_clock fails",
         {"adapter_xts_market_data", "adapter_system_clock"},
         {("adapter_xts_market_data", "adapter_system_clock")}, False),
        ("adapter_xts_market_data -> zlib fails (no third-party library, Gate 0 ruling 1)",
         {"adapter_xts_market_data", "zlib"}, {("adapter_xts_market_data", "zlib")}, False),
        ("adapter_xts_market_data -> ws2_32 fails (ADR-0004 E4)",
         {"adapter_xts_market_data", "ws2_32"}, {("adapter_xts_market_data", "ws2_32")}, False),
        ("adapter_xts_market_data -> winhttp fails (ADR-0004 E4)",
         {"adapter_xts_market_data", "winhttp"}, {("adapter_xts_market_data", "winhttp")}, False),
        ("xts_market_data_test -> websocket fails (ADR-0004 E4)",
         {"xts_market_data_test", "websocket"}, {("xts_market_data_test", "websocket")}, False),
        ("market_data_api -> adapter_xts_market_data fails",
         {"market_data_api", "adapter_xts_market_data"},
         {("market_data_api", "adapter_xts_market_data")}, False),
        ("orchestration -> adapter_xts_market_data fails",
         {"orchestration", "adapter_xts_market_data"},
         {("orchestration", "adapter_xts_market_data")}, False),
        ("platform_runner -> adapter_xts_market_data fails (not wired in TPLAT-085)",
         {"platform_runner", "adapter_xts_market_data"},
         {("platform_runner", "adapter_xts_market_data")}, False),
        ("rms -> adapter_xts_market_data fails",
         {"rms", "adapter_xts_market_data"}, {("rms", "adapter_xts_market_data")}, False),
        ("market_data_merge -> domain_contracts, market_data_api, audit_api passes (TPLAT-086)",
         {"market_data_merge", "domain_contracts", "market_data_api", "audit_api",
          "tp_warnings", "dual_feed_market_data_test", "adapter_dhan_market_data",
          "adapter_xts_market_data"},
         {("market_data_merge", "domain_contracts"), ("market_data_merge", "market_data_api"),
          ("market_data_merge", "audit_api"), ("market_data_merge", "tp_warnings"),
          ("dual_feed_market_data_test", "market_data_merge"),
          ("dual_feed_market_data_test", "adapter_dhan_market_data"),
          ("dual_feed_market_data_test", "adapter_xts_market_data")}, True),
        ("market_data_merge -> adapter_dhan_market_data fails (sources are injected)",
         {"market_data_merge", "adapter_dhan_market_data"},
         {("market_data_merge", "adapter_dhan_market_data")}, False),
        ("market_data_merge -> adapter_xts_market_data fails (sources are injected)",
         {"market_data_merge", "adapter_xts_market_data"},
         {("market_data_merge", "adapter_xts_market_data")}, False),
        ("market_data_merge -> adapter_recorded_market_data fails",
         {"market_data_merge", "adapter_recorded_market_data"},
         {("market_data_merge", "adapter_recorded_market_data")}, False),
        ("market_data_merge -> execution_api fails (market data only)",
         {"market_data_merge", "execution_api"}, {("market_data_merge", "execution_api")}, False),
        ("market_data_merge -> rms fails",
         {"market_data_merge", "rms"}, {("market_data_merge", "rms")}, False),
        ("market_data_merge -> adapter_system_clock fails (clock injected)",
         {"market_data_merge", "adapter_system_clock"},
         {("market_data_merge", "adapter_system_clock")}, False),
        ("market_data_merge -> ws2_32 fails (ADR-0004 E4)",
         {"market_data_merge", "ws2_32"}, {("market_data_merge", "ws2_32")}, False),
        ("adapter_dhan_market_data -> market_data_merge fails (no adapter links the merge)",
         {"adapter_dhan_market_data", "market_data_merge"},
         {("adapter_dhan_market_data", "market_data_merge")}, False),
        ("adapter_xts_market_data -> market_data_merge fails",
         {"adapter_xts_market_data", "market_data_merge"},
         {("adapter_xts_market_data", "market_data_merge")}, False),
        ("market_data_api -> market_data_merge fails",
         {"market_data_api", "market_data_merge"},
         {("market_data_api", "market_data_merge")}, False),
        ("platform_runner -> market_data_merge fails (not wired in TPLAT-086)",
         {"platform_runner", "market_data_merge"},
         {("platform_runner", "market_data_merge")}, False),
        ("orchestration -> market_data_merge fails",
         {"orchestration", "market_data_merge"}, {("orchestration", "market_data_merge")}, False),
        ("shadow_runner -> market_data_merge fails",
         {"shadow_runner", "market_data_merge"}, {("shadow_runner", "market_data_merge")}, False),
        ("platform_runner -> its allowed components passes (TPLAT-064)",
         {"platform_runner", "domain_contracts", "audit_api", "rms", "kill_switch",
          "orchestration", "execution_api", "market_data_api", "reconciliation",
          "observability", "xts_sandbox", "adapter_sim_matcher", "adapter_xts_rest",
          "adapter_xts_socketio", "tp_warnings"},
         {("platform_runner", t) for t in
          ("domain_contracts", "audit_api", "rms", "kill_switch", "orchestration",
           "execution_api", "market_data_api", "reconciliation", "observability",
           "xts_sandbox", "adapter_sim_matcher", "adapter_xts_rest", "adapter_xts_socketio",
           "tp_warnings")}, True),
        ("trading_platform_runner -> its allowed components passes (TPLAT-064)",
         {"trading_platform_runner", "platform_runner", "adapter_recorded_market_data",
          "adapter_file_journal", "adapter_xts_rest", "adapter_xts_socketio", "rms",
          "audit_api", "domain_contracts", "tp_warnings"},
         {("trading_platform_runner", t) for t in
          ("platform_runner", "adapter_recorded_market_data", "adapter_file_journal",
           "adapter_xts_rest", "adapter_xts_socketio", "rms", "audit_api", "domain_contracts",
           "tp_warnings")}, True),
        ("platform_runner_test -> platform_runner and adapters passes",
         {"platform_runner_test", "platform_runner", "adapter_dhan_market_data",
          "adapter_recorded_market_data"},
         {("platform_runner_test", "platform_runner"),
          ("platform_runner_test", "adapter_dhan_market_data"),
          ("platform_runner_test", "adapter_recorded_market_data")}, True),
        ("platform_runner -> ws2_32 fails (ADR-0004 E4)",
         {"platform_runner", "ws2_32"}, {("platform_runner", "ws2_32")}, False),
        ("platform_runner -> WinHTTP.lib fails (ADR-0004 E4)",
         {"platform_runner", "WinHTTP.lib"}, {("platform_runner", "WinHTTP.lib")}, False),
        ("trading_platform_runner -> ws2_32 fails (ADR-0004 E4)",
         {"trading_platform_runner", "ws2_32"}, {("trading_platform_runner", "ws2_32")}, False),
        ("trading_platform_runner -> libcurl fails (ADR-0004 E4)",
         {"trading_platform_runner", "libcurl"}, {("trading_platform_runner", "libcurl")}, False),
        ("platform_runner_test -> wininet fails (ADR-0004 E4)",
         {"platform_runner_test", "wininet"}, {("platform_runner_test", "wininet")}, False),
        ("platform_runner -> adapter_system_clock fails (no ambient time)",
         {"platform_runner", "adapter_system_clock"},
         {("platform_runner", "adapter_system_clock")}, False),
        ("trading_platform_runner -> adapter_system_clock fails (ManualClock only)",
         {"trading_platform_runner", "adapter_system_clock"},
         {("trading_platform_runner", "adapter_system_clock")}, False),
        ("platform_runner -> adapter_file_journal fails (journal injected)",
         {"platform_runner", "adapter_file_journal"},
         {("platform_runner", "adapter_file_journal")}, False),
        ("platform_runner -> adapter_recorded_market_data fails (port injected)",
         {"platform_runner", "adapter_recorded_market_data"},
         {("platform_runner", "adapter_recorded_market_data")}, False),
        ("platform_runner -> adapter_dhan_market_data fails (port injected)",
         {"platform_runner", "adapter_dhan_market_data"},
         {("platform_runner", "adapter_dhan_market_data")}, False),
        ("platform_runner -> shadow_runner fails",
         {"platform_runner", "shadow_runner"}, {("platform_runner", "shadow_runner")}, False),
        ("platform_runner -> replay fails",
         {"platform_runner", "replay"}, {("platform_runner", "replay")}, False),
        ("platform_runner -> strategy fails",
         {"platform_runner", "strategy"}, {("platform_runner", "strategy")}, False),
        ("platform_runner -> trading_platform_runner fails",
         {"platform_runner", "trading_platform_runner"},
         {("platform_runner", "trading_platform_runner")}, False),
        ("trading_platform_runner -> xts_sandbox fails (only through the runner)",
         {"trading_platform_runner", "xts_sandbox"},
         {("trading_platform_runner", "xts_sandbox")}, False),
        ("trading_platform_runner -> adapter_dhan_market_data fails",
         {"trading_platform_runner", "adapter_dhan_market_data"},
         {("trading_platform_runner", "adapter_dhan_market_data")}, False),
        ("orchestration -> platform_runner fails",
         {"orchestration", "platform_runner"}, {("orchestration", "platform_runner")}, False),
        ("kill_switch -> platform_runner fails",
         {"kill_switch", "platform_runner"}, {("kill_switch", "platform_runner")}, False),
        ("rms -> platform_runner fails",
         {"rms", "platform_runner"}, {("rms", "platform_runner")}, False),
        ("adapter_xts_rest -> platform_runner fails",
         {"adapter_xts_rest", "platform_runner"}, {("adapter_xts_rest", "platform_runner")},
         False),
        ("xts_sandbox -> platform_runner fails",
         {"xts_sandbox", "platform_runner"}, {("xts_sandbox", "platform_runner")}, False),
        ("strategy -> adapter fails (R1)",
         {"strategy", "adapter_mock"}, {("strategy", "adapter_mock")}, False),
        ("strategy -> rms fails", {"strategy", "rms"}, {("strategy", "rms")}, False),
        ("rms -> strategy fails", {"rms", "strategy"}, {("rms", "strategy")}, False),
        ("domain_contracts -> anything fails",
         {"domain_contracts", "rms"}, {("domain_contracts", "rms")}, False),
        ("unknown target fails", {"broker_sdk"}, set(), False),
        ("cycle fails",
         {"a_test", "b_test"}, {("a_test", "b_test"), ("b_test", "a_test")}, False),
    ]
    dot_sample = (
        'digraph "x" {\n'
        "subgraph clusterLegend {\n"
        '  legendNode0 [ label = "Executable", shape = egg ];\n'
        "  legendNode0 -> legendNode1 [ style = solid ];\n"
        "}\n"
        '    "node0" [ label = "domain_contracts", shape = pentagon ];\n'
        '    "node1" [ label = "smoke_test", shape = egg ];\n'
        '    "node1" -> "node0" [ style = dotted ] // smoke_test -> domain_contracts\n'
        "}\n"
    )
    failures = 0
    for name, targets, edges, expect_pass in cases:
        passed = not check(targets, edges)
        ok = passed == expect_pass
        failures += 0 if ok else 1
        print(f"  {'ok  ' if ok else 'FAIL'} {name}")
    # The network rule reports the library itself, also when the source may
    # use any target, and matches no ordinary target.
    network = check({"smoke_test", "ws2_32"}, {("smoke_test", "ws2_32")})
    ok = "network library linked (ADR-0003 D14): smoke_test -> ws2_32" in network
    failures += 0 if ok else 1
    print(f"  {'ok  ' if ok else 'FAIL'} network rule names the library")
    ok = not any(is_network_library(t) for t in
                 ("domain_contracts", "xts_sandbox", "orchestration", "kill_switch",
                  "audit_api", "adapter_sim_matcher", "tp_warnings", "smoke_test", "rms",
                  "reconciliation", "shadow_runner", "observability", "market_data_api",
                  "adapter_xts_rest", "xts_rest_translator_test", "adapter_xts_socketio",
                  "xts_socketio_translator_test", "adapter_dhan_market_data",
                  "dhan_market_data_test", "adapter_xts_market_data", "xts_market_data_test",
                  "market_data_merge", "dual_feed_market_data_test",
                  "platform_runner", "trading_platform_runner", "platform_runner_test"))
    ok = ok and all(is_network_library(t) for t in
                    ("ws2_32", "Ws2_32.lib", "wsock32.dll", "WinHTTP", "wininet.lib",
                     "libcurl", "libssl.a", "/usr/lib/libsocket.so", "C:\\sdk\\httpapi.lib"))
    failures += 0 if ok else 1
    print(f"  {'ok  ' if ok else 'FAIL'} network library names matched by stem only")
    targets, edges = parse_dot(dot_sample)
    ok = targets == {"domain_contracts", "smoke_test"} and edges == {
        ("smoke_test", "domain_contracts")
    }
    failures += 0 if ok else 1
    print(f"  {'ok  ' if ok else 'FAIL'} graphviz parse ignores legend")
    print(f"self-test: {failures} failure(s)")
    return 0 if failures == 0 else 1


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--dot", type=Path, help="graphviz file from cmake --graphviz")
    group.add_argument("--self-test", action="store_true", help="run built-in rule tests")
    args = parser.parse_args()

    if args.self_test:
        return self_test()

    if not args.dot.is_file():
        print(f"error: graphviz file not found: {args.dot}", file=sys.stderr)
        return 2
    targets, edges = parse_dot(args.dot.read_text(encoding="utf-8"))
    if not targets:
        print("error: no targets found in graphviz file", file=sys.stderr)
        return 2
    violations = check(targets, edges)
    print(f"dependency-direction: {len(targets)} target(s), {len(edges)} edge(s)")
    for src, dst in sorted(edges):
        print(f"  {src} -> {dst}")
    for violation in violations:
        print(f"VIOLATION: {violation}", file=sys.stderr)
    print("dependency-direction: " + ("PASS" if not violations else "FAIL"))
    return 0 if not violations else 1


if __name__ == "__main__":
    sys.exit(main())
