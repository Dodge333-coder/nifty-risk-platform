# ADR-0005: Out-of-Tree Live Transport Harness: Build Boundary, Port Implementations, and Security Requirements

- **Status:** ACCEPTED (see Acceptance record). **This ADR authorizes no
  implementation.** It records an architecture boundary and requirements
  only; no harness code, repository, build target, or connection may be
  created under it.
- **Date:** 2026-10-02
- **Deciders:** Human Owner (approver); Claude Code (author);
  Google Antigravity (independent reviewer)
- **Ticket:** TPLAT-071 (architecture record; documents and one test file
  only; live impact NONE)
- **Binding constraint:** `LIMITED_LIVE` and `LIVE` remain **NO-GO / BLOCKED
  (fail closed)** under the signed TPLAT-044 record
  (not included in this export). Nothing in this
  ADR authorizes a socket, a name lookup, a TLS session, a credential read, a
  broker or XTS connection, a live market-data read, or any live order
  capability.

## Context

Phase 6 built three offline translation layers, each behind a transport
port with only in-memory mock implementations:

| Port | Header | Translation layer (target) | Ticket |
|---|---|---|---|
| `trading_platform::adapters::HttpTransportPort` | `include/trading_platform/adapters/http_transport_port.hpp` | Symphony XTS v2 REST (`adapter_xts_rest`) | TPLAT-061 |
| `trading_platform::adapters::SocketIoTransportPort` | `include/trading_platform/adapters/socketio_transport_port.hpp` | Symphony XTS v2 Socket.IO (`adapter_xts_socketio`) | TPLAT-062 |
| `trading_platform::adapters::DhanFeedTransportPort` | `include/trading_platform/adapters/dhan_feed_transport_port.hpp` | DhanHQ v2 market feed (`adapter_dhan_market_data`) | TPLAT-063 |

ADR-0004 E4 keeps the ADR-0003 A1-5 network-library rule global and says a
transport that opens a connection "would be built only after TPLAT-044,
outside the offline build, under its own ADR and human-approved ticket"
(broker-adapter spec section 7). Row TPLAT-071 of the pre-live track
(`docs/architecture/pre-live-hardening-and-prerequisites.md` section 8)
asks for that ADR as a record only: where such a transport would live, how
it would implement the ports without changing them, the security and
network requirements it must meet, how endpoints and credentials reach it,
and the gates that must come first. This is that record. It is written now
so that the boundary is fixed before anyone proposes code, not to start
the code.

Facts this ADR builds on:

- `scripts/check_dependency_direction.py` fails any target without a rule
  ("unknown target ... add a rule before introducing it") and any link edge
  to a library in `NETWORK_LIBRARIES` (`ws2_32`, `winhttp`, `wininet`,
  `websocket`, `ssl`, `curl`, and others), from any target, tests included.
  `scripts/verify_offline.ps1` runs it on the CMake graph of a fresh
  configure.
- The per-target source scans of `test_xts_rest_translator`,
  `test_xts_socketio_translator`, `test_dhan_market_data`,
  `test_xts_sandbox`, and `test_platform_runner` refuse network headers and
  calls in their targets' sources.
- The ports are polled or synchronous plain values: no callbacks, no
  threads, no blocking in `poll()`. `send()`, `open()`, `poll()`, and
  `close()` are `noexcept`; failures are values. The Socket.IO and DhanHQ
  ports leave framing, keep-alive, reconnection, and (for DhanHQ)
  authentication to the transport (TPLAT-062 Gate 0 B6; ADR-0004 E2-A1).
- No production composition root uses a real execution venue: in PAPER
  `platform_runner` uses the synthetic XTS v2 sandbox, and the two XTS
  translation layers are checked only at SELF_TEST against loopback mock
  transports (TPLAT-064 Gate 0 C4). An XTS `ExecutionPort` adapter built on
  the translation layers does not exist.

## Decision

Decision numbers are local to this ADR (H1-H11). They amend nothing in
ADR-0001 to ADR-0004: E3, E4, E5, and E8 of ADR-0004 apply unchanged, and
where this ADR is silent they govern.

### A. Build boundary

**H1. The harness lives in a separate repository, never in this one.** A
future live transport harness ("the harness") is built in its own
repository, outside the tree of this repository:

- No harness file is ever added to this repository: not as a directory, a
  git submodule, a CMake `add_subdirectory`, `FetchContent`, or
  `ExternalProject` source, a CMake option that switches it on, or a vendored
  copy.
- The dependency is one way. The harness consumes this repository's public
  headers and libraries at a pinned commit (a read-only checkout at a
  recorded commit hash); this repository never names, includes, links, or
  loads anything from the harness.
- The harness never patches, forks, or overrides a file of this
  repository. A change the harness needs in the core (a port, a translation
  layer, the composition root) is a ticket in this repository with its own
  Gate 0 and review (H3).
- Creating the harness repository, and any remote for it, is a Human Owner
  action (ADR-0001 section 7: remote operations) and is not authorized by
  this ADR.

**H2. How the offline build proves the boundary.** `verify_offline.ps1`
stays the proof for this repository, with these checks:

| Mechanism | What it proves | Where |
|---|---|---|
| Unknown-target rule | A harness target added to this build fails closed until it has a rule; this ADR adds none | `check_dependency_direction.py` `check()` |
| Network-library rule | No target, test, or adapter links `winhttp`, `ws2_32`, `websocket`, `ssl`, or any other `NETWORK_LIBRARIES` entry, in any spelling | `check_dependency_direction.py` `is_network_library()` and its self-tests |
| Per-target source scans | Translation layers, sandbox, and runner include no network header and call no network function | `test_xts_rest_translator`, `test_xts_socketio_translator`, `test_dhan_market_data`, `test_xts_sandbox`, `test_platform_runner` |
| Tree boundary checks (TPLAT-071) | No `.gitmodules`; no CMake file pulls an outside source (`FetchContent`, `ExternalProject`, an `add_subdirectory` outside `src/` and `tests`); no network header, `#pragma comment(lib`, or dynamic library load anywhere under `include/` or `src/` | `test_platform_runner` `test_source_scan` |
| Secret scan and hygiene | No credential or real `.env` file; the build changes no source file | `scan_secrets.py`, source-tree hygiene step |

The dependency checker is unchanged by this ADR; the tree checks only make
the proof stricter. The checker reads CMake link edges only: a library named
in a `#pragma comment(lib, ...)` or loaded at run time does not appear in
the graph, which is why the tree checks scan the sources for both.

The harness repository must run its own verification before every build:
this repository's `verify_offline.ps1` PASS at the pinned commit, unchanged;
then the harness build, in which only harness targets may link a network
library and the core targets' link edges equal those of the pinned commit.
The harness repository's own dependency and reproducibility policy (the
ADR-0002 equivalent) is decided by the ticket that creates it.

### B. Port implementations

**H3. The harness implements the three ports exactly as they are.** It
provides one concrete class per port, deriving from
`trading_platform::adapters::HttpTransportPort`,
`trading_platform::adapters::SocketIoTransportPort`, and
`trading_platform::adapters::DhanFeedTransportPort`, using only their
public headers. It changes no port signature, enumeration value, or
documented meaning. If a port proves insufficient (for example, no way to
abandon a `send()` in progress), the change is made in this repository
under ADR-0004 E2 with its own Gate 0, review, and tests, and the harness
follows; the harness never works around a port.

**H4. Port contracts the harness must keep.**

- **HTTP (`send`).** Synchronous and bounded by the send window (H6). It
  returns `TransportFailure::NOT_SENT` only for a refusal before the
  request is handed to the network stack (invalid or missing endpoint,
  missing credential, window already closed); every failure after that,
  including a timeout, a reset, and a TLS failure during the send, is
  `OUTCOME_UNKNOWN` (broker-adapter spec section 5.1; a timeout never
  implies "not sent"). A narrower mapping of pre-connection errors to
  `NOT_SENT` needs its own reviewed decision. The transport never retries a
  request, never follows a redirect, and never delivers a response to any
  call other than the one that sent its request.
- **Socket.IO and DhanHQ feed (`open`, `poll`, `close`).** `open()` returns
  `NOT_STARTED` only if nothing left the process. A network receive thread,
  if any, only decodes the connection protocol and enqueues frames into a
  bounded queue; `poll()` takes one frame from that queue and never waits
  (broker-adapter spec section 2.4). Frames are delivered in arrival order.
  Each lost connection yields exactly one `DISCONNECTED` frame, delivered
  after every frame of that connection and before any frame of a later
  one. A full queue closes the connection and yields `DISCONNECTED`; frames
  are never dropped silently. The transport owns the Engine.IO and
  Socket.IO packet protocol and, for the DhanHQ feed, the subscription
  request and connection authentication (ADR-0004 E2-A1).
- **All ports.** No member throws; failures are values. Nothing the
  transport receives is interpreted as trading data by the transport:
  parsing stays in the translation layers, on the caller's thread.

### C. Security and network requirements

**H5. TLS and certificate validation.** Every connection uses TLS; an
endpoint with any other scheme is refused before connecting
(`NOT_SENT` / `NOT_STARTED`).

- TLS 1.3, with TLS 1.2 as the minimum; SSL 3, TLS 1.0, and TLS 1.1 are
  disabled. The candidate stack is WinHTTP with the operating system's TLS
  provider (no third-party TLS library); TLS 1.3 depends on the Windows
  version, and the implementing ticket records the version it requires.
- The server certificate chain is validated against the Windows system
  trust store; the host name must match the certificate. No bundled or
  private trust store, and no option that ignores an unknown authority, a
  name mismatch, an expired or not-yet-valid certificate, or a wrong usage,
  is ever set, in any build or mode.
- Certificate revocation checking is on. A revocation status that cannot be
  determined fails the connection closed (hard fail).
- No proxy discovery: a proxy, if any, is injected configuration (H8).
  Automatic logon and credential prompts are disabled. Redirects are never
  followed.
- Certificate pinning is not decided here (open question 2).

**H6. Timeouts and send-window fencing.** Every operation is bounded by
injected limits: resolve, connect, TLS handshake, send, and receive
timeouts, and a total deadline per HTTP request (the send window). The
values are run-time configuration with ceilings set by the implementing
ticket; a missing or out-of-range value fails closed at start-up. When the
window closes, the request handle is closed, the call returns
`OUTCOME_UNKNOWN`, and anything that arrives later for that request is
discarded (the fence): no late response can reach a later call or be
mistaken for its answer. The orchestration engine, not the transport,
decides what an unknown outcome means (order to `RECONCILIATION_REQUIRED`
or a query; ADR-0003 and the order state machine).

**H7. Reconnection and backoff.** Only the stream transports reconnect.

- Backoff is exponential with jitter, from an injected base delay to an
  injected cap, with an injected maximum number of attempts. After the
  last attempt the transport stays disconnected until `open()` is called
  again.
- A reconnect never hides a disconnect: the `DISCONNECTED` frame (H4) is
  always delivered first, and the core's existing fail-closed rules apply
  (an execution-stream disconnect halts trading and needs the operator
  recovery of TPLAT-068; a market-data gap makes the instrument stale,
  TPLAT-032).
- A missing keep-alive within the injected window is a lost connection.
- No transport re-sends an order request, a cancel, or any other
  non-idempotent HTTP request, on reconnect or otherwise.

### D. Run-time injection and credentials

**H8. Endpoints are injected at run time (ADR-0004 E3).** Base URIs,
namespaces, event names, proxy settings, and every limit of H6 and H7 come
from the command line or the process environment of the harness at start-up
and are validated there: an absolute TLS URI with a non-empty host, no user
information, and no fragment. A missing, empty, or invalid value fails
closed before any connection. No broker host name, endpoint path, base URI,
or IP address is written in either repository, in source, tests, fixtures,
configuration templates, or documents; offline fixtures use RFC 2606
reserved names only.

**H9. Credentials are opaque handles (ADR-0004 E5).**

- Credentials are read at start-up from the process environment (the
  variable names of broker-adapter spec section 7), never from the command
  line (visible to other processes) and never from a file in either
  repository. Another source, for example the Windows credential store,
  needs its own decision.
- Each credential is held as an opaque, move-only value (as
  `adapters::OpaqueValue` in `xts_rest_translator.hpp`): no formatting or
  stream operator, never placed in error text, and wiped on destruction. The variable is removed from the process
  environment after it is read.
- Reading a real credential is a secret-handling action: Human only,
  agents excluded (ADR-0001 section 7).

**H10. Redaction in telemetry and logs.** Transport logs and telemetry use
an allow-list: the operation key, method, status code, failure kind, byte
counts, durations, connection and attempt numbers, and numeric error codes.
Never recorded: header values (all of them, not only known-sensitive ones),
request and response bodies, query strings, Socket.IO parameter values,
feed payloads, subscription contents, or credential material; a header is
logged as its name with `<redacted>`. Error text from the operating system
is reduced to its numeric code. Crash dumps that capture process memory are
disabled. Logs are written outside both repositories.

### E. Gate sequence and safety status

**H11. Mandatory sequence before any harness code may run against a real
endpoint.** All of the following, in order, each recorded with date,
confirming party, and evidence reference:

1. Pre-live hardening track complete: rows TPLAT-066 to TPLAT-071 COMPLETE
   on the project board.
2. DRYRUN-043-01 executed and signed by two different humans (Lead Operator
   and Independent Reviewer) in `docs/runbooks/operator-procedures.md`
   section 8.6, in a human-authorized commit (TPLAT-044 section 7 item 5).
3. Open questions Q01 to Q20 resolved and confirmed by the broker (and by a
   compliance advisor for Q11, Q14, and Q19), recorded in
   the open-questions register (TPLAT-044 section 7 items 1 and 3).
4. A dedicated authorization ticket for TPLAT-065 (1-lot canary) under
   ADR-0001 section 7, with human + compliance + broker confirmation.

Items 1 to 4 do not replace the TPLAT-044 record: every item of its
section 7, including certified broker sandbox testing (item 2), stays
binding as written, and the findings and items it lists (F2, F3, the Q03
cancel budget, and the rest of pre-live track section 3) each need their
own row. Writing harness code at all, even code that is never run, needs
its own ticket, Gate 0, author != reviewer from a different agent family
(execution adapters are critical, ADR-0001 section 3), and Human Owner
authorization, after this ADR is ACCEPTED.

**Safety status.** This ADR authorizes **no implementation**: no harness
repository, no transport code, no build target, no network library, no
credential handling, and no connection. `ReachableTradingState` keeps no
`LIMITED_LIVE` or `LIVE` value. `LIMITED_LIVE` and `LIVE` stay **NO-GO /
BLOCKED (fail closed)**; completing TPLAT-071 does not lift the NO-GO and
does not unblock TPLAT-065.

## Pre-live gate prerequisites

TPLAT-044 section 7 remains binding without change.

| TPLAT-044 section 7 prerequisite | Effect of this ADR |
|---|---|
| 1. Broker confirmation of all 20 open questions | Not met; H11 step 3 restates it |
| 2. Certified broker sandbox testing of an execution adapter | Not met; this ADR defines only the boundary a sandbox transport would sit behind (open question 1) |
| 3. Regulatory approval (Q11, Q14, Q19) | Not met; H11 step 3 |
| 4. Live-blocking safety controls | Unchanged by this ADR (TPLAT-052, 064, 067, 068) |
| 5. Human DRYRUN-043-01 execution and sign-off by two people | Not met; H11 step 2 |

## Consequences

### Positive

- The offline build cannot gain a network dependency by accident: the
  harness has no place in this tree, and the checker and tree checks fail
  closed if one appears.
- The ports are the whole contract. Translation layers, the engine, and
  their tests stay unchanged and keep running against mock transports.
- Fail-closed rules for timeouts, disconnects, and reconnects are written
  before any transport exists, matching the core's `OUTCOME_UNKNOWN`,
  disconnect, and staleness handling.

### Negative

- Two repositories must be kept in step; the pinned-commit rule and the
  harness's own verification add work to every core change the harness
  consumes.
- A blocking `send()` bounded by the send window stalls its caller for up
  to that window (open question 3).
- Hard-fail revocation checking can refuse connections when revocation
  information is unreachable; this is accepted as fail closed.

## Alternatives considered

1. **A harness directory in this repository, excluded from the default
   build by a CMake option.** Rejected: one option flip puts a network
   library in the offline build, and the checker would need an exemption,
   which weakens the global rule (ADR-0004 E4).
2. **A harness target in this build with a checker exemption.** Rejected
   for the same reason; ADR-0004 E4 makes the rule global without
   exceptions.
3. **A third-party HTTP, WebSocket, or TLS library.** Not chosen as the
   default: WinHTTP and the operating system's TLS provider use the system
   trust store and revocation checking and add no downloaded dependency. The
   implementing ticket may propose otherwise under its own review.
4. **Asynchronous, callback-based ports.** Rejected: it would change
   ports that the translation layers and their tests depend on, and the
   polled design keeps event order deterministic and replayable
   (broker-adapter spec section 2.4).

## Open questions

1. **Sandbox testing and the TPLAT-044 order.** TPLAT-044 section 7 forbids
   any broker connection until all five items are met, yet item 2
   (certified broker sandbox testing) needs a connection to a broker
   sandbox. How a sandbox connection is authorized is for the Human Owner
   and compliance to rule; this ADR does not decide it.
2. **Certificate pinning.** Pinning would add protection against a
   mis-issued certificate but breaks on the venue's certificate rotation.
   Left to the implementing ticket.
3. **Blocking `send()`.** The in-tree callers were tested only against
   mock transports that return at once. Whether the composition root needs
   a separate sending thread, or a port change (H3), is left to the
   implementing ticket.
4. **Harness repository policy.** Its owner, location, review rules,
   dependency policy, and verification script are decided by the ticket
   that creates it (H1, H2).

## Acceptance criteria

- [x] Decisions H1-H11 approved by the Human Owner.
- [x] Independent review by Google Antigravity returns no unresolved
      blocking findings (REV-TPLAT-071-01).
- [x] Human Owner authorizes the local commit of TPLAT-071 (committed at
      6077b07).

## Acceptance record

- Authored in TPLAT-071 by Claude Code on base `56d0709`.
- Ratified on 2026-10-02: Google Antigravity's independent review
  REV-TPLAT-071-01 approved TPLAT-071 with no unresolved blocking findings,
  and the Human Owner authorized the local commit `6077b07`. All three
  criteria are met. The status line was updated to ACCEPTED in Gate A
  housekeeping (2026-10-02).
- Acceptance records architecture policy only. It does not lift the
  TPLAT-044 NO-GO and does not authorize a harness, network access, broker
  contact, credentials, or live work. TPLAT-044 section 7 remains binding:
  `LIMITED_LIVE` and `LIVE` stay **NO-GO / BLOCKED (fail closed)**.
- Process note (GOV-DEV-002, 2026-10-03): Off-hours reachability drills
  DRILL-2026-10-03-01 and DRILL-2026-10-03-02 were executed by the Human
  Owner outside the H11 sequential order (prior to full Q01-Q20
  resolution) to empirically check network reachability and TLS handshake,
  and disclosed after the fact in TPLAT-076. Ratified in GOV-DEV-002 as a
  non-precedent retrospective exception. The drills opened reachability
  checks only; zero live order routing occurred, and LIMITED_LIVE and LIVE
  remain strictly NO-GO / BLOCKED fail-closed. At run time H11 items 3 and 4
  were not met, ADR-0005 open question 1 was not ruled, and no Gate 0 had
  been opened; the checks included one XTS session login, one read-only
  dealer order book query, and one feed subscription handshake
  (off-hours drill evidence record, section 2; not included in this export). This note does not satisfy or waive any H11 item or any
  TPLAT-044 section 7 prerequisite.
- Process note (TPLAT-078, 2026-10-03): Reconciles H11 with TPLAT-044
  Addendum 1 on the Human Owner's ruling (TPLAT-078 Gate 0). For the
  strictly bounded 1-lot options canary handshake drill (TPLAT-065) only:
  the Human Owner ruling waives external broker sandbox testing and accepts
  synthetic sandbox verification (TPLAT-054) and empirical reachability
  verification (TPLAT-076) alongside the binding envelope of TPLAT-044
  section 9.2; and H11 item 3 (Q01 to Q20 broker-confirmed) is not required
  before the canary tool runs, as TPLAT-044 section 9.1 paragraph 3 rules.
  H11 item 4 is unchanged: the canary still needs the TPLAT-065
  authorization ticket with human, compliance, and broker confirmation, and
  every other precondition in TPLAT-044 section 9.4. Full H11 item 3, and
  every item of TPLAT-044 section 7, remain binding before unrestricted LIVE
  trading. Live order routing remains strictly NO-GO / BLOCKED fail-closed
  outside this single bounded canary drill. This note authorizes no
  connection and no order.
