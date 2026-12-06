# RMS Rejection Taxonomy

Status: DRAFT (TPLAT-001).

## 1. Stability rules

- Codes are stable, uppercase ASCII identifiers, prefix `RMS_`.
- Codes are never renamed or reused. Retired codes stay reserved.
- New codes require a PR updating this file and review.
- Every `RiskDecision` with REJECTED carries one primary code and zero or more
  secondary codes; free-text detail is optional and must not contain secrets.
- **Scope**: "Global" codes also force a trading-state transition; "Order"
  codes reject only the intent.

## 2. Codes

| Code | Scope | Trigger | Action | Operator evidence | Clearing condition |
|---|---|---|---|---|---|
| `RMS_TRADING_DISABLED` | Global | Trading state not permitting new intents (BOOT, SELF_TEST, DATA_WARMUP, HALTED, RECONCILING, DISABLED) | Reject | Current state, last transition + cause | Human-approved transition to a trading state |
| `RMS_KILL_SWITCH` | Global | Kill switch active | Reject; cancels per policy | Activation time, actor, reason | Human re-enable after recovery checklist |
| `RMS_INSTRUMENT_DENIED` | Order | Instrument/strategy/order type/mode not allow-listed | Reject | Intent, allow-list version | Approved config change |
| `RMS_MARKET_STALE` | Order (Global if widespread) | Reference data older than max age | Reject; HALT if feed-wide | Data age, threshold, feed health | Fresh valid data for configured period |
| `RMS_MARKET_INVALID` | Order | Crossed/zero/negative/out-of-sequence data | Reject | Offending event IDs | Valid data resumes |
| `RMS_PRICE_BAND` | Order | Price outside allowed deviation or no reference | Reject | Price, reference, band | New intent within band |
| `RMS_ORDER_SIZE` | Order | Qty below min / above max / not a valid lot multiple (lot rules `CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION`) | Reject | Qty, limits | New compliant intent |
| `RMS_NOTIONAL_LIMIT` | Order | Order notional above limit | Reject | Notional, limit | New compliant intent |
| `RMS_OPEN_ORDER_LIMIT` | Order | Open-order count at limit | Reject | Count, limit | Open orders drop below limit |
| `RMS_ORDER_RATE` | Order | Rate window exceeded | Reject | Window counts | Window rolls below limit |
| `RMS_POSITION_LIMIT` | Order | Worst-case post-trade position above limit | Reject | Position, working qty, limit | Position reduced |
| `RMS_EXPOSURE_LIMIT` | Order | Aggregate exposure above limit | Reject | Exposure by level | Exposure reduced |
| `RMS_DAILY_LOSS` | Global | Daily loss at/above limit | Reject risk-increasing; HALT per policy | PnL breakdown, limit | New session + human review |
| `RMS_DRAWDOWN` | Global | Drawdown at/above limit | Reject risk-increasing; HALT per policy | Peak, current, limit | Human review and approval |
| `RMS_MARGIN` | Order | Insufficient or unknown margin | Reject | Required vs available, source time | Fresh margin data sufficient |
| `RMS_DUPLICATE_INTENT` | Order | Intent idempotency key already seen | Reject | Prior decision ID | None (by design) |
| `RMS_DUPLICATE_ORDER` | Order | Client order ID already used or equivalent live order exists | Reject; alert | Existing order ID/state | None (by design) |
| `RMS_EXECUTION_DEGRADED` | Global | Execution adapter disconnected/unhealthy | Reject; HALT | Health history | Reconnect + reconciliation MATCH + human enable |
| `RMS_AUDIT_UNAVAILABLE` | Global | Journal write failed / not durable / disk low | Reject; HALT | Journal error, disk state | Journal verified writable + human enable |
| `RMS_RECONCILIATION_REQUIRED` | Global | Unknown order state, mismatch, or post-restart | Reject | Unresolved items list | Reconciliation MATCH + human enable |
| `RMS_CONFIG_INVALID` | Global | Config missing, schema-invalid, checksum/version mismatch | Reject; DISABLE | Expected vs actual version/checksum | Approved config loaded + restart |
| `RMS_TIME_UNRELIABLE` | Global | Clock sync lost, jump, or drift beyond threshold | Reject; HALT | Clock source, offset | Stable time for configured period + human enable |

## 3. Machine-readable form (illustrative)

```yaml
# Illustrative only. Not a runtime config file.
- code: RMS_MARKET_STALE
  scope: order
  halts: conditional
  retryable_by_strategy: false
```

`retryable_by_strategy` is `false` for all codes: a strategy may submit a *new*
intent, but no component auto-resubmits a rejected one.

## 4. Acceptance criteria

- [ ] All 22 required codes present with trigger, action, evidence, clearing.
- [ ] Every RMS invariant maps to at least one code.
- [ ] Codes appear verbatim in future tests (TPLAT-020).
