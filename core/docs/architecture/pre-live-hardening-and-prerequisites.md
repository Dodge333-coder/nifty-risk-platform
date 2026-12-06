# Pre-Live Hardening & Prerequisite Track: TPLAT-067 to TPLAT-071

Status: DRAFT (TPLAT-066), `IN_REVIEW`. Scope and acceptance specification
only; no code, no broker access, no live capability.

## 1. Status and scope notice

This document scopes the pre-live prerequisite track registered on
the project board by TPLAT-066: rows TPLAT-067 to TPLAT-071, placed
between TPLAT-064 and TPLAT-065. It defines, for each row, the scope, what is
out of scope, the boundaries it must keep, and the acceptance criteria a
reviewer checks. It authorizes no implementation: each row still needs its
own Gate 0, owner, reviewer, and human-authorized commit (ADR-0001).

**`LIMITED_LIVE` and `LIVE` remain NO-GO.** The signed TPLAT-044 record
(not included in this export) stays binding
without change. Completing every row in this track does **not** lift the
NO-GO, does not unblock TPLAT-065 on its own, and adds no code path to
`LIMITED_LIVE` or `LIVE`. `ReachableTradingState` keeps no `LIMITED_LIVE` or
`LIVE` value. Any live mode stays fail-closed (`BLOCKED`) until a dedicated
human-approved ticket with human + compliance + broker confirmation exists
(ADR-0001 section 7; ADR-0004 E7, E8).

Governing records: ADR-0001, ADR-0002, ADR-0003 and Addendum 1, ADR-0004
(E1-E8) and Addendum 1, the TPLAT-044 record, `trading-state-machine.md`,
`component-boundaries.md`, `docs/runbooks/operator-procedures.md`, and
`docs/runbooks/kill-switch-and-recovery.md`.

## 2. Invariants every row in this track keeps

1. **Live impact NONE.** No row opens a socket, reads a credential, contacts
   a broker or XTS service, or reads a live market-data feed.
2. **Global network-library ban (ADR-0003 A1-5, ADR-0004 E4).** No target in
   the offline build links a network library; `scripts/verify_offline.ps1`
   keeps enforcing it through `scripts/check_dependency_direction.py`.
3. **No ambient time (Option A).** Time enters only through an injected
   clock. `SystemClock` stays out of the domain. No I/O, ambient time, or
   `assert` in domain, rms, audit, replay, sim-matcher, reconciliation,
   kill_switch, observability, shadow_runner, orchestration, xts_sandbox,
   the translation layers, or `platform_runner` (`main.cpp` stays the only
   I/O edge).
4. **Nothing broker-specific is hard-coded (ADR-0004 E3).** No broker host
   name, endpoint path, base URI, IP address, or credential is written in
   source, tests, fixtures, or documents. Offline fixtures use RFC 2606
   reserved names only.
5. **Dependency direction.** Existing component rules hold; any new target
   gets explicit rules and checker self-tests in the same ticket.
6. **Verification.** Each code row ends at `scripts/verify_offline.ps1`
   PASS with every existing suite still passing.

## 3. Mapping to TPLAT-044 section 7

| TPLAT-044 section 7 prerequisite | Covered by this track | Remaining after this track |
|---|---|---|
| 1. Broker confirmation of all 20 open questions | Partly: TPLAT-069 records Q05/Q07 if the F1 resolution takes the broker path | The other open questions; the TPLAT-051 questionnaires are not sent |
| 2. Certified broker sandbox testing of an execution adapter | No. TPLAT-071 only records the boundary for a future transport | A broker sandbox and a separate human-approved ticket |
| 3. Regulatory approval (Q11, Q14, Q19) | No | A compliance advisor's confirmation |
| 4. Live-blocking safety controls | Clock jumps: TPLAT-067 (monotonic journal time; implemented, mechanism in section 4). Halt and recovery parity: TPLAT-068. (`OperatorConsole`: TPLAT-064, committed; approved-but-unsent requests: TPLAT-052, committed) | Approved-but-unsent requests across a restart (runbook limitation 2) |
| 5. Human DRYRUN-043-01 execution and sign-off by two people | TPLAT-070 prepares the pack | The two human signatures themselves |

Other TPLAT-044 section 5.2 items this track does not cover, recorded so
they are not lost: findings F2, F3, and the Q03 cancel budget (ADR-0004
E6); the "equivalent live order exists" duplicate check; the market-order
valuation price (TPLAT-024, mutant m32); the real margin source (Q18);
escalation contacts (Q16). Each needs its own row before TPLAT-065 can move.

## 4. TPLAT-067: Monotonic journal time & backward clock jump resilience

**Status.** Implemented by TPLAT-067 (TPLAT-067
handoff). Mechanism:
clamp and record. Every journal writer (`audit::JournalWriter`: the
in-memory and file journals) stores an entry whose time is lower than the
previous record's after a new `CLOCK_REGRESSION` record (audit event type
18) that keeps the caller's reading, both at the previous record's time
(`audit::time_ordered_entries`). `audit::check_time_order` counts backward
steps and checks each evidence record; `verify_journal` is unchanged, so
journals written before TPLAT-067 still verify. Replay refuses an RMS record
whose time was clamped. The boxes below are ticked when the row is
COMPLETE.

**Problem.** After a backward clock jump the kill switch journals at the
earlier clock reading, so record times in the audit journal go out of
order (TPLAT-042; TPLAT-044 section 5.2 and INV-18; runbook
`operator-procedures.md` section 7 limitation 3).

**Scope.**
- A rule, applied where records are journaled, that no record time is lower
  than the previous record's time in the same journal, with the clock jump
  itself recorded as evidence (for example a time-unreliable record or flag)
  rather than hidden.
- The choice of mechanism (clamp to the last journaled time and record the
  jump, or a separate monotonic ordering field next to the wall reading) is
  made at this row's Gate 0 and recorded in its handoff.
- Tests with an injected manual clock that steps backward: kill switch,
  orchestration, and runner paths.

**Out of scope.** `SystemClock` behaviour; any live clock source; changing
the meaning of existing records.

**Boundaries.** Option A and invariant 3 hold: no ambient time in any
listed component. A journal-format change must keep existing journals
readable, or record the incompatibility as a deviation for review.

**Acceptance criteria.**
- [x] A backward step of the injected clock never produces a journal record
      with a lower time than the record before it.
- [x] The jump is visible in the journal (no silent correction).
- [x] Replay of journals written before and after the change still verifies;
      replay determinism tests pass unchanged or with reviewed updates.
- [x] Runbook limitation 3 and the TPLAT-044 mapping in this document are
      updated to say what is closed.
- [x] `verify_offline.ps1` PASS.

## 5. TPLAT-068: Engine-halt latch parity & orchestration recovery semantics

**Ruling (TPLAT-068 Gate 0).** Option (a), issued by Google Antigravity and
authorized by the Human Owner on 2026-10-02 before any code. Every cause the
orchestration engine raises goes through
`KillSwitchController::activate_on_trigger(cause, trading)` instead of being
applied to the trading state machine directly. Rationale:
- **One operator recovery.** Every halt sets the latch, so the runbook and
  `OperatorConsole` have one two-step recovery (latch reset, then
  `OPERATOR_RECOVERY`, reconciliation MATCH, and the human enable) whoever
  raised the halt.
- **Cancel sweep on engine faults.** The kill-switch policy cancels the
  working orders when the engine halts, as it already did for the runner's
  own conditions. This is the "kill-switch policy" that
  `order-state-machine.md` section 4.1 U3 allows; the unknown-state block
  itself still cancels nothing.
- **Epoch fencing.** Each activation moves the kill switch to a new epoch,
  so every request approved before an engine halt is stale at the send gate.

Rulings 1 to 8 of the gate: all engine causes (`ORDER_STATE_UNKNOWN`,
`INVALID_ORDER_TRANSITION`, `EXECUTION_DISCONNECT`, and the engine's
journal, clock, and allocation failures) take this route; the activation is
stamped with the kill switch's own clock reading; the kill switch's records
(activation, `TRADING_STATE_TRANSITION`, cancel summary) are authoritative
and the engine journals no transition of its own; the engine applies the
cancel summary of its own activation when the call that raised it returns,
never inside an order loop; `PlatformRunner` observes the engine's
activation reports so its counters and metrics include them.

**Status.** Implemented by TPLAT-068 (TPLAT-068
handoff). This changes
TPLAT-053 behaviour; the change is listed there for explicit review. The
boxes below are ticked when the row is COMPLETE.

**Problem (TPLAT-064 D-2).** The orchestration engine applies
`ORDER_STATE_UNKNOWN`, `INVALID_ORDER_TRANSITION`, and
`EXECUTION_DISCONNECT` directly to the trading state machine (TPLAT-053),
not through the kill switch. After such a halt the latch is clear, so
recovery step one has nothing to reset (`reset_latch` returns
`KILL_SWITCH_REFUSED`, NOT_ACTIVE). Reconciliation MATCH and the human
enable are still required. Halts raised by the runner itself always go
through the kill switch. The two halt routes therefore have different
recovery paths.

**Scope.** A recorded ruling (ADR addendum) choosing one of:
- (a) route engine-raised halts through the kill switch so that every halt
  sets the latch and uses the same two-step recovery; this changes TPLAT-053
  behaviour and needs that change reviewed explicitly; or
- (b) keep the two routes and ratify the difference, with the runbook and
  `OperatorConsole` output stating which recovery path applies to which
  halt.

Then the offline implementation and tests of the chosen option.

**Out of scope.** New halt causes; live execution disconnect detection.

**Boundaries.** The trading state machine stays the only authority over the
trading state; `OperatorAuthority` is still created only inside the console
(TPLAT-064). No change weakens a fail-closed path.

**Acceptance criteria.**
- [x] Ruling recorded and reviewed before code.
- [x] Tests cover each of the three engine-raised halt causes through the
      full recovery sequence (reset, recovery request, reconciliation MATCH,
      human enable), including refusal paths.
- [x] `operator-procedures.md` sections 5 and 6 match the ruling.
- [x] `verify_offline.ps1` PASS.

## 6. TPLAT-069: Symphony XTS v2 Finding F1 resolution & FillDeduplicator adaptation

**Problem (ADR-0004 context, finding F1; Q05, Q07).** If the venue gives one
fill identifier per order, or reuses one, `orchestration::FillDeduplicator`
suppresses a second genuine fill as a duplicate. The engine under-counts the
filled quantity and does not fail closed; only reconciliation detects it.
ADR-0004 E6 makes F1 a blocker for any live order routing.

**Scope.** Resolve F1 by one of the two E6 paths:
- broker confirmation (Q05, Q07) that Symphony XTS v2 gives a unique
  identifier per fill, recorded in the open-questions register with
  date, confirming party, and evidence; or
- a ratified change to the ADR-0003 D2 de-duplication key (ADR-0003
  addendum), followed by the matching `FillDeduplicator` change and tests.

**Out of scope.** F2, F3, and the Q03 cancel budget (separate decisions);
sending the TPLAT-051 questionnaires (a human action under the TPLAT-052
send gate).

**Boundaries.** CRITICAL: author != reviewer from a different agent family
(ADR-0001 section 3). Until F1 is resolved, translation layers pass the
venue's fill identifier through unchanged and never invent one; a fill
without an identifier keeps the D2 fallback (not applied;
`RECONCILIATION_REQUIRED`).

**Ruling (TPLAT-069 Gate 0).** Second path only, issued by Google
Antigravity and authorized by the Human Owner on 2026-10-02 before any code:
F1 is resolved by ADR-0003 Addendum 2; Q05 and Q07 stay
`CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION` (no broker answer exists, and
none is recorded). Ruling (a) on duplicates:
- an exact duplicate (same fill identifier, quantity, and price; Addendum 2
  also requires the same event type) is still suppressed as
  `DUPLICATE_SUPPRESSED`;
- a conflicting duplicate (same identifier, other terms) is
  `FillDisposition::CONFLICT`: not applied, the order moves to
  `RECONCILIATION_REQUIRED`, and trading fails closed to `HALTED` through
  the kill switch (TPLAT-068). A reused identifier with other terms never
  causes a silent under-count.

**Status.** Implemented by TPLAT-069 (commit `a498db4`; TPLAT-069
handoff). The sandbox
finding test now shows the per-order identifier failing closed at the
conflict instead of being suppressed. Residual risk (Addendum 2, A2-4): two
genuine executions with the same identifier and identical terms are still
indistinguishable from a redelivery; reconciliation stays the check for
them. Row 069 is COMPLETE; the boxes below are ticked.

**Acceptance criteria.**
- [x] The resolution path and its evidence are recorded.
- [x] If the key changes: a synthetic venue that reuses one fill identifier
      per order produces either the correct cumulative quantity or a
      fail-closed `RECONCILIATION_REQUIRED`, never a silent under-count.
- [x] Existing de-duplication tests still pass or are updated with review.
- [x] ADR-0004 E6 status updated.
- [x] `verify_offline.ps1` PASS.

## 7. TPLAT-070: Human operator runbook walkthrough sign-off pack

**Problem.** DRYRUN-043-01 (`operator-procedures.md` section 8) is an agent
desk check; its human sign-off is PENDING. TPLAT-044 section 7 item 5
requires execution and sign-off by a Lead Operator and an Independent
Reviewer, at least two different people.

**Scope.** An evidence pack that lets a human repeat the walk-through with
the TPLAT-064 console (`trading_platform_runner`): the exact steps, offline
commands, expected outputs, the step 5 deviation and how the console now
covers it, and blank signature rows with date and evidence-reference
fields.

**Out of scope.** The signatures. An agent never fills, pre-fills, or
simulates a sign-off row. The sign-off is a separate human action recorded
in a human-authorized commit.

**Boundaries.** SHADOW or PAPER only, synthetic data, offline build. No
real operator identity, contact detail, or credential in the repository.

**Status.** Implemented by TPLAT-070 (commit `f06c580`; TPLAT-070
handoff). Row 070 is
COMPLETE. The pack is `operator-procedures.md` sections 8.2 to 8.6; the TPLAT-043 desk
check is kept as section 8.1. It gives the input files (the synthetic
RISK-RUNNER-64 configs and approvals, and one script per mode), the exact
`trading_platform_runner` command lines (interactive and scripted, each with
a new journal file), a six-step table (startup, monitoring, stale-data halt,
recovery from it, emergency halt with two-step recovery, end of day) with
what to check in each `status` report, and the expected transcript of every
command in SHADOW (operator 7001) and PAPER (operator 31). The desk check's
step 5 deviation is resolved: `PlatformRunner` with `OperatorConsole` runs
the two-step recovery (`reset_latch`, then `request_recovery`, `reconcile`,
`human_enable`) in both modes. The sign-off rows of section 8.6 were
committed empty, with date, commit, modes, and evidence-reference fields;
the pack writes no operator identity. Two different humans have since
signed both rows (`2156925`, merged `936d8ae`): TPLAT-044 section 7 item 5
is met (DRYRUN-043-01 signed).
`tests/test_platform_runner.cpp` runs both scripts from the runbook through
the console and checks the documented transcripts, the input files, and the
empty sign-off rows, so the pack cannot drift from the code unnoticed.

**Traceability.**

| Criterion | Where it is met |
|---|---|
| Every step traceable to a command and an expected result | `operator-procedures.md` section 8.4 (steps to commands and `status` checks) and section 8.5 (every command's result); pinned by `test_walkthrough_pack` |
| Signature rows present and empty | `operator-procedures.md` section 8.6; pinned by `test_walkthrough_pack` |
| `verify_offline.ps1` PASS | TPLAT-070 handoff, verification section |

Row 070 is COMPLETE; the boxes below are ticked. The signatures themselves
are outside this row.

**Acceptance criteria.**
- [x] Pack committed; every step traceable to a command and an expected
      result.
- [x] Signature rows present and empty; TPLAT-044 section 7 item 5 stays
      "not met" until two different humans sign.
- [x] `verify_offline.ps1` PASS.

## 8. TPLAT-071: Out-of-tree live transport harness architecture

**Problem.** The translation layers (TPLAT-061, 062, 063) sit behind
transport ports (`HttpTransportPort`, `SocketIoTransportPort`,
`DhanFeedTransportPort`) that have only in-memory mock
implementations. ADR-0004 E4 states that a transport that opens a
connection is not authorized and would be built only after TPLAT-044,
outside the offline build, under its own ADR and human-approved ticket.

**Scope.** An architecture record only (a new ADR draft) that defines the
boundary for a future WinHTTP/TLS transport:
- where it lives so that no target in the offline build links it, and how
  `verify_offline.ps1` proves that;
- how it implements the existing transport ports without changing them;
- certificate validation, timeouts, and reconnect rules as requirements;
- endpoint injection at run time (E3) and opaque credentials (E5), with the
  redaction rules;
- the gate sequence that must precede building it (TPLAT-044 section 7,
  ADR-0001 section 7).

**Out of scope.** Any transport code, build target, or network library;
any broker host name or endpoint path; any credential handling code.

**Boundaries.** E3, E4, and E5 hold unchanged. The record authorizes
nothing to be built.

**Status.** Recorded by TPLAT-071 (commit `6077b07`; TPLAT-071
handoff). Row 071 is
COMPLETE. The record is
`docs/adr/0005-out-of-tree-live-transport-harness-architecture.md`
(ADR-0005, ACCEPTED). ADR-0005 places a future WinHTTP/TLS harness in a separate
repository that consumes this one at a pinned commit and is never named by
it (H1); restates how `verify_offline.ps1` proves the boundary and adds
tree checks to `test_platform_runner` (H2); has the harness implement
`HttpTransportPort`, `SocketIoTransportPort`, and `DhanFeedTransportPort`
unchanged, with `NOT_SENT` only before the send and exactly one
`DISCONNECTED` per lost connection (H3, H4); sets TLS, certificate,
revocation, timeout, send-window fencing, and reconnect requirements (H5
to H7); keeps endpoints injected at run time and credentials opaque, with
allow-list redaction (H8 to H10); and records the gate sequence that must
precede running any harness code (H11). It authorizes no implementation;
the dependency checker is unchanged, and no source, CMake, or checker file
changed. `LIMITED_LIVE` and `LIVE` stay NO-GO.

**Traceability.**

| Criterion | Where it is met |
|---|---|
| ADR draft recorded; its status says it authorizes no implementation | ADR-0005 status line and "Safety status" (H11); pinned by `test_documents` |
| No source, CMake, or checker change that adds a transport | TPLAT-071 handoff, files changed; tree checks in `test_source_scan` (no `.gitmodules`, no outside CMake source, no network header or dynamic library load under `include/` or `src/`) |
| `verify_offline.ps1` PASS, checker unchanged or stricter | TPLAT-071 handoff, verification section |

**Acceptance criteria.**
- [x] ADR draft recorded and reviewed; its status says it authorizes no
      implementation.
- [x] No source, CMake, or checker change that adds a transport.
- [x] `verify_offline.ps1` PASS with the dependency checker unchanged or
      stricter.

## 9. TPLAT-065 stays BLOCKED

TPLAT-065 (1-lot canary live handshake gate) stays `BLOCKED` until all of:
every TPLAT-044 section 7 prerequisite met and recorded; rows 066-071
COMPLETE; F1 resolved (ADR-0004 E6); and a dedicated ticket under ADR-0001
section 7 with human + compliance + broker confirmation. Its board row
records no live capability; any live impact is set only by that ticket.

## 10. Change control

Changes to this document follow the same gate as the board: author !=
reviewer, Human Owner authorization to commit. A row's Gate 0 may narrow its
scope here; widening it needs a reviewed change to this document first.
