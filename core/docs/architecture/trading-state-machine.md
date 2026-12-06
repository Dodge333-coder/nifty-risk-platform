# Global Trading State Machine

Status: DRAFT (TPLAT-001).

**LIMITED_LIVE and LIVE are future modes. They are not implemented and not
authorized.** No code path to them may exist until a dedicated, human-approved
ticket after Phase 4 and completion of the open-questions register.

## 1. States

| State | Meaning | New order intents |
|---|---|---|
| `BOOT` | Process start; load build ID, config, journal | Blocked |
| `SELF_TEST` | Validate config checksum/schema, clock, journal writability, ports | Blocked |
| `DATA_WARMUP` | Build `MarketState`; wait until freshness/validity thresholds met | Blocked |
| `REPLAY` | Deterministic replay from journal with simulated clock and matcher | Simulated only |
| `PAPER` | Market data in, simulated fills out | Simulated only |
| `SHADOW` | Market data in, RMS evaluated, intents journaled, nothing sent | Never sent |
| `LIMITED_LIVE` | Future: real orders under reduced limits | Future only |
| `LIVE` | Future: real orders under full approved limits | Future only |
| `HALTED` | Stopped due to failure or kill switch; cancels per policy only | Blocked |
| `RECONCILING` | Comparing internal and external state | Blocked |
| `DISABLED` | Hard stop; requires human action and restart to leave | Blocked |

## 2. Transitions

| From | To | Trigger | Guard |
|---|---|---|---|
| (process start) | BOOT | Start / restart | Always. **Restart never resumes a trading state.** |
| BOOT | SELF_TEST | Build/config loaded | Config parsed |
| BOOT | DISABLED | Config missing/invalid, journal unopenable | — |
| SELF_TEST | DATA_WARMUP | All self-tests pass | Mode ≠ REPLAY |
| SELF_TEST | REPLAY | All self-tests pass | Operator selected replay |
| SELF_TEST | DISABLED | Any self-test fails | — |
| DATA_WARMUP | RECONCILING | Warm-up complete | Required after every BOOT |
| RECONCILING | PAPER / SHADOW | Reconciliation MATCH | Human enable recorded |
| RECONCILING | LIMITED_LIVE | Reconciliation MATCH | Future only; human enable + approved limits |
| RECONCILING | HALTED | Reconciliation MISMATCH or unavailable | — |
| PAPER | SHADOW | Operator mode change | Human action |
| SHADOW | LIMITED_LIVE | Operator mode change | Future only; see banner |
| LIMITED_LIVE | LIVE | Operator mode change | Future only; see banner |
| PAPER, SHADOW, LIMITED_LIVE, LIVE | HALTED | Any fail-closed trigger (section 3) or kill switch | Automatic |
| LIVE | LIMITED_LIVE | Operator de-escalation | Human action |
| HALTED | RECONCILING | Operator requests recovery | Human action; trigger cause cleared |
| HALTED | DISABLED | Unrecoverable fault or operator | — |
| REPLAY | DISABLED | Replay complete or error | Always; the only exit from REPLAY |
| Any | DISABLED | Operator hard stop | Human action |
| DISABLED | (exit) | Operator shutdown | Leaving DISABLED requires restart → BOOT |

Forbidden: any transition into LIMITED_LIVE or LIVE from anything except
RECONCILING or the next-lower mode; any automatic transition *upward* in risk;
any transition out of HALTED/RECONCILING without a recorded human enable.

REPLAY rule (resolved by TPLAT-002): REPLAY ends only in DISABLED. It never
transitions automatically into PAPER, SHADOW, LIMITED_LIVE, or LIVE. Leaving
DISABLED, or selecting any next operating mode, requires a separate explicit
operator action and human enablement, starting again from BOOT.

```mermaid
stateDiagram-v2
    [*] --> BOOT
    BOOT --> SELF_TEST
    BOOT --> DISABLED
    SELF_TEST --> DATA_WARMUP
    SELF_TEST --> REPLAY
    SELF_TEST --> DISABLED
    DATA_WARMUP --> RECONCILING
    RECONCILING --> PAPER : human enable
    RECONCILING --> SHADOW : human enable
    RECONCILING --> HALTED
    PAPER --> SHADOW : human
    SHADOW --> LIMITED_LIVE : FUTURE
    LIMITED_LIVE --> LIVE : FUTURE
    LIVE --> LIMITED_LIVE
    PAPER --> HALTED
    SHADOW --> HALTED
    LIMITED_LIVE --> HALTED
    LIVE --> HALTED
    HALTED --> RECONCILING : human
    HALTED --> DISABLED
    REPLAY --> DISABLED
    DISABLED --> [*]
```

## 3. Fail-closed triggers

| Condition | Target state |
|---|---|
| Stale or invalid market data beyond configured threshold | HALTED |
| Audit journal write failure or disk-full | HALTED (DISABLED if persistent) |
| Time uncertainty (clock jump, sync lost, drift beyond threshold) | HALTED |
| Execution disconnect | HALTED → RECONCILING (after human action) |
| Any order in unknown state | HALTED |
| Config checksum/version mismatch vs. approved record | DISABLED |
| Process restart | BOOT (never direct to trading) |
| Reconciliation mismatch | HALTED |
| Kill switch | HALTED |
| Invalid order-state transition | HALTED |

## 4. Acceptance criteria

- [ ] Every state lists allowed entries and exits.
- [ ] Restart always lands in BOOT.
- [ ] Every fail-closed trigger maps to HALTED or DISABLED.
- [ ] Resumption requires reconciliation MATCH plus human enable.
- [ ] LIMITED_LIVE/LIVE marked future, not implemented, not authorized.
