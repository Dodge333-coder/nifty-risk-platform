# System Context

Status: DRAFT (TPLAT-001) — requires independent review (TPLAT-002).

## 1. Current capability statement

This repository contains **no live capability**. There is no market-data
connection, no broker or execution integration, no credential handling, no
scheduler, and no order-sending code. Every description of a live mode below is
a design target that requires separate review, external confirmation
(the open-questions register), and explicit human approval.

## 2. Planes

| Plane | Responsibility | Owns | Must never |
|---|---|---|---|
| Market-data plane | Ingest, normalise, timestamp, validate, and record market events; serve replay | `MarketEvent`, `MarketState`, feed health | Emit orders; hold order/credential state |
| Compute / strategy plane | Deterministic computation of `StrategyIntent` from `MarketState` and positions | Strategy code, signal state | Call an execution adapter; read credentials; mutate risk config |
| RMS / control plane | Independent pre-trade risk decision on every `OrderIntent`; kill switch; global trading state | `RiskDecision`, trading state machine, risk config | Be bypassed; depend on strategy code; perform network I/O inside a decision |
| Execution-adapter plane | Translate a risk-approved `ExecutionRequest` into a venue/broker action; report `OrderEvent`s | Adapter session, venue order IDs | Create, alter, or re-approve orders; retry ambiguous submissions silently |
| Audit / reconciliation plane | Append-only journal of every decision and event; compare internal vs. external state | `AuditEvent`, `ReconciliationResult`, `PositionSnapshot` | Be optional; drop events silently |
| Observability plane | Metrics, health, alerts, dashboards (read-only) | Health signals, alerts | Place, amend, or cancel orders |
| Operator-control plane | Human commands: halt, kill switch, re-enable, mode change, config approval | Authenticated operator actions (future) | Be reachable by agents or strategies |

**Data plane** = market-data + compute planes (high volume, no authority to
trade). **Order/control plane** = RMS + execution-adapter + operator-control
planes (low volume, authority-bearing). Audit and observability observe both.

## 3. Operating modes

| Mode | Market input | Order output | Real money | Status |
|---|---|---|---|---|
| SIMULATION | Synthetic generator | Simulated matcher | No | Future, in-repo |
| REPLAY | Recorded journal, deterministic clock | Simulated matcher | No | Future, in-repo |
| PAPER | Live or delayed market data (future) | Simulated matcher | No | Future; needs data approval |
| SHADOW | Live market data (future) | Intents computed, RMS evaluated, **never sent** | No | Future; needs data approval |
| LIMITED_LIVE | Live | Real orders under reduced limits | Yes | **Not implemented, not authorized** |
| LIVE | Live | Real orders under full approved limits | Yes | **Not implemented, not authorized** |

Mode is a property of the global trading state machine
(`trading-state-machine.md`). Mode is selected by the operator-control plane,
never by a strategy, config default, or agent.

## 4. Context diagram

```mermaid
flowchart LR
    subgraph DataPlane[Data plane]
        MD[Market-data ingest / replay] --> MS[MarketState]
        MS --> ST[Strategy compute]
    end
    subgraph ControlPlane[Order / control plane]
        ST -- OrderIntent --> RMS[Independent RMS]
        RMS -- RiskDecision approved --> EX[Execution adapter\nmock / sim / future broker]
        OP[Operator control] -- halt / enable / mode --> RMS
    end
    EX -- OrderEvent --> RMS
    EX -- OrderEvent --> AUD[(Append-only audit journal)]
    RMS -- RiskDecision --> AUD
    MD -- MarketEvent --> AUD
    AUD --> REC[Reconciliation]
    REC -- ReconciliationResult --> RMS
    AUD --> OBS[Observability read-only]
    EX -. future, broker/API TBD .-> BRK[(Broker / exchange\nCONFIRM_WITH_BROKER_OR_API_DOCUMENTATION)]
```

## 5. Trust boundaries

| Boundary | Crossing rule |
|---|---|
| TB1: External feed → market-data plane | All input untrusted; validate schema, sequence, timestamps, prices before use |
| TB2: Strategy → RMS | Strategy output is an untrusted *request*; RMS re-derives all checks from its own state |
| TB3: RMS → execution adapter | Only an immutable, RMS-signed/identified `ExecutionRequest` crosses; adapter verifies it is approved and unexpired |
| TB4: Execution adapter → broker (future) | External; all responses untrusted; ambiguous outcome ⇒ `SUBMITTED_UNKNOWN` |
| TB5: Operator → control plane | Human-only; authenticated (mechanism future); every action audited |
| TB6: Agents / developers → repository | No secrets, no live access, no protected-branch writes (ADR-0001) |

## 6. Prohibited credential flow

- Credentials never enter source control, docs, config files, logs, audit
  events, test fixtures, or agent context.
- Only the execution-adapter plane (future) and, if required, the market-data
  plane may receive credentials, at runtime, from an operator-managed secret
  store whose mechanism is **not yet designed**.
- Strategy, RMS, audit, observability, and replay components must be able to
  run with **zero** credentials present.
- Any log line or audit field that could carry a token must be redacted at the
  adapter boundary.

## 7. Global fail-closed rule

Any of the following blocks new order intent (details in
`rms-invariants.md` and `kill-switch-and-recovery.md`): stale or invalid
market data, audit journal write failure, time uncertainty, execution
disconnect, unknown order state, configuration mismatch, process restart, and
reconciliation mismatch.

## 8. Acceptance criteria

- [ ] Every plane has an owner, responsibilities, and prohibitions.
- [ ] Data plane has no path to an execution adapter that avoids RMS.
- [ ] LIMITED_LIVE and LIVE are labelled not implemented / not authorized.
- [ ] Credential flow is limited to future adapter runtime only.
- [ ] Reviewed and approved in TPLAT-002.
