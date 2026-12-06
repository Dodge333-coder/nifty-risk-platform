# Component Boundaries and Domain Contracts

Status: DRAFT (TPLAT-001). Conceptual only — no code, no field types fixed.

## 1. Immutable domain contracts

All contracts are immutable value objects once constructed. Every contract
carries: a unique ID, a monotonic sequence number from its producer, a
producer timestamp, and the risk-config version / build ID where applicable.

| Contract | Producer | Consumers | Purpose (conceptual fields) |
|---|---|---|---|
| `MarketEvent` | Market-data plane | MarketState builder, audit | Instrument key, event type, price/size fields, exchange time, receive time, sequence |
| `MarketState` | MarketState builder | Strategy, RMS | Snapshot per instrument: last valid prices, freshness age, validity flags |
| `StrategyIntent` | Strategy | Intent→order translator | Strategy ID, desired direction/exposure, rationale tag, input `MarketState` ID |
| `OrderIntent` | Translator (compute plane) | RMS only | Client intent ID, instrument, side, quantity, order type, limit price, strategy ID |
| `RiskDecision` | RMS | Execution gateway, audit | Intent ID, APPROVED/REJECTED, rejection code(s), config version, decision time, expiry |
| `ExecutionRequest` | RMS (on approval only) | Execution adapter | Client order ID, approved order fields copied verbatim, `RiskDecision` ID, expiry |
| `OrderEvent` | Execution adapter / simulator | Order state machine, RMS, audit | Client order ID, external order ID (if any), event type, fill qty/price, event time |
| `PositionSnapshot` | Position keeper; external source (future) | RMS, reconciliation | Positions, open orders, realised/unrealised PnL, source, as-of time |
| `ReconciliationResult` | Reconciliation | RMS, trading state machine, audit | MATCH / MISMATCH, per-item differences, sources compared, as-of time |
| `AuditEvent` | Every component | Journal | Envelope: type, payload hash, producer, sequence, time, previous-event hash |

## 2. Allowed dependency direction

```text
        domain-contracts   (no dependencies)
              ^
   +----------+-----------+-------------+-------------+
   |          |           |             |             |
market-data  strategy    rms        execution-api   audit-api
   ^          ^           ^         (interface)       ^
   |          |           |             ^             |
   +----------+-----+-----+             |             |
                    |              adapters:          |
               orchestration     mock / sim /         |
               (wires via DI)    future-broker -------+
```

Rules:

1. `domain-contracts` depends on nothing platform-specific.
2. `strategy` depends only on `domain-contracts`. It must not depend on `rms`,
   `execution-api`, any adapter, or any I/O library.
3. `rms` depends only on `domain-contracts` and injected read-only ports
   (clock, state views, config). It must not depend on `strategy` or adapters.
4. Adapters implement `execution-api`; nothing except the orchestration layer
   depends on a concrete adapter.
5. Cyclic dependencies are forbidden and must be checked in CI (TPLAT-004).

## 3. Non-bypass rules

- **R1.** The strategy cannot call an execution adapter directly. It has no
  reference to one and its build target cannot link one.
- **R2.** The only constructor path for `ExecutionRequest` is inside RMS, after
  an APPROVED `RiskDecision` has been durably journaled.
- **R3.** The execution adapter accepts only an `ExecutionRequest`. It verifies
  the linked `RiskDecision` ID exists, is APPROVED, and is unexpired, and it
  cannot modify fields, split, re-price, re-size, or re-create an approval.
- **R4.** Any adapter-side transformation required by the venue (e.g. tick
  rounding) that would change economic terms must be rejected back to RMS,
  not applied silently.
- **R5.** Cancel requests also pass through RMS (a cancel is always permitted
  under kill-switch policy, but still journaled and rate-limited).

## 4. Dependency injection and mockability

- Every external effect is behind an interface (port): clock, market feed,
  execution, position source, journal storage, alert sink, config source.
- Each port has at least a deterministic fake, used in unit and replay tests.
- Components receive ports via constructor injection; no global singletons,
  no ambient clock, no environment-variable reads inside domain logic.
- Replay must be bit-for-bit reproducible given the same journal, config
  version, and build.
- The mock execution adapter must be able to script: ack, reject, partial fill,
  full fill, cancel race, timeout, disconnect, duplicate event, out-of-order
  event, and unknown order.

## 5. Future broker adapter (Dhan / XTS)

Everything about a future Dhan market-data or XTS Symphony Interactive
execution adapter is `CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION`, including:
authentication, session lifecycle, order-ID semantics, idempotency support,
event completeness and ordering, rate limits, error codes, and cancel/modify
semantics. No adapter work begins before the open-questions register
items are answered and recorded.

## 6. Acceptance criteria

- [ ] Each contract has a single producer.
- [ ] Dependency graph has no path strategy → adapter.
- [ ] `ExecutionRequest` construction is restricted to RMS.
- [ ] Mock adapter scenario list covers every order-state-machine edge.
- [ ] No broker-specific behavior is asserted as fact.
