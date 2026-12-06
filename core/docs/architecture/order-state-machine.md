# Order State Machine

Status: DRAFT (TPLAT-001). Broker-specific event semantics are
`CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION`.

## 1. States

| State | Meaning | Terminal |
|---|---|---|
| `INTENT_RECEIVED` | `OrderIntent` accepted for RMS evaluation | No |
| `RMS_REJECTED` | RMS rejected; never sent | Yes |
| `RISK_APPROVED` | RMS approved and journaled; `ExecutionRequest` created | No |
| `SUBMISSION_PENDING` | Handed to adapter; send not yet confirmed | No |
| `SUBMITTED_UNKNOWN` | Send outcome ambiguous (timeout, disconnect, error after send) | No |
| `ACKNOWLEDGED` | Venue/broker accepted the order (or simulator equivalent) | No |
| `PARTIALLY_FILLED` | Some quantity filled, remainder working | No |
| `FILLED` | Full quantity filled | Yes |
| `REJECTED` | Venue/broker rejected | Yes |
| `CANCEL_REQUESTED` | Cancel approved internally, not yet sent | No |
| `CANCEL_PENDING` | Cancel sent, outcome not yet known | No |
| `CANCELLED` | Cancel confirmed; remaining qty is zero | Yes |
| `EXPIRED` | Order ended by validity/session rules | Yes |
| `RECONCILIATION_REQUIRED` | Internal state cannot be trusted; must be resolved against external truth | No |

## 2. Transition table

Any transition not listed is **invalid**: it is rejected, journaled as an
`AuditEvent`, raises an alert, and moves the order to
`RECONCILIATION_REQUIRED`.

| From | Event | To |
|---|---|---|
| INTENT_RECEIVED | RMS reject | RMS_REJECTED |
| INTENT_RECEIVED | RMS approve (journaled) | RISK_APPROVED |
| RISK_APPROVED | Adapter accepts request for send | SUBMISSION_PENDING |
| RISK_APPROVED | Approval expired before send | RMS_REJECTED |
| RISK_APPROVED | Send blocked by kill switch | RMS_REJECTED |
| SUBMISSION_PENDING | Ack | ACKNOWLEDGED |
| SUBMISSION_PENDING | Reject | REJECTED |
| SUBMISSION_PENDING | Timeout / disconnect / send error | SUBMITTED_UNKNOWN |
| SUBMISSION_PENDING | Fill before ack (partial / full) | PARTIALLY_FILLED / FILLED |
| SUBMITTED_UNKNOWN | Authoritative query: found working | ACKNOWLEDGED |
| SUBMITTED_UNKNOWN | Authoritative query: found filled (partial / full) | PARTIALLY_FILLED / FILLED |
| SUBMITTED_UNKNOWN | Authoritative query: found rejected | REJECTED |
| SUBMITTED_UNKNOWN | Authoritative query: not found after policy window | RECONCILIATION_REQUIRED |
| SUBMITTED_UNKNOWN | Query unavailable | RECONCILIATION_REQUIRED |
| ACKNOWLEDGED | Partial fill | PARTIALLY_FILLED |
| ACKNOWLEDGED | Full fill | FILLED |
| ACKNOWLEDGED | Unsolicited cancel / expiry | CANCELLED / EXPIRED |
| ACKNOWLEDGED, PARTIALLY_FILLED | Cancel approved | CANCEL_REQUESTED |
| PARTIALLY_FILLED | Further partial fill | PARTIALLY_FILLED |
| PARTIALLY_FILLED | Final fill | FILLED |
| PARTIALLY_FILLED | Expiry of remainder | EXPIRED |
| CANCEL_REQUESTED | Cancel sent | CANCEL_PENDING |
| CANCEL_PENDING | Cancel confirmed | CANCELLED |
| CANCEL_PENDING | Partial fill arrives (race) | CANCEL_PENDING (cumulative filled qty updated) |
| CANCEL_PENDING | Final fill arrives (race) | FILLED |
| CANCEL_PENDING | Cancel rejected as already filled | FILLED (after fill confirmed) |
| CANCEL_PENDING | Cancel timeout / disconnect | RECONCILIATION_REQUIRED |
| Any non-terminal | Disconnect or restart | RECONCILIATION_REQUIRED |
| RECONCILIATION_REQUIRED | Reconciliation resolves to a definite state | That state |

"Send blocked by kill switch" (event `SEND_BLOCKED`, TPLAT-052; ADR-0003
D9-D10): the kill-switch send gate refused the request because the latch was
set or the request's latch epoch was not the current one. Nothing reached the
adapter. The refusal is journaled as `BLOCKED_BY_KILL_SWITCH`, and the request
is never sent later, even after a reset: a new intent and a new RMS decision
are needed.

"Cancel rejected as already filled" (event `CANCEL_REJECTED_FILLED`; TPLAT-080,
ADR-0004 E6 finding F3): the order waits in `CANCEL_PENDING` for the fill,
still counting the remainder as live. Whether a venue rejects a cancel only
because the order is filled is unconfirmed (Q08). While it waits, an
authoritative query that finds the order still working
(`QUERY_FOUND_WORKING` or `QUERY_FOUND_PARTIALLY_FILLED`) ends the wait: the
order returns to `ACKNOWLEDGED` or `PARTIALLY_FILLED`, but only if the
reported cumulative filled quantity equals the one already applied; any
other quantity is invalid (`RECONCILIATION_REQUIRED`). Without the rejection
these query results stay invalid in `CANCEL_PENDING`. This refines the row
above; the table keeps one row for it.

Terminal states accept no transitions except a **late fill** on
`CANCELLED`/`EXPIRED`/`REJECTED`, which is an anomaly: position is updated from
the fill, the order moves to `RECONCILIATION_REQUIRED`, and the kill switch
policy is evaluated.

The transition table above is the authoritative, complete specification. The
Mermaid diagram below is intentionally a simplified visual overview and may
omit valid transitions listed in the table.

```mermaid
stateDiagram-v2
    [*] --> INTENT_RECEIVED
    INTENT_RECEIVED --> RMS_REJECTED
    INTENT_RECEIVED --> RISK_APPROVED
    RISK_APPROVED --> SUBMISSION_PENDING
    SUBMISSION_PENDING --> ACKNOWLEDGED
    SUBMISSION_PENDING --> REJECTED
    SUBMISSION_PENDING --> SUBMITTED_UNKNOWN
    SUBMITTED_UNKNOWN --> ACKNOWLEDGED
    SUBMITTED_UNKNOWN --> RECONCILIATION_REQUIRED
    ACKNOWLEDGED --> PARTIALLY_FILLED
    ACKNOWLEDGED --> FILLED
    PARTIALLY_FILLED --> FILLED
    ACKNOWLEDGED --> CANCEL_REQUESTED
    PARTIALLY_FILLED --> CANCEL_REQUESTED
    CANCEL_REQUESTED --> CANCEL_PENDING
    CANCEL_PENDING --> CANCELLED
    CANCEL_PENDING --> FILLED
    CANCEL_PENDING --> RECONCILIATION_REQUIRED
    RECONCILIATION_REQUIRED --> ACKNOWLEDGED
    RECONCILIATION_REQUIRED --> FILLED
    RECONCILIATION_REQUIRED --> CANCELLED
```

## 3. Edge-case handling

| Case | Rule |
|---|---|
| Client order ID / idempotency | Every `ExecutionRequest` has a unique client order ID generated once, journaled **before** send, never reused. Whether the broker honours it for de-duplication is `CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION`. |
| Timeout ambiguity | Timeout never implies "not sent". Move to `SUBMITTED_UNKNOWN`; **no automatic resend**. |
| Duplicate submission | RMS rejects a second intent/request with the same idempotency key (`RMS_DUPLICATE_INTENT`/`RMS_DUPLICATE_ORDER`). Adapter refuses to send a client order ID already in a non-initial state. |
| Duplicate events | Events are de-duplicated by (external order ID, event ID/sequence) where available; otherwise by content hash. A duplicate fill must never double-count position. Key availability is `CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION`. |
| Out-of-order events | Fill-before-ack is accepted; cumulative filled quantity must be monotonic; a decrease ⇒ `RECONCILIATION_REQUIRED`. |
| Partial fills | Track cumulative filled qty and average price; remaining = ordered − filled; RMS exposure uses worst case (filled + remaining working). |
| Cancel/fill race | Until cancel is confirmed, remaining qty counts as live exposure. A fill after cancel request is valid and applied. |
| Reject | Terminal. Record raw reason (redacted); map to internal category. No automatic resubmit. |
| Disconnect | All non-terminal orders → `RECONCILIATION_REQUIRED`; global state → HALTED or RECONCILING. |
| Recovery | Rebuild from journal, then query external truth (future), then reconcile. Unresolved orders keep blocking new submissions. |

## 4. When new submissions are blocked

### 4.1 Mandatory unknown-state policy (resolved by TPLAT-002)

| Rule | Policy |
|---|---|
| U1 Activation | When **any** order enters `SUBMITTED_UNKNOWN` or `RECONCILIATION_REQUIRED`, a **global** block on all new risk-increasing order submissions activates immediately, across all instruments and strategies. |
| U2 Permitted while blocked | Only actions explicitly listed as pre-approved in the active risk configuration may proceed: risk-reducing orders, cancellations, and reconciliation queries. Everything else is rejected with `RMS_RECONCILIATION_REQUIRED`. |
| U3 No implied cancel-all | The block does **not** by itself cancel working orders. Cancellation happens only through a separate approved action or the kill-switch policy. |
| U4 Clearing | The block clears only when (a) no order remains in `SUBMITTED_UNKNOWN` or `RECONCILIATION_REQUIRED`, (b) a reconciliation MATCH is journaled, and (c) an explicit human re-enable is journaled after (b). Nothing clears it automatically. |
| U5 Invalid transitions | Invalid transitions are still rejected as in section 2, and they (re)activate the block. |

Testable properties:

- After an order enters either state, every new risk-increasing intent is
  rejected with `RMS_RECONCILIATION_REQUIRED` until U4 holds.
- A pre-approved risk-reducing, cancel, or reconciliation action is not
  rejected by this rule alone.
- Activating the block produces zero cancel requests unless another approved
  policy requests them.
- Reconciliation MATCH without a later human re-enable leaves the block active.

### 4.2 Other blocking conditions

New order submissions (not cancels) are also blocked globally when **any** of
these holds:

- `CANCEL_PENDING` has passed its timeout (the order then moves to
  `RECONCILIATION_REQUIRED` and U1 applies).
- The global trading state is not PAPER, SHADOW (internal only),
  LIMITED_LIVE, or LIVE.
- The kill switch is active.
- The audit journal is unavailable.

## 5. Acceptance criteria

- [ ] Every state has at least one entry and exit rule or is terminal.
- [ ] Invalid transition handling is defined.
- [ ] No path resends after `SUBMITTED_UNKNOWN` without reconciliation.
- [ ] Future tests enumerate every row of section 2 and 3 (TPLAT-012).
