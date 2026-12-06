# ADR-0003: Phase 5 Architecture and Offline Broker Sandbox

- **Status:** ACCEPTED (see Acceptance record).
- **Date:** 2026-10-01
- **Deciders:** Human Owner (approver); Claude Code (author);
  Google Antigravity (independent reviewer)
- **Ticket:** TPLAT-050 (docs only; live impact NONE)
- **Binding constraint:** `LIMITED_LIVE` and `LIVE` remain **NO-GO / BLOCKED
  (fail closed)** under the ratified TPLAT-044 decision record
  (not included in this export). Nothing in this
  ADR authorizes a live market-data read, a broker connection, credential
  handling, or any live order capability.

## Context

Phases 0-4 are committed (HEAD `f8bb777` at authoring). The platform has a
deterministic core (domain contracts, order and trading state machines, RMS,
hash-chained journal, replay), a scriptable execution adapter
(`SimulatedMatcher`, TPLAT-023/031), a recorded market-data source
(TPLAT-032), reconciliation (TPLAT-033), an offline kill switch (TPLAT-040),
read-only observability (TPLAT-041), and a SHADOW rehearsal runner
(TPLAT-042).

Gaps that Phase 5 must close before any live work can even be proposed:

1. **No production orchestration.** Event de-duplication, send and cancel
   timeouts, and the mapping from venue query answers to order-state-machine
   events exist only in the TPLAT-031 test driver (TPLAT-031 handoff
   section 10 item 1).
2. **Duplicate fills double-count.** `domain::OrderStateMachine` applies fills
   incrementally (`OrderInput::fill_quantity`), and `domain::OrderEvent` has
   no fill identity. A forwarded duplicate fill is applied twice; nothing in
   production code prevents it.
3. **Approved-but-unsent requests are not blocked by the kill-switch latch**
   (TPLAT-040 open item; TPLAT-044 section 5.2; TPLAT-031 decision D14).
   `KillSwitchController::register_working_order` refuses registration while
   the latch is set, but nothing stops an `ExecutionRequest` approved before
   the trip from reaching `ExecutionPort::submit()`.
4. **No broker model.** The DhanHQ v2 and Symphony XTS v2 behaviours in
   `docs/architecture/broker-adapters-dhan-xts.md` are hypotheses (`[H]`);
   all 20 items in the open-questions register remain
   `CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION`.

## Decision

Decision numbers follow the Phase 5 decision list approved in the TPLAT-050
Gate 0. D16-D18 (broker outreach pack) were approved in the same gate and are
carried by TPLAT-051; they are not architecture and are not recorded here.

### A. Production orchestration (TPLAT-053)

**D1. A dedicated `orchestration` library.** A new STATIC target
`orchestration` holds the production event-handling path. Its permitted
direct dependencies are `domain_contracts`, `execution_api`, `audit_api`, and
`kill_switch`. It performs no I/O and reads no ambient time: time comes only
from an injected `domain::Clock`; checked arithmetic; fail closed; runtime
checks only (no `assert`), as for `domain`, `rms`, `audit`, `replay`, and the
simulated matcher.

- Today `scripts/check_dependency_direction.py` maps `orchestration` to
  `ANY`, because `component-boundaries.md` section 2 describes orchestration
  as the composition root that wires everything via DI. TPLAT-053 replaces
  that entry with the restricted set above and adds checker self-tests. Any
  further edge (for example to `reconciliation` or `rms`) needs explicit
  approval in the TPLAT-053 Gate 0.
- `shadow_runner` (TPLAT-042) is unchanged by this decision.

**D2. Fill de-duplication by venue fill identity.** Every fill event carries
a venue fill/execution identifier. Orchestration forwards a fill to the order
state machine only if its identifier has not been seen for that order.

- This requires a new optional field on `domain::OrderEvent`
  (`include/trading_platform/domain/contracts.hpp`), a CRITICAL domain
  contract change made inside TPLAT-053 under its own review.
- **Fallback:** a fill without an identifier is never guessed at. It is not
  applied; the order is moved to `RECONCILIATION_REQUIRED` and resolved by
  query and reconciliation.
- Rejected: switching the order state machine to cumulative fill reporting
  (changes the semantics of a CRITICAL, fully tested component); keying on
  (venue order ID, event type, quantity, venue time) (two identical genuine
  partial fills would be merged).
- Whether DhanHQ v2 or Symphony XTS v2 provides a unique fill identifier is
  `CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION` (TPLAT-051).

**D3. De-dup memory.** Seen identifiers are kept per order until the order is
terminal **and** reconciled, with a bounded per-order capacity (exceeding it
fails closed to `RECONCILIATION_REQUIRED`). After a restart the set is
rebuilt from the journal; a rebuild that does not match the journal fails
closed to `RECONCILIATION_REQUIRED`.

**D4. Journaling of duplicates.** Every received execution event is journaled
as received, before de-duplication. A suppressed duplicate is journaled as a
separate `DUPLICATE_SUPPRESSED` record. Replay must reproduce the same
suppression decisions. The record type is a new audit event type or payload
kind, defined in TPLAT-053.

**D5. Timeout policy.** Send-acknowledgement, cancel-acknowledgement, and
query-response windows come from configuration, never from constants in
code. The configuration is checksummed and versioned: either an extension of
the hashed `RiskConfig` or a separate checksummed `OrchestrationConfig`
(chosen in the TPLAT-053 Gate 0). Expiry maps to the existing
order-state-machine events: send window to `SEND_OUTCOME_UNKNOWN`, cancel
window to `CANCEL_TIMEOUT`; both are followed by a query. Window values
depend on broker latency and rate limits (Q03, Q06) and stay unconfirmed.

**D6. Authoritative query resolution.** A query answer may move an order only
along the documented `QUERY_FOUND_WORKING`, `QUERY_FOUND_PARTIALLY_FILLED`,
`QUERY_FOUND_FILLED`, `QUERY_FOUND_REJECTED`, `QUERY_NOT_FOUND`, and
`QUERY_UNAVAILABLE` rows of `order-state-machine.md`. An answer that
contradicts local state goes to `RECONCILIATION_REQUIRED` and, as in
TPLAT-033, trading resumes only after reconciliation MATCH **and** a human
enable. Query retry count and backoff come from configuration; when retries
are exhausted the trading state machine goes to `HALTED`.

**D7. Out-of-order and late events are applied on arrival.** No reordering
buffer. The order state machine already fails closed on an event with no
table row. A reordering design would need a venue sequence number, which is
unconfirmed (Q07).

**D8. The TPLAT-031 test driver is a specification, not a library.** Its
U1-U5 scenarios become acceptance tests run against `orchestration`. Driver
code is not copied into production.

### B. Kill-switch protection for approved-but-unsent requests (TPLAT-052)

**D9. A latch-aware send gate plus a latch epoch.**

- (b) A send gate wraps `execution::ExecutionPort` and is the **only**
  production caller of `submit()`. A dependency-checker rule and a source
  scan (the same pattern as the `ExecutionRequest` issuer scan in
  `rms_test`) enforce that.
- (c) Each `ExecutionRequest` carries the kill-switch latch epoch current at
  RMS issuance. The epoch advances on every trip. The gate refuses a request
  whose epoch is not the current one, and refuses every request while the
  latch is set.
- Rejected on its own: (a) a latch check in orchestration immediately before
  `submit()`, which leaves a window between the check and the call.
- (c) changes `domain::ExecutionRequest` and RMS issuance (`RiskInputs`
  gains the epoch next to `kill_switch_active`). Both are CRITICAL; TPLAT-052
  makes them under author != reviewer from a different agent family
  (ADR-0001 section 3). The target that hosts the gate (inside
  `kill_switch` or a new target) is decided in the TPLAT-052 Gate 0, subject
  to the dependency rules.

**D10. Blocked requests are journaled and never re-sent.** Each refused
request is journaled as `BLOCKED_BY_KILL_SWITCH`. A blocked request is never
sent after a reset; the strategy must produce a new intent and RMS must issue
a new request.

**D11. In-flight requests at trip time.** A request accepted by the port but
not yet acknowledged when the latch trips is treated as
`SEND_OUTCOME_UNKNOWN`: query, then cancel if the venue holds it working.
This extends the TPLAT-040 cancel path; `CancelSummary` reports these
orders separately.

### C. Offline synthetic broker sandbox (TPLAT-054)

**D12. Two synthetic venue models behind `ExecutionPort`.**
`SyntheticDhanV2` and `SyntheticXtsV2` are built on `SimulatedMatcher` and
implement `execution::ExecutionPort` only.

- Every `[P]` platform rule in `broker-adapters-dhan-xts.md` is binding on
  the models.
- Every `[H]` broker behaviour is modelled only as a switchable fixture flag
  labelled `UNCONFIRMED`, citing its open-question ID. Tests must pass with
  each flag in each position that the open question leaves possible, or the
  combination must fail closed.
- The models are not a broker's certified sandbox and do not satisfy
  TPLAT-044 section 7 item 2.

**D13. Semantic events only.** The sandboxes exchange `domain::OrderEvent`
and the port's existing types. No HTTP, WebSocket, Socket.IO, JSON, or binary
wire-format parsers are written in Phase 5, because they would freeze
unconfirmed schemas.

**D14. Isolation proof.** A dependency-checker rule fails if any sandbox
target links a networking library (for example `ws2_32`, `winhttp`,
`wininet`). A source scan fails on broker host names, endpoint paths, or
credential-shaped strings in sandbox sources and fixtures, in addition to
`scripts/scan_secrets.py`.

### D. Governance (TPLAT-050)

**D15. Phase 5 board rows and this ADR come first.** TPLAT-050 registers
TPLAT-050 to TPLAT-054 on the project board and records this ADR. No
Phase 5 code is written under TPLAT-050.

- `ReachableTradingState` keeps no `LIMITED_LIVE` or `LIVE` value; no Phase 5
  ticket adds a code path to either mode.
- Each Phase 5 implementation ticket needs its own Gate 0, owner, reviewer,
  and human-authorized commit.

## Pre-live gate prerequisites

TPLAT-044 section 7 remains binding without change. Completing Phase 5 does
not lift the NO-GO. Mapping of Phase 5 to the five prerequisites:

| TPLAT-044 section 7 prerequisite | Phase 5 effect |
|---|---|
| 1. Broker confirmation of all 20 open questions | TPLAT-051 prepares the questionnaires only; answers must come from the confirming parties, recorded with date and evidence |
| 2. Certified broker sandbox testing of an execution adapter | **Not met by TPLAT-054.** The synthetic models are offline and unconfirmed; certified testing needs a broker sandbox and a separate human-approved ticket |
| 3. Regulatory approval (Q11, Q14, Q19) | Not addressed by Phase 5 |
| 4. Live-blocking safety controls | Partly: TPLAT-052 covers approved-but-unsent requests. No Phase 5 row covers a production `OperatorConsole` with a recovery path or monotonic journal time after a clock jump |
| 5. Human DRYRUN-043-01 execution and sign-off by two people | Not addressed by Phase 5 |

A code path to `LIMITED_LIVE` still requires a dedicated, human-approved
ticket with human + compliance + broker confirmation (ADR-0001 section 7),
after all five prerequisites are met and recorded.

## Consequences

### Positive

- The duplicate-fill gap, the kill-switch send gap, and the missing
  production event path each get a named owner ticket with a fixed design.
- Broker behaviour can be exercised offline without asserting it as fact.
- Dependency and isolation rules are enforced by the existing checker and
  scans rather than by convention.

### Negative

- D2 and D9(c) change `contracts.hpp` and RMS issuance, both CRITICAL; every
  existing suite that builds these types must be updated and re-reviewed.
- D2's fallback means a broker without unique fill identifiers can never
  trade through this platform without a further design decision.
- D7 accepts that some benign reorderings will go to
  `RECONCILIATION_REQUIRED` and need human recovery.

## Alternatives considered

1. **Extend `shadow_runner` into production orchestration.** Rejected: it
   mixes rehearsal with the production path and already depends on many
   components.
2. **Cumulative fills in the order state machine.** Rejected (D2).
3. **Latch check before `submit()` only.** Rejected (D9).
4. **Write broker wire-format adapters now.** Rejected (D13): all 20 open
   questions are unconfirmed.

## Acceptance criteria

- [x] Decisions D1-D15 approved by the Human Owner (TPLAT-050 Gate 0,
      2026-10-01).
- [x] Independent review by Google Antigravity returns no unresolved
      blocking findings (REV-TPLAT-050-01, 2026-10-01).
- [x] Human Owner authorizes the local commit of TPLAT-050 (committed at
      `f6759c2`).

## Acceptance record

- Authored in TPLAT-050 by Claude Code on base `f8bb777`.
- The decisions were approved by the Human Owner in the TPLAT-050 Gate 0.
- The ADR is ratified when the two open acceptance criteria above are met;
  until then it is a reviewed draft and no Phase 5 implementation ticket may
  cite it as accepted.
- Ratified on 2026-10-01: Google Antigravity's independent review
  REV-TPLAT-050-01 approved TPLAT-050 with no unresolved blocking findings,
  and the Human Owner authorized the local commit `f6759c2`. Both open
  criteria are met. The status line was updated to ACCEPTED in TPLAT-051,
  under the Human Owner's TPLAT-051 Gate 0.
- Acceptance records architecture policy only. It does not lift the
  TPLAT-044 NO-GO and does not authorize network access, broker contact,
  credentials, or live work.

## Addendum 1: Execution Venue Scope Optimization (Symphony XTS Exclusive Execution)

- **Status:** ACCEPTED (see Addendum acceptance record). The status line at
  the top of this ADR stays ACCEPTED for D1-D15 as ratified.
- **Date:** 2026-10-01
- **Ticket:** TPLAT-054 (live impact NONE)
- **Deciders:** Human Owner (approver); Claude Code (author);
  Google Antigravity (independent reviewer)

### Context

D12 and board row TPLAT-054 named two synthetic venue models, `SyntheticDhanV2`
and `SyntheticXtsV2`. The Human Owner has since limited the execution scope:
DhanHQ v2 supplies market data only and never receives an order, so a
synthetic Dhan execution model would exercise a path that will not exist.
The conflict was raised at the TPLAT-054 pre-gate and decided in the
TPLAT-054 Gate 0 and its amendment (2026-10-01).

### Decision

**A1-1. Venue roles.** DhanHQ v2 is designated strictly as a market data
feed source: zero order execution and zero order routing. Symphony XTS v2 is
designated as the sole, exclusive order execution venue. Nothing in this
addendum authorizes a market-data connection, a broker connection,
credentials, or live work; the TPLAT-044 NO-GO is unchanged.

**A1-2. D12 amended.** D12 builds `SyntheticXtsV2` exclusively. Synthetic Dhan
execution modelling is superseded as moot; no `SyntheticDhanV2` is built in
Phase 5. `SyntheticXtsV2` (target `xts_sandbox`,
`include/trading_platform/sandbox/synthetic_xts_v2.hpp`) is built on
`SimulatedMatcher` by composition and implements `execution::ExecutionPort`
and `orchestration::OrderQueryPort`. The query port did not exist when D12
was written; it was added by TPLAT-053 (D6).

**A1-3. Dependency rule.** `xts_sandbox` may depend only on
`domain_contracts`, `execution_api`, `audit_api`, `adapter_sim_matcher`, and
`orchestration` (plus the `tp_warnings` build policy); only tests may depend
on it. This is a narrow exception to two rules: an adapter-based target uses
another adapter, and a non-test target uses `orchestration`. It is enforced by
`scripts/check_dependency_direction.py` and its self-tests. Three existing
source scans name the sandbox as their only exception: the `submit()`
declaration count in `execution_port_test` (4 to 5), the single-caller scan
in `kill_switch_test` (the sandbox's one forwarding call to its own matcher,
inside its `submit()`), and the orchestration-include scan in
`orchestration_test` (the two sandbox files only).

**A1-4. Fixture flags.** Every XTS behaviour the model needs is a switchable
fixture flag labelled `UNCONFIRMED` (D12), citing its open question and
questionnaire item. No value is the confirmed behaviour.

| Flag | Positions modelled | Open question | XTS item |
|---|---|---|---|
| `response_latency` | added to every scripted response delay | Q04 | XTS-04 |
| `rate_limit` | none; refuse the call; accept then reject the order | Q03 | XTS-07 |
| `fill_ids` | one per fill (synthetic `XTS-TRD-<order>-<n>`); one per order; absent | Q05, Q07 | XTS-01, XTS-02 |
| `query` | authoritative; unsupported; lagging by a visibility delay | Q06 | XTS-08 |
| `cancel` | confirm; reject; cancelled with the answer lost | Q08 | XTS-11, XTS-12 |

A call refused by the rate limit is reported as
`ExecutionError::VENUE_UNREACHABLE` (nothing accepted, not latched):
`execution_port.hpp` keeps its error set unchanged, as the amended Gate 0
decided.

**A1-5. D14 scope.** The network-library rule applies to every build target,
tests included, not only the sandbox (amended Gate 0). The host-name,
endpoint-path, and credential-shaped-string scan of the sandbox sources is in
`tests/test_xts_sandbox.cpp`, with generic patterns only: no broker host name
or endpoint path is written into the repository, not even as a scan pattern.
`scripts/scan_secrets.py` still runs on every file.

### Unchanged

- D13: no wire-format parsers; the sandbox exchanges `domain::OrderEvent`
  and the ports' types only.
- TPLAT-044 section 7 item 2 (certified broker sandbox testing) is **not met**
  by TPLAT-054; the model is offline and unconfirmed.
- The ADR context (items 4 and D2) and the TPLAT-051 DhanHQ v2 questionnaire
  are left as written. Which DHN items remain relevant to a market-data-only
  scope is left to a later gate.

### Addendum acceptance criteria

- [x] Decisions A1-1 to A1-5 approved by the Human Owner (TPLAT-054 Gate 0
      and its amendment, 2026-10-01).
- [x] Independent review by Google Antigravity returns no unresolved
      blocking findings (REV-TPLAT-054-01, 2026-10-01).
- [x] Human Owner authorizes the local commit of TPLAT-054 (committed at
      `3427d69`).

### Addendum acceptance record

- Authored in TPLAT-054 by Claude Code on base `a7be544`.
- Decisions A1-1 to A1-5 were approved by the Human Owner in the TPLAT-054
  Gate 0 and its amendment.
- Ratified on 2026-10-01: Google Antigravity's independent review
  REV-TPLAT-054-01 approved TPLAT-054 with no unresolved blocking findings,
  and the Human Owner authorized the local commit `3427d69`. Both open
  criteria are met. The status line was updated to ACCEPTED in TPLAT-060,
  under the Human Owner's TPLAT-060 gate (2026-10-02).
- Acceptance records architecture policy only. TPLAT-044 section 7 remains
  binding: `LIMITED_LIVE` and `LIVE` stay **NO-GO / BLOCKED (fail closed)**.
  This addendum does not authorize a market-data connection, a broker
  connection, credentials, or live work.

## Addendum 2: Fill-Identifier Conflict Detection (Finding F1)

- **Status:** ACCEPTED (see Addendum acceptance record). The status line at
  the top of this ADR stays ACCEPTED for D1-D15 and Addendum 1 as ratified.
- **Date:** 2026-10-02
- **Ticket:** TPLAT-069 (CRITICAL; live impact NONE)
- **Deciders:** Human Owner (approver); Claude Code (author);
  Google Antigravity (independent reviewer, a different agent family,
  ADR-0001 section 3)

### Context

D2 de-duplicates fills by venue fill identifier alone: a fill whose
identifier was already seen for the order is suppressed. TPLAT-054 finding
F1 showed the risk if Symphony XTS v2 gives one identifier per order, or
reuses one: the order's second genuine fill is suppressed as a duplicate,
the engine under-counts the filled quantity, stays in PAPER, and does not
fail closed; only reconciliation notices. ADR-0004 E6 makes F1 a blocker
for live order routing until it is resolved either by broker confirmation
(Q05, Q07) or by a ratified change to D2 under a CRITICAL ticket.

No broker answer exists: the TPLAT-051 questionnaires have not been sent
(broker-outreach record, not included in this export), and Q05 and Q07 remain
`CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION`. The Human Owner therefore chose
the second E6 path only (TPLAT-069 Gate 0, 2026-10-02).

### Decision

**A2-1. D2 amended: the fill's terms are part of the duplicate test.** The
de-duplication memory keeps, for each seen identifier, the terms of the
fill that first carried it: event type (`PARTIAL_FILL` or `FULL_FILL`),
fill quantity, and fill price. For a later fill with a seen identifier:

- the same event type, quantity, and price: `DUPLICATE`, suppressed and
  journaled as `DUPLICATE_SUPPRESSED`, as before;
- any other terms: `FillDisposition::CONFLICT`. The fill is never applied
  and never suppressed. It takes the D2 fallback: the state machine receives
  the fill without its quantity, rejects it as `MALFORMED_INPUT`, and the
  order moves to `RECONCILIATION_REQUIRED` with nothing applied. In PAPER or
  SHADOW this raises `INVALID_ORDER_TRANSITION` through
  `KillSwitchController::activate_on_trigger` (TPLAT-068), so the trading
  state goes to `HALTED`, the latch is set, and the working orders are
  cancelled. The conflict is counted in `EngineCounters::fill_id_conflicts`;
  the journal holds the `ORDER_EVENT` as received and the
  `INVALID_TRANSITION`, and no `DUPLICATE_SUPPRESSED`.

The identifier stays the de-duplication key: a new identifier is applied as
before, a conflict adds nothing to the memory, and the capacity rule (D3)
is unchanged. `CONFLICT = 6` is a new `FillDisposition` value; no existing
value is changed or reused.

**A2-2. Event type is a term.** The TPLAT-069 Gate 0 named quantity and
price. Event type is included as well, in the fail-closed direction: if an
order of 10 receives `PARTIAL_FILL` 5 and then a genuine `FULL_FILL` 5 that
reuses the identifier, quantity and price are equal, and only the event
type tells the two executions apart. A redelivery of the same execution
repeats its event type. This is listed for explicit review in the TPLAT-069
handoff.

**A2-3. Restart.** `rebuild_from_journal()` runs the same
`FillDeduplicator::admit()` over the journaled `ORDER_EVENT` records, so the
rebuilt memory holds the same terms and reaches the same `CONFLICT` and
`DUPLICATE` decisions (D3 unchanged). The journal format is unchanged.

**A2-4. Residual risk, not closed by this addendum.** Two genuine
executions that carry the same identifier **and** identical terms (same
event type, quantity, and price) cannot be told apart from a redelivery by
the engine; the second is suppressed. This is the merge case D2 already
named when it rejected a key of (venue order ID, event type, quantity,
venue time). It is limited: an order whose last fill completes it must
receive a `FULL_FILL`, which conflicts with an earlier `PARTIAL_FILL` under
the same identifier. It remains possible for an order that ends partially
filled (cancelled or expired). Reconciliation against the venue's
authoritative cumulative quantity (the D6 query and
`reconciliation::ReconciliationEngine`) stays the check for it, and
broker confirmation of Q05 and Q07 is still sought; this addendum does not
answer either question.

### Unchanged

- D2's fallback for a fill without an identifier, D3 (capacity and
  rebuild), D4 (journal before de-duplication), and D6 (authoritative
  query).
- The TPLAT-054 sandbox's `fill_ids` flag and its positions (Addendum 1,
  A1-4) are unchanged; only the tests' expectations for the per-order
  position change.
- Q05 and Q07 stay `CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION`.
- TPLAT-044 section 7 remains binding: `LIMITED_LIVE` and `LIVE` stay
  **NO-GO / BLOCKED (fail closed)**. Resolving F1 removes one blocker named
  by ADR-0004 E6; it does not unblock TPLAT-065 and authorizes no broker
  connection, credentials, or live work.

### Addendum acceptance criteria

- [x] Decisions A2-1 and A2-3 approved by the Human Owner (TPLAT-069 Gate 0
      typed authorization, 2026-10-02: Path B only, ruling (a)).
- [x] Decision A2-2 (event type as a term) and the A2-4 residual reviewed.
- [x] Independent review by Google Antigravity returns no unresolved
      blocking findings (REV-TPLAT-069-01).
- [x] Human Owner authorizes the local commit of TPLAT-069 (committed at
      `a498db4`).

### Addendum acceptance record

- Authored in TPLAT-069 by Claude Code on base `6c198d0`.
- Ratified on 2026-10-02: Google Antigravity's independent review
  REV-TPLAT-069-01 approved TPLAT-069 with no unresolved blocking findings,
  and the Human Owner authorized the local commit `a498db4`. All four
  criteria are met. The status line was updated to ACCEPTED in Gate A
  housekeeping (2026-10-02).
- Acceptance records architecture policy only. It does not lift the
  TPLAT-044 NO-GO and does not authorize network access, broker contact,
  credentials, or live work.
