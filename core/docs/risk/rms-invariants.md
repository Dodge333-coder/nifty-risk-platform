# RMS Invariants

Status: DRAFT (TPLAT-001). These invariants are non-negotiable. A change to any
of them requires a new ADR, independent review, and human approval.

## 1. Mechanism vs. policy

- **Mechanism** (code): how a check is evaluated, ordering, fail-closed
  handling, journaling. Changes via reviewed code tickets.
- **Policy** (configuration): thresholds, allow-lists, enabled checks per
  mode. Changes via versioned, approved risk configuration
  (`risk-limit-schema.md`). **No production threshold is hard-coded.**
- A missing policy value is a failure (`RMS_CONFIG_INVALID`), never a default.

## 2. Invariants

| ID | Invariant | Required test properties |
|---|---|---|
| INV-01 No bypass | Every `ExecutionRequest` has exactly one APPROVED, journaled `RiskDecision`. No other construction path exists. | Static: only RMS can construct `ExecutionRequest`. Property: for every sent request, a matching decision precedes it in the journal. |
| INV-02 Determinism | Decision is a pure function of (intent, RMS state snapshot, config version, clock reading). No I/O, no randomness. | Same inputs ⇒ identical decision across 10k randomized replays. |
| INV-03 Fail closed | Any error, exception, missing input, or timeout during evaluation ⇒ REJECT. | Fault injection on every input port yields REJECT with a defined code. |
| INV-04 Versioned config | Every decision records config version + checksum; config not matching the approved record is refused. | Tampered checksum ⇒ `RMS_CONFIG_INVALID`; decision carries version. |
| INV-05 Allow-lists | Only allow-listed instruments/strategies/order types/modes pass. Empty list ⇒ deny all. | Unknown instrument ⇒ `RMS_INSTRUMENT_DENIED`; empty list denies all. |
| INV-06 Market freshness | Reference market data must be within max age and valid. | Age = threshold passes; threshold+1 rejects; invalid flag rejects. |
| INV-07 Price bounds | Limit price within configured deviation of reference; market orders only if policy allows. | Boundary tests at ±band; missing reference ⇒ reject. |
| INV-08 Size/notional/open orders/rate | Per-order qty and notional, open-order count, and order rate within limits. | Boundary + burst tests; rate window rolls correctly. |
| INV-09 Position/exposure | Post-trade worst-case position and exposure (incl. working orders) within limits. | Partial fills and pending cancels counted; netting test. |
| INV-10 Daily loss/drawdown | Breach blocks new risk-increasing orders; risk-reducing may be allowed only if policy says so. | Breach at exact threshold; reduce-only behaviour per policy. |
| INV-11 Margin | Required margin within available margin minus buffer. Margin source/semantics `CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION`. | Unknown margin ⇒ reject. |
| INV-12 Duplicate prevention | Same idempotency key never approved twice. | Replay of identical intent ⇒ `RMS_DUPLICATE_INTENT`. |
| INV-13 Kill switch | When active, all new intents rejected; only policy-approved cancels proceed. | Toggle mid-stream; no approval after activation timestamp. |
| INV-14 Audit before submit | Decision is durably journaled before `ExecutionRequest` is released. Journal failure ⇒ reject and HALT. | Journal fault ⇒ nothing sent, `RMS_AUDIT_UNAVAILABLE`. |
| INV-15 No silent retry | No automatic resubmission after ambiguous outcome. | Timeout scenario ⇒ zero additional sends until reconciliation. |
| INV-16 Restart safeguard | After restart, RMS rejects all until reconciliation MATCH and human enable. | Restart test: first intent rejected with `RMS_RECONCILIATION_REQUIRED`. |
| INV-17 Execution health | Degraded/disconnected execution ⇒ reject new intents. | Adapter health fault ⇒ `RMS_EXECUTION_DEGRADED`. |
| INV-18 Time reliability | Clock uncertainty beyond threshold ⇒ reject. | Clock jump fake ⇒ `RMS_TIME_UNRELIABLE`. |
| INV-19 Independence | RMS has no build/runtime dependency on strategy code and cannot be configured by a strategy. | Dependency check in CI; strategy has no config write port. |

## 3. Check ordering

Cheap, global checks first; all failing codes are recorded, the primary code
is the first failure in this order:

1. Trading state / kill switch / audit / time / config / reconciliation
2. Execution health
3. Allow-lists and duplicates
4. Market freshness and validity, price bounds
5. Order size, notional, open orders, rate
6. Position, exposure, loss, drawdown, margin

## 4. Acceptance criteria

- [ ] Each invariant maps to at least one rejection code.
- [ ] Each invariant has a stated test property.
- [ ] No invariant depends on a specific broker behaviour without a
      confirmation marker.
