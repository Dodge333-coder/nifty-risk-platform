# Live transport harness

The out-of-tree live transport harness of the trading platform (core ADR-0005;
core `docs/architecture/live-transport-harness-spec.md`; companion track
LIVE-TR-001).

**`LIMITED_LIVE` and `LIVE` remain NO-GO / BLOCKED (fail closed).** This
repository holds offline code and offline tests only. Nothing here has been
run against a real endpoint, and no connection to one is authorized before the
ADR-0005 H11 sequence is complete and ADR-0005 open question 1 is ruled on.

## What it is

The harness provides concrete WinHTTP implementations of the core's three
transport ports:

| Class | Port | Header |
|---|---|---|
| `WinHttpRestTransport` | `trading_platform::adapters::HttpTransportPort` | `include/live_transport/win_http_rest_transport.hpp` |
| `WinWebSocketIoTransport` (Engine.IO v3 or v4; binary events optional) | `trading_platform::adapters::SocketIoTransportPort` | `include/live_transport/win_websocket_io_transport.hpp` |
| `WinDhanFeedTransport` | `trading_platform::adapters::DhanFeedTransportPort` | `include/live_transport/win_dhan_feed_transport.hpp` |

It consumes only the public headers of the core, from the sibling `../core`
directory of this repository (the preset sets `TPLAT_CORE_EXPORT` to
`${sourceDir}/../core`). It never includes core sources, links against core
libraries, or writes to `../core`.

## Rules it enforces (ADR-0005)

- **H4:** `send()` returns `NOT_SENT` only before `WinHttpSendRequest` is
  called. Every failure after that is `OUTCOME_UNKNOWN`. Requests are never
  retried or redirected. `open()` returns `NOT_STARTED` only if nothing left
  the process. Each connection attempt ends with exactly one `DISCONNECTED`
  frame. The receive queue is bounded, and an overflow drops the connection
  instead of a frame.
- **H5:** TLS 1.2 and 1.3 only, with the system trust store and host name
  checks. Revocation checking is on and fails closed. There is no private
  trust store, no certificate-check bypass, no proxy discovery, no automatic
  logon, and no redirect.
- **H6:** every timeout is injected and range-checked at start-up. The send
  window fences each request, so a late response is discarded.
- **H7:** streams reconnect with full-jitter exponential backoff (injected
  base, cap, attempts, and random source). After the last attempt the
  transport stays disconnected until `open()` is called again.
- **H8:** every endpoint is injected. The DhanHQ feed vocabulary is injected
  too, because it is unconfirmed. This repository contains no host name other
  than RFC 2606 reserved names, and no address.
- **H9:** credentials are move-only `Credential` values, wiped on
  destruction. Each one is read once from the environment and the variable is
  then removed.
- **H10:** telemetry uses an allow-list (`TelemetryRecord`), and OS errors
  are logged as numeric codes only. Crash dumps are disabled per process
  (`apply_process_crash_policy()`).

## Configuration keys

Every value comes from the command line (`--KEY=value`) or the process
environment. A missing or out-of-range value fails closed. The table below
lists the spec section 6.2 values.

| Key | Recommended | Range |
|---|---|---|
| `LT_HTTP_SEND_WINDOW_MS` | 500 | 100 to 5000 |
| `LT_CONNECT_TIMEOUT_MS` | 1000 | 100 to 3000 |
| `LT_RESOLVE_TIMEOUT_MS` | 1000 | 100 to 3000 |
| `LT_TLS_HANDSHAKE_TIMEOUT_MS` | 1000 | 100 to 3000 |
| `LT_RECEIVE_TIMEOUT_MS` | 500 | 100 to the send window |
| `LT_KEEPALIVE_WINDOW_MS` | 25000 | 5000 to 60000 |
| `LT_RECONNECT_BASE_MS` | 250 | 100 to 1000 |
| `LT_RECONNECT_CAP_MS` | 5000 | base to 5000 |
| `LT_RECONNECT_ATTEMPTS` | 5 | 1 to 5 |
| `LT_RECEIVE_QUEUE_FRAMES` | 4096 | 256 to 65536 |

Endpoints and other keys:
- **Endpoints:** `LT_REST_BASE_URI` (https), `LT_SOCKETIO_URI` (wss),
  `LT_DHAN_FEED_URI` (wss), and an optional `LT_PROXY` (`host:port`).
- **DhanHQ feed vocabulary:** the `LT_DHAN_*` keys in
  `include/live_transport/transport_config.hpp`.
- **Credentials:** read only by `take_dhan_credentials_from_environment()`
  and the drill's `take_drill_rest_credentials()` and
  `take_drill_feed_credentials()`. Reading a real credential is a Human-only
  action.

## Handshake drill (LIVE-TR-002)

`live_handshake_drill` is an off-hours handshake drill. Its logic is in
`include/live_transport/handshake_drill.hpp`, and the offline tests cover it.
The binary links only the `live_transport` target. **Running it against a real
endpoint is not authorized.** That needs the ADR-0005 H11 sequence, a ruling
on open question 1, and its own Gate 0.

- **Guard:** without `--execute-drill` and `--auth-id=<gate id>`, the drill
  prints its usage and exits with code 2. It reads no credential and creates
  no transport.
- **Steps (read-only, no order placed):**
  1. A session `POST` to the base URI plus `--session-path`. The token is read
     from the JSON path in `LT_DRILL_TOKEN_PATH`.
  2. A `GET` of the base URI plus `--orders-path`, with the token in the
     `LT_DRILL_AUTH_HEADER` header. Only the length of the array at
     `LT_DRILL_ORDERS_ARRAY_PATH` is kept.
  3. A DhanHQ feed session on `--feed-uri` with `--feed-sub-payload`
     (`MODE:segment:id,...`). It counts frames for `--feed-timeout-ms`
     (default 5000), then closes.
- **Injected names:** every path, field name, and header name is injected
  (`LT_DRILL_*`, `LT_DHAN_*`). There are no defaults.
- **Credentials:** they come from the `DRILL_REST_APP_KEY`,
  `DRILL_REST_SECRET_KEY`, `DRILL_FEED_TOKEN`, and `DRILL_FEED_CLIENT_ID`
  variables. Each is removed once read.
- **Output (H10):** step names, results, HTTP status codes, latencies, the
  order count, feed frame counts, and error names with their numeric codes.
  Nothing else is printed.
- **Exit codes:** 0 pass, 1 a step failed, 2 refused, 3 configuration,
  credential, or start-up failure.

## Risk surveillance dashboard (LIVE-TR-007)

`live_risk_dashboard` is a read-only console that shows the open positions,
their Greeks, portfolio VaR, a stress grid, and margin utilization. Its logic
is in `include/live_transport/risk_dashboard.hpp`, and the offline tests cover
it (`tests/test_risk_dashboard.cpp`). **Running it against a real endpoint is
not authorized by LIVE-TR-007.** That needs its own run gate (ADR-0005 H11).

- **No order capability:** it sends one session `POST`, then only `GET`s of
  `--positions-path` and `--balance-path`. No order flag or order vocabulary
  is accepted. The offline tests record every request of a full run.
- **Guard:** without `--execute-dashboard` and `--auth-id=<gate id>`, it
  prints its usage and exits with code 2. It reads no file or credential and
  creates no transport.
- **Injected names:** every path, query parameter, JSON member, and header
  name is injected: `LT_DRILL_*` for the session, `LT_RISK_*` for positions
  and balance, and `LT_MAP_*` for the two contract masters. Positions are
  mapped by order instrument id through the execution master, then joined to
  the market-data master. A position that no contract resolves is shown as
  `UNRESOLVED`, and the book is flagged `INCOMPLETE`.
- **Spot:** read from the recorder's health file (`--spot-file`). It is
  `FRESH` only if the status is `running` and both the file and the price are
  at most `--spot-max-age-s` old (default 30). Otherwise no analytics are
  computed.
- **Model:** Black-Scholes with no dividends, one assumed IV (`--iv`, default
  0.135), and a rate (`--rate`, default 0.065). T is the hours to 15:30 IST on
  expiry divided by 8760. VaR is 1-day delta-normal. The stress grid is a full
  revaluation at spot -2% to +2% and IV -20% to +20% (relative).
- **Credentials:** they come from `RISK_REST_APP_KEY` and
  `RISK_REST_SECRET_KEY`. Each is removed once read and wiped after the login.
- **Output:** a console frame every `--refresh-seconds` (default 2). It never
  shows a credential, token, auth id, client id, instrument id, URI, or path.
  `q` or Ctrl+C stops it.
- **HTML view (optional):** `--html-out=<file.html>` also writes the same view
  as a colour page, replacing the file whole on every refresh. Open it in a
  browser and it reloads itself. The page has no script and loads nothing:
  its Content-Security-Policy forbids every load. Every venue text is
  HTML-escaped. When the dashboard stops, a final page says so and stops
  reloading. The page holds account data: write it outside both
  repositories. Nothing else is written to a file.
- **Exit codes:** 0 stopped, 1 login failed, 2 refused, 3 configuration,
  file, credential, or start-up failure.

## XTS market-data feed session (LIVE-TR-008)

`live_xts_md_feed` is a read-only XTS market-data session: login, the
Socket.IO stream, subscription, a counted stream window, unsubscription, and
logout. Its logic is in `include/live_transport/xts_md_feed.hpp`, and the
offline tests cover it (`tests/test_xts_md_feed.cpp`). **Running it against a
real endpoint is not authorized by LIVE-TR-008.** The first real session is
the core's TPLAT-088 run gate.

- **Transport:** `WinWebSocketIoTransport` with `SocketIoOptions`. The
  Engine.IO version is injected: 3, as measured on the XTS market-data
  stream, or 4. Binary events are on. In v3 the client pings at the server's
  `pingInterval`. Binary attachments are delivered with their event, with the
  v3 `0x04` byte stripped. Numeric event names are delivered as decimal text.
  The XTS Interactive drills keep the defaults: v4, text events only.
- **No order capability:** the only requests are the login `POST`, the
  subscription `POST` and `PUT`, and the logout `DELETE`. There is no order
  flag or order vocabulary.
- **Guard:** without `--execute-feed` and `--auth-id=<gate id>`, it prints
  its usage and exits with code 2. It reads no credential and creates no
  transport.
- **Clean-up:** after a login, the logout always runs. Every code that was
  subscribed is unsubscribed, whatever failed in between.
- **Injected names:** every path, JSON member, header, connection parameter,
  namespace, event name, and the Engine.IO version are injected (`LT_XMD_*`).
  There are no defaults.
- **Credentials:** they come from `XTS_MD_APP_KEY` and `XTS_MD_SECRET`, the
  variables of the read-only probe launcher. Each is removed once read.
- **Output (H10):** step names, results, HTTP status codes, latencies, and
  code, frame, attachment, and byte counts. Attachments are counted, never
  decoded or written: decoding is the core's market-data adapter (TPLAT-085).
- **Exit codes:** 0 pass, 1 a step failed, 2 refused, 3 configuration,
  credential, or start-up failure.

## Strategy engines: slow-API handling and orchestrator options (LIVE-TR-017)

The strategy engines are live_iron_condor, live_trending_fly and
live_vol_capture. All strategy parameter defaults in this repository are
illustrative; production values are supplied at run time and are not
published.

- **Uncertain send:** the order is looked up in the order book by its tag for
  up to `LT_STRATEGY_UNCERTAIN_RESOLVE_MS` (default 20000; allowed 5000 to
  60000).
  - Found: it is treated as placed.
  - Absent on at least 3 good book reads: it is treated as not placed.
  - Otherwise: MANUAL, as before.
- **Failed book read:** it is ignored. The last good read stands, and the read
  at a window's end is retried up to 2 times.
- **Unfilled short entry:** it is cancelled and re-priced up to
  `--short-reprice-tries=<0..5>` times (default 3; 0 keeps the old behaviour)
  while the new limit is no more than `--short-max-slip=<rupees>` (default
  3.00) below the first one. Only then is the entry unwound.
- **live_trending_fly only:**
  - `--LT_RUN_KILL_FILE=<path>`: this run's own kill file.
  - `--profit-target=0`: no profit target.
  - `--side-stop-mult=<0 | 1.1..5.0>`: default 2.0; 0 means no per-side stop.
  - `--atm-strike=<points>`: must be within 100 points of the engine's ATM,
    on the 50-point grid, and in both masters.

## Build and verify

Run from a shell where `vcvars64.bat` has been loaded:

```
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/verify_transport.ps1
```

The script runs spec section 4 in order:
1. the core's `verify_offline.ps1` in `../core`;
2. the core location check (`../core`, same repository);
3. the clean harness build with `/W4 /WX /permissive- /std:c++20`;
4. the link-edge check;
5. the source scan;
6. the secret scan;
7. the offline tests.

It contacts no remote host.

Toolchain: MSVC 19.44 (Build Tools 14.44), CMake with presets, and Ninja.
The only external library is `winhttp.lib`, linked only by the
`live_transport` target. `ws2_32.lib` is permitted by the spec but not
needed. There is no third-party dependency and no package manager.
