<h1 align="center">Risk-First Algorithmic Trading Platform</h1>

<p align="center">
  <b>A C++20 options-trading system where the strategy physically cannot send an order the risk engine didn't approve.</b>
</p>

<p align="center">
  <a href="https://github.com/Dodge333-coder/nifty-risk-platform/actions/workflows/ci.yml"><img alt="CI" src="https://github.com/Dodge333-coder/nifty-risk-platform/actions/workflows/ci.yml/badge.svg"></a>
  <img alt="C++20" src="https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white">
  <img alt="Tests" src="https://img.shields.io/badge/test%20suites-64%20passing-2ea44f">
  <img alt="Dependencies" src="https://img.shields.io/badge/third--party%20deps-0-blue">
  <img alt="Platform" src="https://img.shields.io/badge/platform-Windows%20%7C%20MSVC-lightgrey">
  <a href="LICENSE"><img alt="License: MIT" src="https://img.shields.io/badge/license-MIT-yellow"></a>
</p>

<p align="center">
  <img src="docs/images/architecture.svg" alt="Architecture: data plane, independent RMS, execution, audit and reconciliation" width="100%">
</p>

An end-to-end, risk-first trading system for NSE index options (NIFTY), designed
and built from scratch in modern C++. It covers the full path from market data to
order and back:

**market-data ingest → deterministic strategy → independent RMS → execution adapter
→ append-only audit journal → reconciliation → kill switch → operator surveillance.**

The project was built over two months and moved step by step from architecture
documents, through offline simulation and replay, to a live-transport layer that
talks to real broker APIs (Dhan market data, Symphony XTS order routing). Every
step went through written design (ADRs), test-first implementation and review gates.

### Why it's interesting

- **The strategy can't bypass risk.** Its build target cannot link an execution
  adapter, and only the RMS can construct an `ExecutionRequest`, after the
  approval is journaled. This is enforced by the build graph and by CI, not by
  convention.
- **"Unknown" is a first-class order state.** A timeout after send is never treated
  as "not sent". The order goes to `SUBMITTED_UNKNOWN` and nothing is retried until
  reconciliation resolves it.
- **The kill switch cannot fail.** The latch and the halt happen before any I/O,
  so even a dead audit disk can't stop a halt.
- **The docs are tested.** State tables, rejection codes and runbooks in `docs/`
  are parsed by the unit tests, so the documentation can't drift from the code.
- **Zero third-party dependencies.** Standard library and Windows SDK only;
  SHA-256 and inflate are written in-repo. About 69k lines of source and 65k
  lines of tests.

### See it run

**One-command offline demo** ([`demo/`](demo/README.md)): a scripted session on synthetic data through the
real composition root, covering the start-up safeguard, an approved fill, risk rejections, the kill switch,
a restart, and a tampered journal being refused.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File demoun_demo.ps1
```

```text
> enable 7 PAPER
error FAIL_CLOSED state=HALTED latch=CLEAR        <- no trading before reconciliation MATCH
> reconcile
> enable 7 PAPER
ok state=PAPER latch=CLEAR                        <- human enable into PAPER
...
intent id=2  status=REJECTED primary=RMS_PRICE_BAND     <- limit 135 vs last 120.5
intent id=3  status=REJECTED primary=RMS_ORDER_SIZE     <- 700 > 650
intent id=4  status=REJECTED primary=RMS_MARKET_STALE   <- 2 s without a tick
> halt 7 kill switch drill
ok state=HALTED latch=SET
engine_cancels_sent 1                             <- the working order was cancelled
```

**Read-only risk dashboard** (synthetic book, rendered by the real dashboard code): P&L by leg, per-leg
implied vol, Greeks, VaR, margin and a full-revaluation stress grid. It has no order path at all.

<p align="center">
  <img src="docs/images/risk-dashboard.png" alt="Risk surveillance dashboard on a synthetic NIFTY iron fly + strangle book" width="100%">
</p>

> **Disclaimer.** This repository is published for engineering and educational
> purposes. It is not investment advice, not a trading recommendation, and not a
> finished product. Strategy engines are included to show the design; their tuned
> parameters have been replaced with illustrative defaults. No market data,
> credentials, account details or trading results are included.

---

## Table of contents

1. [Project overview](#1-project-overview)
2. [Architecture](#2-architecture)
3. [Risk management design (RMS)](#3-risk-management-design-rms)
4. [Order and trading state machines](#4-order-and-trading-state-machines)
5. [Kill switch, audit and reconciliation](#5-kill-switch-audit-and-reconciliation)
6. [Market data: dual feed, replay and recording](#6-market-data-dual-feed-replay-and-recording)
7. [Live transport layer](#7-live-transport-layer)
8. [Strategy engines](#8-strategy-engines)
9. [Risk surveillance dashboard](#9-risk-surveillance-dashboard)
10. [Engineering practices](#10-engineering-practices)
11. [Repository structure](#11-repository-structure)
12. [Requirements and build](#12-requirements-and-build)
13. [Design decisions (ADRs)](#13-design-decisions-adrs)
14. [Limitations and further development](#14-limitations-and-further-development)

---

## 1. Project overview

Most retail algo setups put strategy, risk and order sending in a single script.
This project does the opposite. It treats **risk control as a separate,
independent plane that cannot be bypassed** and fails closed on any uncertainty.

| Area | What was built |
|---|---|
| Domain model | Immutable contracts (`MarketEvent`, `OrderIntent`, `RiskDecision`, `ExecutionRequest`, `OrderEvent`, `PositionSnapshot`, `ReconciliationResult`, `AuditEvent`) |
| Risk | Independent pre-trade RMS enforcing 19 invariants, versioned risk config, a defined rejection taxonomy |
| State | Order state machine (incl. `SUBMITTED_UNKNOWN` / `RECONCILIATION_REQUIRED`), global trading state machine with fail-closed triggers |
| Safety | Latching kill switch, append-only SHA-256 hash-chained audit journal, reconciliation against broker state |
| Market data | Dhan binary feed adapter, XTS market-data adapter, dual-feed merge with staleness arbitration, recorded-data replay |
| Execution | XTS REST and Socket.IO translators, simulated matcher, shadow runner (intents computed, never sent) |
| Live transport | WinHTTP REST / WebSocket / Socket.IO transports with TLS 1.2+, revocation checks, bounded queues, jittered backoff |
| Session gateway | Single broker session shared by many engines over named pipes, with per-class pacing, a shared order-book cache, token swapping and audit |
| Engines | Option-selling and scalping engines (iron condor / iron fly, trending fly, ITM scalp, signal engine, volatility capture) |
| Surveillance | Read-only risk dashboard: positions, live P&L, Black-Scholes Greeks, VaR, full-revaluation stress grid |
| Scale | ~69k lines of C++ source and ~65k lines of tests across two CMake projects |

---

## 2. Architecture

The system is split into **planes**. Each plane has a clear owner and a list of
things it must never do:

| Plane | Responsibility | Must never |
|---|---|---|
| Market data | Ingest, normalise, timestamp, validate, record, replay | Emit orders, hold credentials |
| Strategy | Deterministic `StrategyIntent` from `MarketState` | Call an execution adapter, mutate risk config |
| RMS / control | Independent pre-trade decision on every intent; kill switch; trading state | Be bypassed, depend on strategy code, do I/O inside a decision |
| Execution adapter | Turn an approved `ExecutionRequest` into a broker action | Create, alter or re-approve orders; retry an ambiguous submission silently |
| Audit / reconciliation | Append-only journal; compare internal and broker state | Be optional, drop events |
| Observability | Metrics, health, dashboards (read-only) | Place, amend or cancel orders |
| Operator control | Halt, kill switch, re-enable, mode change | Be reachable by strategies |

```mermaid
flowchart LR
    subgraph DataPlane[Data plane]
        MD[Market data<br/>Dhan / XTS / replay] --> MERGE[Dual-feed merge<br/>staleness arbitration]
        MERGE --> MS[MarketState]
        MS --> ST[Strategy engine]
    end
    subgraph ControlPlane[Order / control plane]
        ST -- OrderIntent --> RMS[Independent RMS<br/>19 invariants]
        RMS -- APPROVED + journaled --> EX[Execution adapter<br/>XTS / sim / shadow]
        OP[Operator console] -- halt / enable / mode --> TSM[Trading state machine]
        KS[Kill switch latch] --> TSM
        TSM --> RMS
    end
    EX -- OrderEvent --> OSM[Order state machine]
    OSM --> RMS
    RMS -- RiskDecision --> AUD[(Audit journal<br/>SHA-256 hash chain)]
    EX -- OrderEvent --> AUD
    MD -- MarketEvent --> AUD
    AUD --> REC[Reconciliation]
    REC -- MATCH / MISMATCH --> TSM
    EX <--> GW[Session gateway<br/>pacing + cache] <--> BRK[(Broker API)]
    AUD --> DASH[Risk dashboard<br/>read-only]
```

**Dependency direction** is enforced by a script
(`core/scripts/check_dependency_direction.py`):

```text
          domain-contracts  (no dependencies)
                ^
   +------------+-----------+-------------+------------+
market-data  strategy      rms       execution-api   audit-api
                                         ^
                              adapters (mock / sim / XTS / Dhan)
                                         ^
                                   orchestration (wires everything via DI)
```

- A strategy build target **cannot link** an execution adapter.
- Only RMS can construct an `ExecutionRequest`, and only after an APPROVED
  `RiskDecision` has been durably journaled.
- Every external effect (clock, feed, execution, journal storage, config) sits
  behind a port with a deterministic fake, so all logic can be tested offline.

Full details: [`core/docs/architecture/system-context.md`](core/docs/architecture/system-context.md),
[`component-boundaries.md`](core/docs/architecture/component-boundaries.md).

---

## 3. Risk management design (RMS)

The RMS separates **mechanism** (code: how a check runs, ordering, fail-closed
handling) from **policy** (versioned configuration: thresholds, allow-lists). No
production threshold is hard-coded, and a missing policy value is an error,
never a default.

| ID | Invariant |
|---|---|
| INV-01 | **No bypass:** every `ExecutionRequest` has exactly one APPROVED, journaled `RiskDecision` |
| INV-02 | **Determinism:** a decision is a pure function of (intent, RMS state, config version, clock) |
| INV-03 | **Fail closed:** any error, missing input or timeout ⇒ REJECT |
| INV-04 | **Versioned config:** each decision records config version and checksum |
| INV-05 | **Allow-lists:** instruments, strategies, order types, modes; empty ⇒ deny all |
| INV-06/07 | Market data freshness; limit price within a band around the reference price |
| INV-08/09 | Order size, notional, open orders, order rate; post-trade position and exposure (working orders included) |
| INV-10/11 | Daily loss and drawdown; margin with buffer (unknown margin ⇒ reject) |
| INV-12 | Duplicate-intent prevention (idempotency key) |
| INV-13 | Kill switch active ⇒ all new intents rejected |
| INV-14 | **Audit before submit:** journal failure ⇒ reject and HALT |
| INV-15 | **No silent retry** after an ambiguous outcome |
| INV-16 | **Restart safeguard:** reject everything until reconciliation MATCH and a human re-enables |
| INV-17/18 | Execution health; clock reliability |
| INV-19 | RMS has no build or runtime dependency on strategy code |

Checks run cheapest and most global first (state, kill switch, audit, time,
config → execution health → allow-lists → market data → size and rate →
position, loss, margin). Every failing code is recorded; the first one is the
primary code. Rejection codes are defined once in
[`core/docs/risk/rejection-taxonomy.md`](core/docs/risk/rejection-taxonomy.md), and
the tests check that the code and the document agree.

Docs: [`rms-invariants.md`](core/docs/risk/rms-invariants.md),
[`risk-limit-schema.md`](core/docs/risk/risk-limit-schema.md).

---

## 4. Order and trading state machines

**Order lifecycle.** The key design point is the explicit handling of
*ambiguity*. A timeout or disconnect after send never counts as "not sent":

```text
INTENT_RECEIVED → RISK_APPROVED → SUBMISSION_PENDING → ACKNOWLEDGED → PARTIALLY_FILLED → FILLED
        ↓                ↓                ↓                    ↓
  RMS_REJECTED     RMS_REJECTED   SUBMITTED_UNKNOWN ──query──► definite state
                  (expired/kill)          ↓
                                 RECONCILIATION_REQUIRED
```

Cancel races (a fill arriving while the cancel is pending) are modelled
explicitly. The transition table in
[`order-state-machine.md`](core/docs/architecture/order-state-machine.md) is parsed
by the unit tests and compared with the code, so the documentation cannot
drift from the implementation.

**Trading state machine.** A global mode (`SIMULATION`, `REPLAY`, `PAPER`,
`SHADOW`, `LIMITED_LIVE`, `LIVE`) with fail-closed triggers: stale data,
journal failure, time uncertainty, execution disconnect, unknown order state,
config mismatch, restart, reconciliation mismatch. Only the operator plane can
change the mode. See
[`trading-state-machine.md`](core/docs/architecture/trading-state-machine.md).

---

## 5. Kill switch, audit and reconciliation

- **Kill switch:** a latch with three sources (operator command, any fail-closed
  trigger, loss/drawdown breach). Activation can never be refused. It sets the
  latch, halts the trading state machine, journals the event, and cancels every
  registered working order. It never sends a new order, a flattening order or a
  hedge. Only an `OperatorAuthority` can reset it. The latch and the halt happen
  *before* any journal write, so a journal failure can never stop a halt.
- **Audit journal:** append-only, with each event linked to the previous one by
  SHA-256 (SHA-256 implemented in-repo, no dependency). There is an in-memory
  journal for tests and a file journal for runtime. A write failure is a
  fail-closed trigger.
- **Reconciliation:** compares internal positions and orders with the broker
  snapshot and returns MATCH or MISMATCH with per-item differences. A
  MISMATCH halts trading. After a restart nothing trades until a MATCH.

Runbook: [`kill-switch-and-recovery.md`](core/docs/runbooks/kill-switch-and-recovery.md).

---

## 6. Market data: dual feed, replay and recording

- **Dhan market-data adapter:** decodes the binary feed (ticker, quote, depth, OI)
  into `MarketEvent`s with exchange and receive timestamps.
- **XTS market-data adapter:** Socket.IO feed decoding, including compressed
  payloads (a raw-inflate implementation in-repo).
- **Dual-feed merge:** consumes both feeds, picks the freshest valid price per
  instrument, flags staleness, and reports when one feed is down.
- **Recorded market data + replay:** journals are replayed with a deterministic
  clock, so the same journal, config and build always produce the same decisions.
- **Shadow runner:** live data in, intents computed and risk-checked, **nothing
  sent**. Used to validate engines before going live.

---

## 7. Live transport layer

`live-transport/` is a separate CMake project. It implements the core's
transport *ports* with Windows-native networking and depends only on the
core's public headers.

| Class | Purpose |
|---|---|
| `WinHttpRestTransport` | REST over WinHTTP |
| `WinWebSocketIoTransport` | Engine.IO v3/v4 + Socket.IO over WebSocket |
| `WinDhanFeedTransport` | Dhan binary market-data feed |
| `XtsGateway` / `xts_gateway_pipe` | One broker session shared by many engines over named pipes |
| `XtsMdFeed` | XTS market-data client |

Rules the transports enforce:

- **Ambiguity:** `send()` returns `NOT_SENT` only before the request leaves the
  process; every later failure is `OUTCOME_UNKNOWN`. There are no automatic
  retries or redirects.
- **TLS:** 1.2/1.3 only, system trust store, host-name checks, and revocation
  checks that fail closed. No proxy auto-discovery and no certificate bypass.
- **Timeouts and backoff:** every timeout is injected and range-checked at
  start-up. Reconnects use full-jitter exponential backoff. Receive queues are
  bounded: an overflow drops the connection, never a frame.
- **Secrets:** credentials are move-only `Credential` values, read once from the
  environment (the variable is then removed) and wiped on destruction.
  Telemetry uses an allow-list, OS errors are logged as numeric codes, and crash
  dumps are disabled per process.
- **No hard-coded endpoints:** every host, path and field name is injected at
  run time. The repo contains only RFC 2606 reserved host names.

**Session gateway.** Many engines run against one broker login. The gateway
answers each engine's login locally with a handle and swaps the handle for the
real token on the way out. It also:

- serialises broker calls with per-class pacing (orders and reads);
- serves order-book reads from a shared cache;
- re-logs in once on an auth failure, then retries only idempotent requests;
- writes one audit line per call, with no token, key, body or order ID.

---

## 8. Strategy engines

The engines are built on the platform. Each one is a resident process with its
own stop-loss, target, time cut-offs and risk caps, and each emits intents
through the same controls:

| Engine | Idea |
|---|---|
| `iron_condor` | Short ATM iron condor / iron fly with protective wings, per-leg and per-position stops |
| `trending_fly` | Butterfly that re-centres with the underlying, with side stops |
| `itm_scalp` | Short-horizon in-the-money option scalping on a confluence score |
| `v6_signal` / `v6_live` | Pure, allocation-free signal engine: index-spike trigger filtered by an option-chain confluence score (OI flow, PCR change, trend, IV change); tick-to-order well under a second |
| `vol_capture` | Implied-volatility mean-reversion: sell rich IV, buy back on reversion |
| `strategy_drill` / `canary_drill` | Minimal live drills used to prove each stage (login, order, cancel, fill) before scaling up |

> The parameter values in these engines (entry thresholds, stops, targets, time
> windows, sizes, strike offsets) are **illustrative defaults**. The values used
> in production are supplied at run time and are not published.

---

## 9. Risk surveillance dashboard

`live_risk_dashboard` is a **read-only** console and HTML dashboard. It has no
order path at all, and the tests record every request a full run makes to prove
it. It shows:

- positions, average prices, LTP from the live feed, realised and unrealised P&L
  by strategy tag;
- per-leg Greeks (Black-Scholes, per-leg market IV implied from the live price)
  and portfolio Delta / Gamma / Vega / Theta;
- 1-day delta-normal VaR;
- a **full-revaluation stress grid** over spot and volatility shocks (not a
  delta-gamma approximation);
- margin utilisation and stale-data marking.

---

## 10. Engineering practices

- **C++20, no third-party runtime dependencies.** The project uses only the
  standard library and Windows SDK (WinHTTP, WebSocket); SHA-256 and raw inflate
  are implemented in-repo.
- **Test-first, offline by default.** 64 test suites (47 core + 17 live-transport, all passing) drive every component
  through deterministic fakes. No test touches the network.
- **Docs that are tested.** State tables, rejection codes and runbook steps in
  `docs/` are parsed by the tests, which fail if the code and the doc disagree.
- **Repo hygiene scripts:** secret scanning (`scan_secrets.py`), dependency
  direction checks, build-environment capture, and an offline verification
  script that configures, builds and tests in one go.
- **Reproducible builds:** CMake presets, Ninja, strict warnings as errors
  (`/W4 /WX /permissive-`), `.clang-format` and `.editorconfig`.
- **Governance:** every material change has a ticket, a written design, a build
  and test log, and a review gate before it is committed. Live connectivity was
  unlocked in stages (handshake drill → canary order → 1-lot strategy drill →
  full engines).

---

## 11. Repository structure

```text
.
├── core/                         # Platform core (CMake project)
│   ├── include/trading_platform/
│   │   ├── domain/               # contracts, primitives, clock, order + trading state machines
│   │   ├── rms/                  # independent risk engine
│   │   ├── kill_switch/          # latching kill switch + send gate
│   │   ├── audit/                # journal API, memory journal, SHA-256
│   │   ├── reconciliation/       # internal vs broker state
│   │   ├── market_data/          # market-data port
│   │   ├── market_data_merge/    # dual-feed merge
│   │   ├── execution/            # execution port
│   │   ├── adapters/             # Dhan, XTS REST/Socket.IO, sim matcher, file journal, recorded data
│   │   ├── replay/  shadow/      # deterministic replay, shadow runner
│   │   ├── orchestration/        # dependency-injection wiring
│   │   ├── observability/        # metrics, health
│   │   └── runner/  sandbox/     # platform runner, operator console, synthetic XTS venue
│   ├── src/                      # one CMake target per component
│   ├── tests/                    # 47 test suites (incl. the demo scenario)
│   ├── docs/
│   │   ├── adr/                  # architecture decision records 0001-0005
│   │   ├── architecture/         # system context, boundaries, state machines, broker adapters
│   │   ├── risk/                 # RMS invariants, risk-limit schema, rejection taxonomy
│   │   └── runbooks/             # kill switch & recovery, operator procedures, incident template
│   └── scripts/                  # verify_offline.ps1, scan_secrets.py, dependency checks
├── live-transport/               # Live transport + engines (CMake project, consumes core headers)
│   ├── include/live_transport/   # transports, gateway, dashboard, engines
│   ├── src/
│   ├── tools/                    # live_* executables (thin wiring over the libraries)
│   ├── tests/                    # 17 test suites (offline)
│   └── scripts/verify_transport.ps1
├── demo/                         # one-command offline demo (synthetic data)
├── docs/images/                  # architecture diagram, dashboard screenshot
├── .github/workflows/ci.yml      # build + test + secret scan on every push
├── scripts/build_all.ps1         # build + test both projects
├── requirements.md
└── LICENSE
```

---

## 12. Requirements and build

See [`requirements.md`](requirements.md) for the full list. In short:

- Windows 10/11 x64
- Visual Studio 2022 Build Tools (MSVC v143, C++20, Windows SDK)
- CMake ≥ 3.25 and Ninja
- Python ≥ 3.10 (optional; repo hygiene scripts only, standard library)

```powershell
# From a "x64 Native Tools Command Prompt for VS 2022" (or after running vcvars64.bat)
powershell -ExecutionPolicy Bypass -File scripts\build_all.ps1
```

Or build each project by hand:

```powershell
cd core
cmake --preset windows-msvc-debug
cmake --build --preset windows-msvc-debug
ctest --preset windows-msvc-debug

cd ..\live-transport              # uses ../core headers via the preset
cmake --preset windows-msvc-debug
cmake --build --preset windows-msvc-debug
ctest --preset windows-msvc-debug
```

All tests run offline. The `live_*` tools need broker credentials and endpoints
supplied through environment variables (see
`live-transport/include/live_transport/transport_config.hpp`). None are included.

---

## 13. Design decisions (ADRs)

| ADR | Decision |
|---|---|
| [0001](core/docs/adr/0001-agent-governance-and-safety.md) | Governance and safety: human gates, no secrets, no live access without approval |
| [0002](core/docs/adr/0002-build-reproducibility-and-dependency-policy.md) | Build reproducibility and a zero-third-party-dependency policy |
| [0003](core/docs/adr/0003-phase-5-architecture-and-broker-sandbox.md) | Phase 5: architecture and broker sandbox |
| [0004](core/docs/adr/0004-phase-6-architecture-wire-adapters-and-transport-ports.md) | Phase 6: wire adapters and transport ports (protocol logic in core, I/O behind ports) |
| [0005](core/docs/adr/0005-out-of-tree-live-transport-harness-architecture.md) | Live transport as a separate project consuming only core headers; hardening rules H1–H11 |

---

## 14. Limitations and further development

- **Windows only.** The live transport uses WinHTTP and the Windows WebSocket API.
  The core is portable C++20 but has only been built with MSVC.
- **Broker-specific adapters.** Dhan and Symphony XTS only. Other brokers need new
  adapters behind the same ports.
- **Strategy parameters are placeholders.** The engines show the structure, not a
  tuned strategy. Nothing here implies profitability.
- **Margin model.** The RMS margin check depends on broker-reported margin. The
  dashboard's Greeks, VaR and stress figures are model numbers for surveillance,
  not exchange margin.
- **Possible next steps:** a Linux transport (Boost.Beast or libcurl), a
  persistent order store with crash recovery tests, metrics export
  (Prometheus/OpenTelemetry), CI on GitHub Actions with the offline test suite,
  and portfolio-level SPAN-style margin estimation.

---

## License

MIT. See [LICENSE](LICENSE).
