# Runbook: Kill Switch and Recovery

Status: DRAFT (TPLAT-001). Applies to future PAPER/SHADOW and, if ever
authorized, LIMITED_LIVE/LIVE. Broker-side actions are
`CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION`.

## 1. Kill-switch semantics

1. **Immediate halt**: global state → HALTED. Activation is journaled first
   where possible; if the journal is unavailable, halt anyway and record to a
   secondary local sink.
2. **Block new intent**: RMS rejects every new intent with `RMS_KILL_SWITCH`.
3. **Working orders**: handled **only** per a pre-approved policy. No ad-hoc
   flattening or new hedging orders are sent automatically.
   - **PAPER / SHADOW (mandatory, resolved by TPLAT-002):** on activation,
     1. block all new intents immediately;
     2. cancel all locally simulated or shadow-tracked working orders;
     3. preserve audit evidence;
     4. require explicit human re-enable before resumption;
     5. perform no real-order action of any kind.
   - **Future LIMITED_LIVE / LIVE:** working-order treatment requires a
     separately approved policy (`emergency.kill_switch_cancel_policy`, e.g.
     `CANCEL_ALL`, `CANCEL_RISK_INCREASING`, or `LEAVE_WORKING`). No live
     policy is approved and none exists in this repository.
4. **Reconcile**: after cancels settle or time out, enter RECONCILING.
5. **Preserve evidence**: freeze journal segment, logs, config version, build
   ID; do not delete or rotate.
6. **Alert**: notify operators with cause, time, open-order and position
   summary.
7. **Human re-enable**: only a human operator can leave HALTED, after the
   recovery checklist.

Activation sources: operator command, any fail-closed trigger, loss/drawdown
breach per policy. Agents cannot activate or deactivate in any live context.

## 2. Scenarios

| Scenario | Immediate action | Recovery requirement |
|---|---|---|
| Process crash | On restart: BOOT; all prior non-terminal orders treated as unknown | Journal replay + external reconciliation MATCH |
| Host reboot | Same as crash; verify clock and disk first | As above + clock check |
| Stale / missing data | HALT new intents (`RMS_MARKET_STALE`) | Fresh valid data for configured period |
| Broker / execution disconnect | HALT; orders → `RECONCILIATION_REQUIRED` | Reconnect, query open orders/positions, MATCH |
| Disk / audit failure | HALT (`RMS_AUDIT_UNAVAILABLE`); nothing sent | Journal verified writable; gap documented |
| Time error | HALT (`RMS_TIME_UNRELIABLE`) | Clock stable within threshold for configured period |
| Config mismatch | DISABLED (`RMS_CONFIG_INVALID`) | Approved config loaded, restart |
| External / manual order detected | HALT; treat as reconciliation mismatch | Human classifies the order; positions re-baselined with record |
| Position mismatch | HALT (`RMS_RECONCILIATION_REQUIRED`) | Root cause documented; human-approved correction |
| Unknown order state | HALT (`ORDER_STATE_UNKNOWN`); a send with no acknowledgement before its timeout stays `SUBMITTED_UNKNOWN`; cancel requested per section 1.3 only | Order state confirmed by external query and reconciliation MATCH; human enable |
| Invalid order transition | HALT (`INVALID_ORDER_TRANSITION`); the order goes to `RECONCILIATION_REQUIRED` | Invariant violation recorded in the incident note; reconciliation MATCH; human enable |
| Operator kill command | HALT (`KILL_SWITCH`, operator recorded); RMS rejects with `RMS_KILL_SWITCH`; cancels per section 1.3 only | Recovery checklist (section 3); reset by an operator, then `OPERATOR_RECOVERY`, MATCH, human enable |
| Persistent journal failure | DISABLED (`JOURNAL_WRITE_FAILURE_PERSISTENT`); while the journal cannot be written, records go to the secondary sink (section 1.1) and a kill-switch reset is refused | Journal verified writable; gap documented; restart to BOOT |

## 3. Recovery checklist

- [ ] Cause identified and recorded in an incident note (no secrets).
- [ ] Evidence preserved (journal segment IDs, config version, build ID).
- [ ] Clock source healthy and within threshold.
- [ ] Journal writable; free disk above threshold.
- [ ] Active config version/checksum matches the approved change record.
- [ ] Market data fresh and valid for all allow-listed instruments.
- [ ] Execution adapter healthy (future live modes).
- [ ] Every order in a terminal state or confirmed working with known state.
- [ ] Internal positions equal external positions (future live modes).
- [ ] Reconciliation result MATCH journaled.
- [ ] Human operator re-enable recorded with name/role, time, and reason.
- [ ] Resume into the lowest appropriate mode (PAPER/SHADOW before any future
      live mode).

## 4. Do NOT resume if

- Any order remains `SUBMITTED_UNKNOWN` or `RECONCILIATION_REQUIRED`.
- Reconciliation is MISMATCH or could not run.
- The root cause is unknown.
- The journal has an unexplained gap.
- Config or build differs from the approved record.
- Clock reliability is unconfirmed.
- The operator performing re-enable is the same actor who caused an unreviewed
  config change.
- Any open compliance question blocks the mode being resumed.

## 5. Acceptance criteria

- [x] Every fail-closed trigger in `trading-state-machine.md` has a scenario row.
      TPLAT-043 added the rows for an unknown order state, an invalid order
      transition, an operator kill command, and a persistent journal failure;
      `kill_switch_test` simulates every `FailClosedCause` and checks that
      each of the 13 rows is simulated.
- [x] Cancel behaviour references pre-approved policy only. TPLAT-040
      implements only the mandatory PAPER/SHADOW policy of section 1.3: a
      cancel for each registered working order through the execution port; no
      new, flattening, or hedging order. No live policy exists.
- [x] Re-enable is human-only. TPLAT-040: only `KillSwitchController::reset()`
      clears the latch; it needs an `OperatorAuthority` that only the
      operator-control plane can create, for a valid operator ID, and it is
      journaled before the latch clears. The trading state then still needs
      `OPERATOR_RECOVERY`, a reconciliation `MATCH`, and `HUMAN_ENABLE`.
      Offline this is a structural control, not authentication.
- [x] Each section 2 scenario is simulated offline (TPLAT-040,
      `kill_switch_test`).
