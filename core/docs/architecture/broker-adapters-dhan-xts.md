# Broker Adapter Requirements & Design Specification: DhanHQ v2 and Symphony XTS v2

Status: DRAFT (TPLAT-034), `IN_REVIEW`. Requirements and design
specification only; no code, no broker access.

## 1. Status and scope notice

This document is a **requirements and design specification**. In compliance
with `component-boundaries.md` section 5, **no broker behaviour is asserted
as verified fact**. Every broker endpoint, header, limit, status value, and
timing below is a **target integration hypothesis** taken from the candidate
answers in the open-questions register (TPLAT-034, all still
`CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION`). Each hypothesis must be
confirmed by the confirming party named there, verified against the offline
mock (`SimulatedMatcher`, `RecordedMarketData`), and formally onboarded
before any adapter code talks to a broker. Live deployment requires the
TPLAT-044 go/no-go.

What is **not** hypothetical: the platform rules this document cites
(order-state-machine, trading-state-machine, RMS invariants, component
boundaries, dependency rules) and the committed C++ types named in sections
5-7. Where a candidate broker behaviour conflicts with a platform rule, the
platform rule wins.

Scope:

- Two broker integrations: **DhanHQ v2** (execution and market data) and
  **Symphony XTS v2** (Interactive execution API and Market Data API; the
  XTS host differs by broker and is unconfirmed).
- Each integration is realised as adapters behind the committed ports:
  `execution::ExecutionPort` (`include/trading_platform/execution/execution_port.hpp`)
  and `market_data::MarketDataPort`
  (`include/trading_platform/market_data/market_data_port.hpp`).
- Out of scope: order modification (no modify events exist in the order state
  machine; see Q20), orchestration, kill-switch implementation (TPLAT-040),
  and any live or paper connection to a broker.

Legend used below: **[H]** = broker hypothesis (unconfirmed); **[P]** =
platform rule (committed) or platform-side design requirement set by this
specification (binding on the implementing tickets, independent of any
broker answer).

## 2. Layering, isolation, and invariant compliance

### 2.1 Placement

```
 domain_contracts  <--  execution_api     <--  adapter_dhan_execution / adapter_xts_execution
 domain_contracts  <--  market_data_api   <--  adapter_dhan_market_data / adapter_xts_market_data
                                                      ^
                                     orchestration (future) wires adapters via DI
```

- **[P]** Adapters sit strictly outside the domain core. `domain_contracts`,
  `rms`, `audit_api`, `replay`, and `reconciliation` never include adapter
  headers, network, TLS, JSON, or WebSocket code.
- **[P]** Dependency direction: an adapter may depend on
  `{execution_api, market_data_api, domain_contracts}` (plus `audit_api`
  where an explicit checker rule allows it, as for `adapter_sim_matcher` and
  `adapter_recorded_market_data`). Nothing in the core depends on an adapter.
- **[P]** `scripts/check_dependency_direction.py` today allows the generic
  `adapter_*` prefix only `{domain_contracts, execution_api, audit_api}`.
  An adapter that implements `MarketDataPort` needs an explicit rule (as
  `adapter_recorded_market_data` has). Design choice: **one target per port
  per broker** (the four names above), each with its own checker rule added
  in the ticket that creates it. No combined "broker" target implements
  both ports.
- **[P]** Adapters never construct `domain::ExecutionRequest`; they only
  accept one through `ExecutionPort::submit()`. Only RMS issues it.

### 2.2 Time

- **[P]** Adapters make no ambient clock calls. Every time reading comes from
  an injected `domain::Clock` (production: `adapters/system_clock.hpp`,
  which stays out of the domain; tests: `domain::ManualClock`).
- **[P]** Broker timestamps (`exchangeTime` and similar) are data, never the
  platform's clock. They are carried as event times; staleness and ordering
  are judged against the injected clock and the
  `domain::TimeReliabilityMonitor`.
- **[P]** A clock regression latches the adapter
  (`ExecutionError::CLOCK_REGRESSION`), as in `SimulatedMatcher`.

### 2.3 I/O and failure model

- **[P]** Network, TLS, and file I/O live only in adapter translation units.
- **[P]** Fail closed: any malformed, unexpected, or unmapped broker message
  is an error, never a guess. Unknown order status strings, missing fields,
  or out-of-range numbers are rejected and reported, and the order concerned
  goes to reconciliation.
- **[P]** No `assert` for runtime checks; checked arithmetic on quantities
  and prices; errors returned, not thrown, across the port (`noexcept`
  methods).

### 2.4 Threading model (design)

- **[P]** `ExecutionPort` and `MarketDataPort` are not thread-safe. Network
  receive threads (if any) must only enqueue raw frames; parsing into domain
  events happens on the caller's thread inside `advance_to(now)` so event
  order and times are deterministic for a given frame sequence and clock
  reading (replayable from a recording of frames).

## 3. DhanHQ v2 adapter specification (design target)

All items in this section are **[H]** unless marked **[P]**.

### 3.1 REST wire protocol

| Item | Candidate |
|---|---|
| Base URL | `https://api.dhan.co/v2/` |
| Headers | `access-token: <jwt_token>`, `client-id: <dhan_client_id>`, `Content-Type: application/json` |
| Place order | `POST /v2/orders` (body includes `correlationId: <correlation_id>`) |
| Cancel order | `DELETE /v2/orders/{order-id}` |
| Modify order | `PUT /v2/orders/{order-id}` (out of scope; section 1) |
| Order book | `GET /v2/orders` |
| Order by client ID | `GET /v2/orders/external/{correlation-id}` |
| Funds / margin | `GET /v2/funds` |
| Candidate order statuses | `TRANSIT`, `PENDING`, `REJECTED`, `CANCELLED`, `PART_TRADED`, `TRADED`, `EXPIRED` |
| Broker reject fields | `omsErrorCode`, `omsErrorDesc` |

### 3.2 Streaming protocols

- **Order updates:** JSON messages over WebSocket
  `wss://order-api.dhan.co/v2/order-update` (alternative: postback
  webhooks, which the platform does not plan to use because they need an
  inbound listener). Candidate delivery: at-least-once, with `exchangeTime`.
- **Market feed:** binary packets over WebSocket `wss://api-feed.dhan.co`.
  The packet layout (header, instrument identifier, message kinds, byte order,
  price scaling) is unconfirmed and must be captured from the broker's
  documentation before the decoder is written. **[P]** The decoder validates
  every length and field, rejects unknown message kinds, and emits
  `domain::MarketEvent` only through `MarketDataPort::on_event()`, where
  sequence and staleness checks (TPLAT-032) apply unchanged.

### 3.3 Session manager

- Token lifetime 24 hours (`expiryTime`); renewal `POST /app/renewToken`;
  generation `POST https://auth.dhan.co/app/generateAccessToken`; static IP
  registration `POST /app/setIP`.
- **[P]** The session manager reads the token from the environment
  (section 7) and never logs it. It schedules renewal from the injected
  clock, before expiry, with a margin set in config.
- **[P]** A failed renewal, an HTTP 401, or an expired token is an execution
  disconnect: `submit()` and `request_cancel()` return
  `ExecutionError::VENUE_UNREACHABLE`, in-flight sends become
  `SEND_UNKNOWN` events, and orchestration applies
  `FailClosedCause::EXECUTION_DISCONNECT`. Resting orders are assumed live
  (Q02) and reconciliation is required after the session is restored.

### 3.4 Rate limiting

- Candidate limits: order APIs 10/s, 250/min, 1,000/h, 7,000/day; 25
  modifications per order; data APIs 5/s, 100,000/day; quote APIs 1/s.
- **[P]** Design: one token bucket per window (second, minute, hour, day)
  per endpoint class; a send needs a token from every bucket. Buckets are
  refilled from the injected clock only. The configured capacity is the
  confirmed limit minus a safety margin, and the RMS `RMS_ORDER_RATE` limit
  is set at or below it so that RMS rejects first.
- **[P]** An exhausted bucket refuses the call locally (no network request);
  a broker HTTP 429 is treated as a send-outcome-unknown for that order
  (the request may have been counted and processed) and the order goes to
  `SUBMITTED_UNKNOWN`.

### 3.5 Idempotency and in-flight tracking

- `correlationId` (candidate: alphanumeric, `_`, `-`, maximum 30 characters)
  is derived deterministically from the platform's `domain::OrderId`; the
  mapping is one-to-one and journaled with the order.
- **[P]** Broker-side duplicate rejection is **not** relied on (Q05
  unconfirmed); `ExecutionError::DUPLICATE_CLIENT_ORDER_ID` from the
  adapter's own ledger is the guard.
- **[P]** Timeout handling: see section 5.1. The query
  `GET /v2/orders/external/{correlation-id}` is used only to resolve
  `SUBMITTED_UNKNOWN` via reconciliation; its result is mapped as in
  section 6.2.

### 3.6 Error taxonomy mapping

See section 5.2 for the full table. Summary: transport failures map to
`ExecutionError::VENUE_UNREACHABLE` (call not made) or a `SEND_UNKNOWN`
event (call made, outcome unknown); broker rejects of a sent order map to a
`REJECT` event; nothing maps to `domain::RejectionCode`.

## 4. Symphony XTS v2 adapter specification (design target)

All items in this section are **[H]** unless marked **[P]**.

### 4.1 REST wire protocol

| Item | Candidate |
|---|---|
| Base URL | Broker-specific XTS host (unconfirmed) |
| Login | `POST /interactive/user/session` with `appKey: <app_key>`, `secretKey: <secret_key>` |
| Logout | `DELETE /interactive/user/session` |
| Auth header | `authorization: <session_token>` |
| Place order | `POST /interactive/orders` (body includes `orderUniqueIdentifier: <correlation_id>`) |
| Cancel order | `DELETE /interactive/orders` with `appOrderID` |
| Cancel all | `POST /interactive/orders/cancelall` |
| Order book | `GET /interactive/orders` |
| Balance / margin | `GET /interactive/user/balance` |

### 4.2 Socket.IO streams

- Interactive stream: order and trade events over Socket.IO, authenticated
  with the session token. Market data: a separate Socket.IO connection on
  the Market Data API with its own session.
- **[P]** Socket.IO framing, reconnection, and heartbeat live entirely in the
  adapter. A missed heartbeat or a closed connection is a disconnect:
  orchestration applies `FailClosedCause::EXECUTION_DISCONNECT` (execution)
  or the market-data staleness rules (market data), and reconciliation is
  required before trading resumes.
- **[H] Interactive change log 1.160-1.162 (TPLAT-087).** Which Interactive
  build the broker runs is not known, so both forms are accepted and anything
  else is refused:
  - `AppOrderID` is a JSON integer (earlier builds) or a JSON string of
    canonical decimal digits (1.160 and later), at most 2^64-1, no sign, no
    leading zero. Both forms give the same canonical `ExternalOrderId` text, so
    the cancel echo, the order book, and the cancel query are unchanged. This
    applies to the Socket.IO translator (order and trade events) and the REST
    translator (placement response, cancel echo, order book).
  - Venue times are information only. `ExchangeTransactTime` (order and trade
    events) and `LastExecutionTransactTime` (trade events) are read in exactly
    three forms: `DD-MM-YYYY HH:MM:SS.mmm` (1.160 and later), and
    `YYYY-MM-DDTHH:MM:SS` with or without a `+HH:MM` / `-HH:MM` offset
    (earlier builds). They are calendar-checked and converted to UTC with the
    injected `venue_clock_offset` (19,800 s for India, at most 14 hours either
    way; a written offset takes precedence). They travel in
    `FrameTranslation`, never in `domain::OrderEvent`, so risk, journal, and
    replay inputs do not change. A missing or unreadable venue time leaves the
    event unchanged and is counted; it is never a refusal.
  - The fill-lag report (`assess_fill_lag`, `FillLagSummary`) compares the
    last execution time with the local receive time against injected
    thresholds (suggested at the composition root: warn 500 ms, breach 2 s,
    clock skew beyond 1 s negative). The lag includes the difference between
    the local and exchange clocks. The report never halts and never feeds risk.

### 4.3 Session manager

- `appKey` / `secretKey` login; session valid for the trading day (24 hours
  / end of day, candidate). **[P]** Same fail-closed rules as section 3.3;
  the interactive and market-data sessions are managed and failed
  independently.

### 4.4 Rate limiting

- Candidate limits: order API 10/s; balance, profile, order book, trade book
  1/s; cancel-all 1/s.
- **[P]** Same token-bucket design as section 3.4. The order-book query
  (1/s) bounds how often reconciliation can poll; the reconciliation
  policy's `max_view_age` must allow for it.

### 4.5 Idempotency

- `orderUniqueIdentifier` (candidate length "20-30" characters; exact limit
  unknown) derived from `domain::OrderId` as in section 3.5. **[P]** The
  derived identifier must fit the confirmed limit; if it cannot, the adapter
  refuses to start (configuration error), never truncates.

### 4.6 Error taxonomy mapping

As section 3.6 and section 5.2.

### 4.7 XTS Market Data API binary feed (TPLAT-085)

Offline decoder only (ADR-0004 Addendum 2, E1-A2 and E2-A2):
`adapter_xts_market_data` implements `MarketDataPort` over the binary
attachments that `SocketIoTransportPort` delivers with each event. Every row
below is **[H]**, cited in `xts_md_wire_citations` (Q04, Q21; XTS-29). Evidence:
the XTS API change log for releases 1.160 to 1.162 (both price encodings) and a
read-only capture of 2026-10-06 (binary64 encoding; 52,138 derivatives packets,
values equal to the DhanHQ recording at the same seconds). No host, path, key,
or event name is written here or in code; event names, the encoding, the price
divisors, and the venue clock offset are injected configuration.

| Item | Hypothesis |
|---|---|
| Attachment | One or more packets back to back; the transport strips the Engine.IO binary prefix |
| Packet header | compression flag u8 (0 plain, 1 raw DEFLATE), code u16, segment i16, instrument i32, book type i16, market type i16, uncompressed size u16, compressed size u16 (flag 1 only): 15 or 17 bytes, little-endian |
| Compression | Raw DEFLATE (RFC 1951, no zlib header); in-tree inflater, fail closed (Gate 0 ruling 1) |
| Decoded codes | 1501 touchline, 1502 market depth; every other code is counted, never decoded |
| Message header | code u16, version u16 (4 in both builds; below 4 refused), application type u16, token u64, sequence u64, skip i32, segment i16, instrument i32, exchange time u64: 40 bytes; code, segment, and instrument must repeat the packet header |
| Depth row | size i64, price (binary64, or i32 divided by the segment's divisor), orders u32, flag i16: 22 or 18 bytes |
| 1502 body | bid count i32 (must be 5), bid rows, ask count i32 (must be 5), ask rows, touchline bid and ask rows |
| Trade block | last update time u64, last price, last quantity i64, buy and sell totals i64, cumulative volume i64, average price, last trade time i64, session statistics (not read) |
| Sizes | binary64: 1501 204 bytes, 1502 432 (measured); integer with divisor: 1501 160, 1502 348 (change log). The size must match the configured encoding exactly; the encoding is never inferred |
| Times | Seconds since 1980-01-01 on the venue wall clock (IST: receive minus exchange time = -19,800 s within 1 s, measured); the offset is injected |
| Venue sequence | Repeats on 1501 (99.8 % of packets) and runs in separate ranges per code: not a feed sequence. A number below the last one seen per (code, instrument) drops the packet and marks the instrument out of sequence |

**[P]** Translation (Gate 0 rulings 2-4): change-only emission (BEST_BID or
BEST_ASK when price or size changes, unless the packet is older than the last
applied one; TRADE when cumulative volume and last trade time advance),
adapter-assigned feed sequences per instrument, depth levels two to five
decoded and validated but not emitted, derivatives segment only. Connection,
heartbeat, gap, and latch rules are those of the DhanHQ adapter (section 3.2).

### 4.8 Dual-feed merge (TPLAT-086)

Offline merge only (ADR-0004 Addendum 2, A2-3): `market_data_merge` implements
`MarketDataPort` over two feed sources, DhanHQ (primary) and XTS market data
(secondary). It is not an adapter and links none: each adapter is given one of
the merge's `MarketEventSink`s through its configuration (`sink`, null by
default, so an adapter without one behaves exactly as before, digest
included) and reports after the fact what it applied (`on_applied`), a
decoded packet that changed nothing (`on_unchanged`, XTS only: it emits on
change only), and every gap or latch (`on_gap`). Only tests use the merge
until a composition root wires it (LIVE-TR-008).

| Rule | Behaviour |
|---|---|
| Slots | One per instrument and event type (TRADE, BEST_BID, BEST_ASK), remembering its last N applied values (price, size, receive time, feed); N injected, 1 to 16 (Gate 0: 8) |
| First arrival | A value equal to a remembered one within W of its receive time (injected, up to 60 s; Gate 0: 2 s) is a match and is never applied: the first match by the other feed confirms it and credits the lead to the feed that brought it. Anything else is a change, applied with the merge's own identity and a merged feed sequence (1, 2, 3, ... per instrument) |
| Late values | A match of an older remembered value is counted late and never reverts the slot. A genuine A, B, A move inside W is suppressed the same way (the cost of the guard) |
| Invalid values | A price that is not positive or a negative size is a change that flags the slot invalid; it is never remembered, and any valid value clears the flag |
| Disagreements | TRADE only: a change at the same exchange time as the other feed's newest value, at another price. DhanHQ stamps quotes with the last trade time, so quotes are never compared. Whether both sources put trade times on the same clock is **not confirmed** (LIVE-TR-008 measurement) |
| Freshness | Per feed and instrument: the last applied, matched, or unchanged report, at most the staleness limit old, and no gap of that feed since. The merged age is the latest of any accepted report, so a source repeating a value keeps the state current |
| Failover | Injected switch (A2-3), **off** by the Gate 0 recommendation: a stale or gapped DhanHQ feed makes the instrument stale or out of sequence whatever XTS reports. On: either feed fresh is enough |
| Direct events | `on_event()` applies an observation from neither feed (tests, replay) under the same slot rules, crediting no feed and refreshing no feed |
| Statistics | Per feed and event type: observations, wins, confirmations, repeats, late, unconfirmed (forgotten without a confirmation), disagreements, invalid, refused, and the lead histogram (injected bounds; p50 and p90 read as bucket upper bounds; count, sum, maximum). Per feed: unchanged reports, gaps, last observation, longest silence. Lead resolution is the pump cadence |

## 5. Critical safety invariants and fail-closed rules

### 5.1 Q06 timeout rule

**[P]** Restating `order-state-machine.md` (line 101: "Timeout never implies
'not sent'. Move to `SUBMITTED_UNKNOWN`; **no automatic resend**") and
INV-15 ("No silent retry"):

- A network timeout, a dropped connection mid-request, an HTTP 5xx or 429
  after the request left the process, or an **HTTP 404 on the external
  query** **never** implies the order was not sent and **never** permits
  automatic resubmission.
- The adapter emits `domain::OrderEventType::SEND_UNKNOWN` (order state
  machine `SEND_OUTCOME_UNKNOWN`); the order moves to `SUBMITTED_UNKNOWN`.
- While any order is unresolved, RMS refuses every intent
  (`RiskInputs::unresolved_order_count > 0`, proven end to end in
  TPLAT-033).
- The order is resolved only by reconciliation (a matching external record,
  mapped by `reconciliation::resolution_input()`) or by a human operator. An
  order the venue does not report stays unresolved and blocking.
- The only case where "not sent" is certain is a refusal before any byte left
  the process (local rate-limit refusal, session known expired, connection
  known down); the adapter then returns an `ExecutionError` from `submit()`
  and the order never reaches `SUBMISSION_PENDING`.

### 5.2 Enum conformance

**[P]** Broker outcomes map only to committed domain types. There is no
`OrderRejectionReason` type, and none is added by this specification. The
TPLAT-034 gate's example values `REJECTED_BY_VENUE = 6` and `TIMEOUT = 14`
do not exist in `ExecutionError` (6 is `RESOURCE_EXHAUSTED`, 14 is
`FILL_TYPE_MISMATCH`); the table uses the committed values.

| Broker situation [H] | Platform result [P] |
|---|---|
| Local refusal: rate bucket empty, session expired, connection down | `submit()`/`request_cancel()` return `ExecutionError::VENUE_UNREACHABLE` (16) |
| Request expiry not after adapter time | `ExecutionError::REQUEST_EXPIRED` (0); caller applies `APPROVAL_EXPIRED` |
| Same client order ID submitted twice | `ExecutionError::DUPLICATE_CLIENT_ORDER_ID` (1) |
| Cancel for an order never accepted | `ExecutionError::UNKNOWN_ORDER` (2) |
| Second cancel for the same order | `ExecutionError::DUPLICATE_CANCEL` (3) |
| Injected clock went backwards | `ExecutionError::CLOCK_REGRESSION` (4), latches |
| Any later call after a latch | `ExecutionError::ADAPTER_FAILED` (5) |
| Allocation failure | `ExecutionError::RESOURCE_EXHAUSTED` (6), latches |
| Timeout, HTTP 5xx/429/404 after send, disconnect after send | `OrderEventType::SEND_UNKNOWN` event (section 5.1) |
| Broker in transit to exchange (`TRANSIT`) | No event; the order stays in flight |
| Broker acknowledgement (`PENDING` or XTS equivalent) | `OrderEventType::ACK` |
| Broker/exchange reject of a sent order (`REJECTED`, `omsErrorCode`) | `OrderEventType::REJECT` (order-state-machine `VENUE_REJECT`) |
| Partial / completing trade (`PART_TRADED` / `TRADED`) | `OrderEventType::PARTIAL_FILL` / `FULL_FILL` with quantity and price |
| Cancel confirmed (`CANCELLED`) | `OrderEventType::CANCEL_CONFIRMED` |
| Cancel rejected because filled | `OrderEventType::CANCEL_REJECTED` (order-state-machine `CANCEL_REJECTED_FILLED`) |
| Order expired (`EXPIRED`) | `OrderEventType::EXPIRY` |
| Unknown status, malformed message | No event; adapter reports the fault; the order goes to reconciliation |

- **[P]** `domain::RejectionCode` (`RMS_*`) is produced only by the
  platform's RMS for pre-trade rejects. Broker rejects are never mapped to
  it. Broker-side conditions that should stop new intents feed RMS through
  its inputs (for example margin unknown gives `RMS_MARGIN`; execution
  unhealthy gives `RMS_EXECUTION_DEGRADED`), not by translating broker
  codes.
- **Open design item:** the committed `OrderEvent` carries no reject reason,
  so `omsErrorCode`/`omsErrorDesc` cannot reach the order state machine. A
  later ticket must decide where the raw broker code is journaled (an
  adapter audit record is the candidate), with secrets removed (section 7).

### 5.3 Other fail-closed rules

- **[P]** A fill on a `CANCELLED`, `EXPIRED`, or `REJECTED` order is a late
  fill anomaly (`TransitionOutcome::LATE_FILL_ANOMALY`): applied, then
  reconciliation, and it should trigger the kill switch (TPLAT-040).
- **[P]** Orders or trades on the stream that the platform did not send
  (manual orders, broker square-off) are ghost orders: reconciliation
  mismatch, trading HALTED (section 6.3).
- **[P]** Margin data that is stale, missing, or fails to parse is "unknown
  margin", which RMS rejects (INV-11).

## 6. Reconciliation engine integration

### 6.1 Snapshot fetching

- On every reconnect, on session restore, at start-up (RECONCILING), and on
  a periodic poll within the confirmed query rate limit, orchestration asks
  the adapter for the broker's order book (DhanHQ `GET /v2/orders`; XTS
  `GET /interactive/orders`), trade book where needed to recover fills, and
  positions.
- **[P]** Snapshots are fetched and parsed in the adapter. Only the
  resulting domain values cross into `reconciliation`; the engine has no
  port or adapter dependency (TPLAT-033 design).

### 6.2 Mapping to `reconciliation::StateView`

**[P]** The adapter's snapshot becomes one external
`reconciliation::StateView`:

- `source`: the adapter's `domain::ProducerId`.
- `as_of`: the injected clock's reading when the snapshot response was
  complete (not the broker's timestamp).
- `orders`: one `reconciliation::OrderRecord` per broker order:
  `client_order_id` from the reverse `correlationId` /
  `orderUniqueIdentifier` mapping, `instrument`, `side`, `ordered`,
  `filled`, and `state` mapped from the broker status:

| Candidate broker status [H] | `domain::OrderState` [P] |
|---|---|
| `TRANSIT` | `SUBMISSION_PENDING` (in flight: never matches) |
| `PENDING` | `ACKNOWLEDGED` |
| `PART_TRADED` | `PARTIALLY_FILLED` |
| `TRADED` | `FILLED` |
| `REJECTED` | `REJECTED` |
| `CANCELLED` | `CANCELLED` |
| `EXPIRED` | `EXPIRED` |
| anything else | not mapped: the snapshot is invalid and the reconciliation errors (fail closed) |

- `positions`: one `domain::PositionSnapshot` per instrument with a non-zero
  broker position.
- A broker order whose identifier does not map back to a platform
  `OrderId` is included under a reserved "unmapped" identity so that the
  engine reports it as a discrepancy (ghost order); it is never dropped.
  How that identity is represented is an open design item for the
  implementing ticket.

### 6.3 Discrepancy handling

**[P]** As implemented in TPLAT-033:

- **Unacknowledged fills** (broker filled quantity above the platform's):
  fill mismatch.
- **Position drift** (broker position differs from the platform's):
  position mismatch.
- **Ghost orders** (broker reports an order the platform does not know) and
  **missing orders** (platform order the broker does not report): order
  mismatch; the missing order is never auto-resolved.
- Any discrepancy, stale or invalid view, or unreachable venue is never a
  MATCH. A mismatch drives the trading state machine to `HALTED`
  (`FailClosedCause::RECONCILIATION_MISMATCH`). After a MATCH, trading
  resumes only on an explicit human enable (two-step
  `RECONCILIATION_MATCH` + `HUMAN_ENABLE`).
- In-flight orders (`SUBMISSION_PENDING`, `SUBMITTED_UNKNOWN`,
  `CANCEL_REQUESTED`, `CANCEL_PENDING`, `RECONCILIATION_REQUIRED`) never
  match; orchestration should reconcile when quiet.
- `SUBMITTED_UNKNOWN` orders found in the broker snapshot are resolved via
  `reconciliation::plan_resolutions()`; broker CANCELLED/EXPIRED against
  `SUBMITTED_UNKNOWN` has no query event and needs a human.

## 7. Security and credential isolation

- **[P]** Zero credentials in the repository or source code. The secret
  scanner (`scripts/scan_secrets.py`) runs in `verify_offline.ps1`.
- **[P]** Credentials are injected at run time from environment variables:
  `DHAN_CLIENT_ID`, `DHAN_ACCESS_TOKEN`, `XTS_APP_KEY`, `XTS_SECRET_KEY`
  (and, for XTS market data, a separate key pair named in the implementing
  ticket). Only `.env.example` with placeholders may exist; real `.env`
  files are forbidden by the scanner.
- **[P]** Token and key values are sanitized from every log line, console
  output, exception text, audit event, and journal payload. Headers
  `access-token`, `client-id`, `authorization`, and request bodies containing
  `secretKey`, `pin`, or `totp` are never recorded; the adapter logs the
  header name with the value replaced by `<redacted>`.
- **[P]** Test fixtures use reserved hosts only (`.example`, `.test`,
  `.invalid`); the scanner rejects broker URLs in fixtures. Tests never open
  a network connection.
- **[P]** Adapters that reach a broker are built only after TPLAT-044 and are
  excluded from the offline verification build; the offline build contains
  no network code.

## 8. Open items for implementing tickets

- Every `[H]` item above: confirmation per the open-questions register.
- Checker rules for the four adapter targets (section 2.1).
- Journaling of raw broker reject codes (section 5.2).
- Representation of unmapped broker orders in `StateView` (section 6.2).
- Binary market-feed layout for DhanHQ (section 3.2).
- Modify support (Q20), which needs order-state-machine events first.
- `max_view_age` in relation to the confirmed query rate limits (section
  4.4).
