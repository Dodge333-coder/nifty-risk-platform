# ADR-0004: Phase 6 Architecture: Wire Adapter Isolation, Transport Ports, and Endpoint Policy

- **Status:** ACCEPTED (see Acceptance record).
- **Date:** 2026-10-02
- **Deciders:** Human Owner (approver); Claude Code (author);
  Google Antigravity (independent reviewer)
- **Ticket:** TPLAT-060 (docs and one test check only; live impact NONE)
- **Binding constraint:** `LIMITED_LIVE` and `LIVE` remain **NO-GO / BLOCKED
  (fail closed)** under the ratified TPLAT-044 decision record
  (not included in this export). Nothing in this
  ADR authorizes a live market-data read, a broker connection, credential
  handling, or any live order capability.

## Context

Phase 5 is committed: ADR-0003 and the Phase 5 rows (TPLAT-050, `f6759c2`),
the broker outreach pack (TPLAT-051, `1fab137`), the latch-aware send gate
(TPLAT-052, `8cb09b1`), the production orchestration engine (TPLAT-053,
`a7be544`), and the synthetic Symphony XTS v2 execution model (TPLAT-054,
`3427d69`; board reconciled at `f21ad1a`). ADR-0003 Addendum 1 makes Symphony
XTS v2 the sole execution venue and DhanHQ v2 a market data source only.

Gaps between Phase 5 and any later live proposal:

1. **No wire format.** ADR-0003 D13 forbade HTTP, WebSocket, Socket.IO, JSON,
   and binary wire-format parsers in Phase 5, because they would freeze
   unconfirmed schemas. Every Symphony XTS v2 endpoint, field, and status
   value in `docs/architecture/broker-adapters-dhan-xts.md` section 4 is still
   a hypothesis (`[H]`).
2. **Broker answers are missing.** All 20 items in
   the open-questions register remain
   `CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION`; the TPLAT-051 questionnaires
   have not been sent.
3. **Findings from the synthetic model** (TPLAT-054 handoff section 10):
   - **F1 (Q05, Q07):** if the venue gives one fill identifier per order (or
     reuses one), `orchestration::FillDeduplicator` suppresses the order's
     second genuine fill as a duplicate. The engine under-counts the fill
     quantity, stays in PAPER, and does not fail closed; only reconciliation
     detects the divergence.
   - **F2 (Q06):** a query visibility lag longer than `not_found_window`
     sends a working order to `RECONCILIATION_REQUIRED` (fail closed).
   - **F3 (Q08):** every `CANCEL_REJECTED` is mapped to "already filled"; a
     rejected cancel of a working order ends in `CANCEL_TIMEOUT` and halts
     trading (fail closed).
   - **Q03:** kill-switch cancels refused by a venue rate limit are reported
     as failures and need a manual `request_cancels()`.
4. **No composition root and no production `OperatorConsole`** (TPLAT-044
   section 7 item 4).

## Decision

Decision numbers are local to this ADR (E1-E8). Amendments to ADR-0003 take
effect only when this ADR is ACCEPTED; until then ADR-0003 D13, D14, and A1-5
stand unchanged.

### A. Wire-format translation (amends ADR-0003 D13)

**E1. Translation layers are authorized, offline only.** Wire-format
translation layers for the Symphony XTS v2 Interactive execution API (REST
requests and responses, and Socket.IO order and trade event payloads) may be
written in Phase 6. A translation layer maps the ports' types
(`domain::ExecutionRequest`, cancel and query requests) to transport request
values, and transport response values to `domain::OrderEvent` and query
answers. It does nothing else.

- Every field name, status value, and error code it reads or writes is a
  `[H]` hypothesis and cites its open question and questionnaire item, in the
  same way as the TPLAT-054 fixture flags.
- Parsing fails closed: a missing required field, an unknown status value, a
  malformed or out-of-range number, or a schema mismatch produces no
  `domain::OrderEvent` and is reported as a failure (broker-adapter spec
  sections 5.2 and 5.3). Nothing is guessed.
- A translation layer performs no I/O, reads no ambient time (time comes
  only from an injected `domain::Clock`), and uses runtime checks only (no
  `assert`), as for `domain`, `rms`, `audit`, `replay`, the simulated matcher,
  `orchestration`, and `xts_sandbox`.
- D13's concern stands: the translated schemas are hypotheses until the
  broker confirms them. A confirmed answer changes a cited `[H]` item; it
  never silently changes behaviour.

**E2. Transport ports.** Translation layers reach a venue only through two
abstract interfaces, `HttpTransportPort` and `SocketIoTransportPort`. Their
values are opaque to the transport: an operation key, injected endpoint
configuration, header and body values, and a status. The exact signatures,
the target that holds the interfaces, and its dependency rule are decided in
the TPLAT-061 and TPLAT-062 Gate 0s, subject to the dependency checker.

- 100% of offline unit tests run against in-memory mock transports. No test
  opens a socket, resolves a name, or reads a credential.
- Only tests and a future composition root may provide a transport.

### B. Endpoint, host, and credential policy (amends ADR-0003 A1-5 and D14)

**E3. Nothing broker-specific is hard-coded.** No broker endpoint path, base
URI, IP address, host name, or credential is written in production source
code, scan patterns, tests, offline fixtures, or new documentation.

- Existing records are left as written: the TPLAT-034 hypotheses in
  `docs/architecture/broker-adapters-dhan-xts.md` sections 3 and 4 and in
  the open-questions register name candidate DhanHQ v2 URLs and
  Symphony XTS v2 paths as `[H]` items. No code or test reads them. Whether
  to remove them is left to a later gate; Phase 6 tickets do not copy them.

- Endpoint paths and target URIs are injected through runtime configuration
  structs, filled at run time (for example from environment variables named
  in broker-adapter spec section 7). A missing or empty value fails closed.
- Offline test fixtures use only RFC 2606 reserved names (`.test`,
  `.invalid`, `.example`). `scripts/scan_secrets.py` and the per-target
  source scans keep using generic patterns only.

**E4. The network-library rule is unchanged.** The ADR-0003 A1-5 rule stays
global: no target in the offline build links a network library, and
`scripts/verify_offline.ps1` keeps enforcing it through
`scripts/check_dependency_direction.py`. A transport implementation that
opens a connection is not authorized by this ADR. Per broker-adapter spec
section 7 it would be built only after TPLAT-044, outside the offline build,
under its own ADR and human-approved ticket.

**E5. Credentials are opaque and never read offline.** A translation layer
may model a credential-bearing request (for example session authentication)
only as opaque values passed in by its caller. Those values are never
logged, journaled, or placed in exception or error text (broker-adapter spec
section 7 redaction). Offline tests use synthetic placeholders accepted by
the secret scanner. Reading a real credential, from the environment or
anywhere else, is live work and stays blocked by TPLAT-044 section 7.

### C. Findings policy

**E6. F1 is an architectural blocker for live order routing.** No live order
may be routed until F1 is resolved by one of:

- broker confirmation (Q05, Q07) that Symphony XTS v2 gives a unique
  identifier per fill, recorded in the open-questions register with date, confirming
  party, and evidence; or
- a ratified change to the ADR-0003 D2 de-duplication key, made under a
  CRITICAL ticket with author != reviewer from a different agent family
  (ADR-0001 section 3).

Until then a translation layer passes the venue's fill identifier through
unchanged and never invents one; a fill without an identifier keeps the D2
fallback (not applied; `RECONCILIATION_REQUIRED`). F2, F3, and the Q03
cancel budget are recorded as open; each needs a decision before live, and
none is decided here.

**E6 status (TPLAT-069): F1 resolved via ADR-0003 Addendum 2** (second path
above; resolution takes effect when that addendum is ratified). The Human
Owner chose the D2 change only: no broker answer exists, and Q05 and Q07
stay `CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION`. The de-duplication memory
now keeps each identifier's terms (event type, quantity, price); a fill
that reuses a seen identifier with other terms is a
`FillDisposition::CONFLICT`, never a duplicate: it is not applied, the order
moves to `RECONCILIATION_REQUIRED`, and trading fails closed to `HALTED`.
An exact redelivery is still suppressed. Residual (Addendum 2, A2-4): two
genuine executions with the same identifier and identical terms remain
indistinguishable from a redelivery; reconciliation stays the check for
them. The translation-layer rule in the paragraph above is unchanged. F2,
F3, and the Q03 cancel budget stay open. Resolving F1 does not lift the
NO-GO (E8).

### D. Governance (TPLAT-060)

**E7. Phase 6 board rows.** TPLAT-060 registers TPLAT-060 to TPLAT-065 on
the project board:

| Row | Scope | Initial state |
|---|---|---|
| TPLAT-060 | Governance, this ADR, ADR-0003 Addendum 1 ratification | IN_REVIEW |
| TPLAT-061 | Offline Symphony XTS REST translation layer (E1-E3, E5) | TODO |
| TPLAT-062 | Offline Symphony XTS Socket.IO translation layer (E1-E3, E5) | TODO |
| TPLAT-063 | Market data feed adapter (offline; DhanHQ v2 is market data only) | TODO |
| TPLAT-064 | Platform composition runner and operator console (offline) | TODO |
| TPLAT-065 | 1-lot canary live handshake gate | BLOCKED |

- Rows 061-064 stay `TODO` until this ADR is ACCEPTED and each has its own
  Gate 0, owner, reviewer, and human-authorized commit. Their live impact is
  NONE.
- TPLAT-065 is `BLOCKED` until every TPLAT-044 section 7 prerequisite is met
  and recorded, F1 is resolved (E6), and a dedicated human-approved ticket
  with human + compliance + broker confirmation exists (ADR-0001 section 7).
  Its board row records no live capability; any live impact is set only by
  that ticket.
- `ReachableTradingState` keeps no `LIMITED_LIVE` or `LIVE` value; no Phase 6
  row 060-064 adds a code path to either mode.

**E8. The NO-GO is reaffirmed.** Completing Phase 6 rows 060-064 does not
lift the TPLAT-044 NO-GO.

## Pre-live gate prerequisites

TPLAT-044 section 7 remains binding without change. Mapping of Phase 6 to the
five prerequisites:

| TPLAT-044 section 7 prerequisite | Phase 6 effect |
|---|---|
| 1. Broker confirmation of all 20 open questions | Not met. The TPLAT-051 questionnaires are not sent; translation layers cite the questions as `[H]` |
| 2. Certified broker sandbox testing of an execution adapter | Not met. Rows 061-062 are offline against mock transports; certified testing needs a broker sandbox and a separate human-approved ticket |
| 3. Regulatory approval (Q11, Q14, Q19) | Not addressed by Phase 6 rows 060-064 |
| 4. Live-blocking safety controls | Partly: TPLAT-052 covers approved-but-unsent requests; TPLAT-064 is the candidate row for an `OperatorConsole` with a recovery path; monotonic journal time after a clock jump has no row yet |
| 5. Human DRYRUN-043-01 execution and sign-off by two people | Not addressed by Phase 6 rows 060-064 |

## Consequences

### Positive

- XTS schema hypotheses can be exercised offline, fail closed, before any
  broker contact, with every field traced to an open question.
- Endpoint and credential isolation is a written rule for every Phase 6
  ticket, not a per-ticket convention.
- F1 is recorded as a named blocker instead of a handoff note.

### Negative

- Translation code is written against unconfirmed schemas; broker answers
  will force rework (the risk D13 avoided).
- Injected endpoint configuration adds a fail-closed configuration path that
  must be validated and tested.
- No Phase 6 row 060-064 closes TPLAT-044 section 7 items 1, 2, 3, or 5.

## Alternatives considered

1. **Keep D13 until the broker answers.** Not chosen: the Human Owner asked
   for offline translation layers now; E1's citation and fail-closed rules
   limit the schema-freezing risk.
2. **Endpoint paths as source constants.** Rejected (E3): they would put
   unconfirmed, broker-specific paths in the repository and the scans.
3. **A real transport in the offline build.** Rejected (E4): it breaks the
   offline build and the global network-library rule.
4. **Change the de-duplication key now.** Rejected for this ticket (E6): a
   CRITICAL contract change belongs to its own ticket, after Q05 and Q07.

## Acceptance criteria

- [x] Decisions E1-E8 approved by the Human Owner (TPLAT-060 gate,
      2026-10-02).
- [x] Independent review by Google Antigravity returns no unresolved
      blocking findings (REV-TPLAT-060-01, 2026-10-02).
- [x] Human Owner authorizes the local commit of TPLAT-060 (committed at
      `acd98dd`).

## Acceptance record

- Authored in TPLAT-060 by Claude Code on base `f21ad1a`.
- The ADR is ratified when the two open acceptance criteria above are met;
  until then it is PROPOSED and no Phase 6 implementation ticket may cite it
  as accepted.
- Acceptance would record architecture policy only. It does not lift the
  TPLAT-044 NO-GO and does not authorize network access, broker contact,
  credentials, or live work.
- Ratified on 2026-10-02: Google Antigravity's independent review
  REV-TPLAT-060-01 approved TPLAT-060 with no unresolved blocking findings,
  and Human Owner authorized local commit `acd98dd`. Both open criteria are
  met.
- Acceptance records architecture policy only. TPLAT-044 section 7 remains
  binding: `LIMITED_LIVE` and `LIVE` stay NO-GO / BLOCKED fail closed.

## Addendum 1: DhanHQ v2 Market-Data Feed Translation (TPLAT-063)

- **Status:** ACCEPTED (see Addendum acceptance record). The status line at
  the top of this ADR stays ACCEPTED for E1-E8 as ratified.
- **Date:** 2026-10-02
- **Ticket:** TPLAT-063 (offline market-data adapter; live impact NONE)
- **Deciders:** Human Owner (approver); Claude Code (author);
  Google Antigravity (independent reviewer)

### Context

E1 authorizes offline translation layers for the Symphony XTS v2
Interactive execution API only, and E2 names two transport ports
(`HttpTransportPort`, `SocketIoTransportPort`). ADR-0003 D13 therefore still
forbids a binary wire-format parser for any other feed. Board row TPLAT-063,
registered by E7, expects "DhanHQ v2 market-data translation behind
`MarketDataPort`; recorded or mock input only; no live read", which E1 and E2
do not cover as written. The Human Owner chose to record this addendum in
the TPLAT-063 gate (2026-10-02) instead of leaving the gap as a deviation.

### Decisions

**E1-A1. Offline market-feed translation is authorized.** E1 extends to the
DhanHQ v2 market feed (market data only; ADR-0003 Addendum 1): binary feed
packets may be decoded into `domain::MarketEvent` observations that enter
the platform only through `MarketDataPort`, where the TPLAT-032 sequence and
staleness rules apply. Every E1 rule applies unchanged: each packet code,
size, offset, and encoding is an `[H]` hypothesis citing its open questions
(Q04, Q17) and questionnaire item (DHN-29); decoding fails closed (a wrong
length, an unknown code, or an invalid value is refused or flagged invalid,
never guessed); no I/O, no ambient time, no `assert`.

**E2-A1. A third transport port, `DhanFeedTransportPort`.** It has the same
shape as the E2 ports: plain polled values (connection opened, one binary
packet, keep-alive, connection lost), no callbacks, threads, or blocking.
100% of offline tests use in-memory mock transports; only tests and a future
composition root may provide one. The port carries no credential:
authenticating a feed connection is the transport's job and stays live work
(E5; TPLAT-044 section 7).

**E3, E4, E5, and E8 apply unchanged.** No venue host, path, or credential is
written in code, tests, fixtures, or new documentation; no target links a
network library; no live market-data read, broker connection, or recording
of live data is authorized (recording also waits for Q17 and DHN-27).

### Acceptance criteria

- [x] Human Owner approves this addendum (TPLAT-063 gate, 2026-10-02).
- [x] Independent review by Google Antigravity returns no unresolved
      blocking findings (REV-TPLAT-063-01, 2026-10-02).
- [x] Human Owner authorizes the local commit of TPLAT-063 (committed at
      `eeba5c4`).

### Addendum acceptance record

- Authored in TPLAT-063 by Claude Code on base `a84fe31`.
- Decisions E1-A1 and E2-A1 were approved by the Human Owner in the
  TPLAT-063 gate.
- Ratified on 2026-10-02: Google Antigravity's independent review
  REV-TPLAT-063-01 approved TPLAT-063 (APPROVE_FOR_STAGING) with no
  unresolved blocking findings, and the Human Owner authorized the local
  commit `eeba5c4`. Both open criteria are met. The status line was updated
  to ACCEPTED in TPLAT-064, under the TPLAT-064 Gate 0 rulings (2026-10-02).
- Acceptance records architecture policy only. TPLAT-044 section 7 remains
  binding: `LIMITED_LIVE` and `LIVE` stay **NO-GO / BLOCKED (fail closed)**.
  This addendum does not authorize a market-data connection, a broker
  connection, credentials, or live work.

## Addendum 2: Symphony XTS Market Data API Translation (TPLAT-084)

- **Status:** ACCEPTED (TPLAT-084 committed as `b9f4178`; recorded in the
  TPLAT-085 housekeeping). The status line at the top of this ADR stays
  ACCEPTED for E1-E8 and Addendum 1 as ratified.
- **Date:** 2026-10-06
- **Ticket:** TPLAT-084 (documentation and test pins only; live impact NONE)
- **Deciders:** Human Owner (approver); Claude Code (author);
  Google Antigravity (independent reviewer)

### Context

ADR-0003 Addendum 1 and the Context of this ADR make the Symphony XTS
Interactive API the sole execution venue and DhanHQ v2 a market-data source
only; TPLAT-075 recorded that DhanHQ is the only market-data source. E1 and
Addendum 1 authorize offline translation for the XTS Interactive API and the
DhanHQ v2 feed only. The Symphony XTS **Market Data API** (R-XTS-M) is a
separate API with its own application keys and session. It publishes a
binary feed: each Socket.IO event carries its packets as binary attachments,
not as JSON text, and `SocketIoFrame` (E2) carries text only.

The XTS API change log for releases 1.160 to 1.162 (2026-02-01) describes two
price encodings of the binary touchline (1501) and market depth (1502)
messages: an older build that sends prices as IEEE 754 binary64, and a newer
build that sends them as 32-bit integers to be divided by a per-segment price
divisor (100 for the derivatives segment). The message version field is the
same (4) in both builds, so a packet cannot say which build produced it.

A read-only measurement made outside both repositories on 2026-10-06 (the
last five minutes of the session) found the XTS feed about as fast as DhanHQ
for best bid and offer (each feed first about half the time) and slower for
trades, with 5 depth levels against DhanHQ's 20. The Human Owner chose to add
the XTS Market Data API as a second, read-only source (TPLAT-084 gate,
2026-10-06) and to record that choice here instead of as a deviation.

### Decisions

**E1-A2. Offline XTS market-data translation is authorized.** E1 extends to
the XTS Market Data API binary feed: touchline (1501) and market depth (1502)
packets may be decoded into `domain::MarketEvent` observations that enter the
platform only through `MarketDataPort`, where the TPLAT-032 sequence and
staleness rules apply. Other message codes are counted and never decoded
until a ticket adds them. Every E1 rule applies unchanged: each message code,
size, offset, and encoding is an `[H]` hypothesis citing its open questions
and evidence; decoding fails closed (a wrong length, an unknown code, or an
invalid value is refused or flagged invalid, never guessed); no I/O, no
ambient time, no `assert`. The price encoding (binary64 or integer with
divisor) and the divisors are injected configuration and are never inferred
from a packet; a packet whose length does not match the configured
encoding's layout is refused.

**E2-A2. Binary attachments on the Socket.IO port.** `SocketIoTransportPort`
may deliver the binary attachments of an event, in order, with the event.
The change is additive; its exact form is decided in TPLAT-085's Gate 0 under
E2. The transport reassembles a Socket.IO binary event from its packets
(ADR-0005 H4: the transport owns the packet protocol) and never interprets
an attachment. Existing translators that read text payloads are unchanged.

**A2-3. Venue roles.**

| Role | Venue | Notes |
|---|---|---|
| Execution | Symphony XTS Interactive API | Sole execution venue (unchanged) |
| Primary market data | DhanHQ v2 feed | Unchanged; never receives an order |
| Secondary market data | Symphony XTS Market Data API | Read-only: redundancy, first-arrival best bid and offer, the broker's view of prices |

The market-data path never sends an order, a cancel, or a modification, and
never reads account data; it shares no session or credential with the
Interactive API. **Failover:** XTS market data may be the only live source
for an instrument while DhanHQ data for it is stale. TPLAT-086 implements
this behind an injected switch whose default is off; with the switch off, an
instrument whose DhanHQ data is stale is stale, whatever XTS reports.

**E3, E4, E5, and E8 apply unchanged.** No venue host, path (including the
market-data path prefix), or credential is written in code, tests,
fixtures, or documentation; no core target links a network library; reading
a credential is Human only; no live market-data read is authorized by this
addendum. Offline fixtures may include sanitized slices of recorded binary
packets (message codes, instrument identifiers, prices, sizes, times) next
to synthetic packets; a slice never contains a host, a key, a token, a
client code, or a frame header that carries one.

**Broker confirmation (Q21).** Written confirmation that API market-data
access is permitted for the account is recorded as open question Q21. Q21
does not block the offline tickets TPLAT-085 to TPLAT-087; it blocks
TPLAT-088 (the run gate for the first real XTS market-data connection).

### Acceptance criteria

- [x] Human Owner approves this addendum (TPLAT-084 gate, 2026-10-06).
- [x] Human Owner authorizes the local commit of TPLAT-084 (committed by the
  Human Owner as `b9f4178`, 2026-10-06).

### Addendum acceptance record

- Authored in TPLAT-084 by Claude Code on base `ef27256`.
- Decisions E1-A2, E2-A2, and A2-3 (including the failover rule and the
  fixture rule) were approved by the Human Owner in the TPLAT-084 gate
  (2026-10-06). Under the Human Owner's fast-track authorization of the same
  date, no separate pre-commit review report is required for TPLAT-084.
- TPLAT-084 committed by the Human Owner as `b9f4178` (2026-10-06); status
  set to ACCEPTED in the TPLAT-085 housekeeping. The exact form of E2-A2 was
  decided in the TPLAT-085 Gate 0: `SocketIoFrame` gains `attachments`, the
  binary attachments of the event in order, as its last member.
- Acceptance records architecture policy only. TPLAT-044 section 7 remains
  binding: `LIMITED_LIVE` and `LIVE` stay **NO-GO / BLOCKED (fail closed)**.
  This addendum does not authorize a market-data connection, a broker
  connection, credentials, or live work.
