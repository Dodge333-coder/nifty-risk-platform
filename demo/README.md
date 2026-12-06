# Offline demo: the risk platform in one command

This demo runs the real composition root of the core,
`trading_platform_runner` (`core/src/platform_runner/main.cpp`), through a
scripted trading session on **synthetic data only**. Nothing connects to a
broker or the network:

- time is a `ManualClock` that moves only on `advance` lines;
- market data is the recorded-data adapter, fed by `tick` lines;
- the PAPER venue is the in-process synthetic XTS v2 sandbox, scripted by
  `venue` lines;
- the audit journal is an append-only file with a SHA-256 hash chain.

Instruments `101` and `102` stand for a NIFTY 24500 CE and a 24500 PE (lot
size 65); operator `7`, `demo-author` and `demo-approver` are placeholders.

## Run it

From the repository root, in a shell where the MSVC environment is loaded
(`vcvars64.bat`; it is only needed for the first run, which builds the
runner):

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File demo\run_demo.ps1
```

The script builds `core/build/debug/src/platform_runner/trading_platform_runner.exe`
if it is missing, then runs three sessions and writes `demo/out/transcript.txt`
and `demo/out/journal.log` (`demo/out/` is git-ignored). The run is
deterministic: the journal has the same SHA-256 on every run.

| File | What it is |
|---|---|
| `risk_config.cfg` | The risk limits (PAPER mode, price band 250 bps, data age 1.5 s, order size 65 to 650 in lots of 65, ...), checksummed |
| `approval.txt` | The two-person approval record: config version, checksum, author, approver |
| `scenario.txt` | Session 1: the story below |
| `restart.txt` | Session 2: a restart on the same journal |
| `run_demo.ps1` | Builds if needed, runs sessions 1 to 3, prints the transcript |

The core test `demo_scenario_test` (`core/tests/demo_scenario_check.cmake`)
runs sessions 1 and 2 under `ctest` and checks the lines shown below, so CI
catches a demo that no longer works. The core preset passes this directory
in as `TPLAT_DEMO_DIR`; without it (the core on its own) the test is not
registered.

## What it shows

Excerpts of the real transcript (session 1 unless noted; `>` lines are the
script's commands, the next line is the runner's answer with the trading
state and the kill-switch latch).

### 1. Start-up safeguard: no order before reconciliation and a human enable

```text
> start
ok state=DATA_WARMUP latch=CLEAR
> intent 101 5 SELL 65 LIMIT 120.5
error WRONG_STATE state=DATA_WARMUP latch=CLEAR        <- no trading during warm-up
  ... six ticks ...
> heartbeat
ok state=RECONCILING latch=CLEAR                       <- every instrument has fresh data
> enable 7 PAPER
error FAIL_CLOSED state=HALTED latch=CLEAR             <- enable before a reconciliation MATCH fails closed
> recover 7
ok state=RECONCILING latch=CLEAR
> reconcile
ok state=RECONCILING latch=CLEAR                       <- MATCH, journaled
> enable 7 PAPER
ok state=PAPER latch=CLEAR                             <- human enable into PAPER
```

`start` loaded the approved config and passed all six self-tests (journal,
latch, subscriptions, venue, and two offline XTS translation round trips).

### 2. An approved order, filled by the PAPER sandbox

```text
> venue 90000 FILL 65 120.5                            <- the sandbox will fill the next order
> intent 101 5 SELL 65 LIMIT 120.5
ok state=PAPER latch=CLEAR
> advance 1
> heartbeat                                            <- applies the ACK and the fill
```

### 3. Pre-trade risk rejections

The `intent` command is accepted (`ok`); what RMS decided is in the `status`
report at the end:

```text
# intents
intent id=1 instrument=101 state=PAPER status=APPROVED primary=- client_order_id=90000 send=SENT ...
intent id=2 instrument=101 state=PAPER status=REJECTED primary=RMS_PRICE_BAND ...    <- limit 135 vs last 120.5
intent id=3 instrument=102 state=PAPER status=REJECTED primary=RMS_ORDER_SIZE ...    <- 700 > 650, not a whole lot
intent id=4 instrument=102 state=PAPER status=REJECTED primary=RMS_MARKET_STALE ...  <- 2 s without a tick
intent id=5 instrument=102 state=PAPER status=APPROVED primary=- client_order_id=90001 send=SENT ...
intent id=6 instrument=101 state=HALTED status=REJECTED primary=RMS_TRADING_DISABLED ...  <- after the kill switch
```

### 4. Kill switch: working order cancelled, everything new rejected

Order 90001 is acknowledged by the sandbox but not filled, so it is still
working when the operator pulls the kill switch:

```text
> halt 7 kill switch drill
ok state=HALTED latch=SET
> intent 101 5 SELL 65 LIMIT 120.5
ok state=HALTED latch=SET                              <- evaluated and rejected (intent id=6 above)
> enable 7 PAPER
error FAIL_CLOSED state=HALTED latch=SET               <- no resume while the latch is set
> status
trading_state HALTED
kill_switch_active 1
kill_switch_cause KILL_SWITCH
operator_halts 1
engine_orders 2
engine_unresolved 0
engine_cancels_sent 1                                  <- the working order was cancelled
tp_reconciliations_total{status="MATCH"} 1
tp_trading_state_entries_total{state="LIMITED_LIVE"} 0
tp_trading_state_entries_total{state="LIVE"} 0
> stop 7
ok state=DISABLED latch=SET
# commands 40 errors 3
```

Leaving the halt would need the two-step recovery of
`core/docs/runbooks/operator-procedures.md` section 6 (`reset`, then
`recover`, `reconcile`, `enable`).

### 5. Audit journal: hash chain verified, tampering refused

Session 2 restarts on the same `journal.log`. `FileJournal::open` re-reads
every record and verifies the SHA-256 chain before it appends; the new
process again refuses orders until reconciliation and an enable:

```text
> intent 101 5 SELL 65 LIMIT 120.5
error WRONG_STATE state=RECONCILING latch=CLEAR
> reconcile
ok state=RECONCILING latch=CLEAR
> enable 7 PAPER
ok state=PAPER latch=CLEAR
# commands 13 errors 2

journal hash chain verified on reopen; 8636 bytes after session 1, 10032 after session 2
```

Session 3 flips one bit in a copy of the journal; the runner will not open
it:

```text
flipped one bit at byte offset 4318 of journal-tampered.log
error: the journal file could not be opened
tampered journal refused (exit status 2): the hash chain does not verify
```

## Limits

- The console reports RMS decisions only in `status`; the `intent` line
  itself says `ok` when the intent was evaluated, approved or not.
- Intent IDs are assigned by the runner, so the console cannot submit a
  duplicate intent (`RMS_DUPLICATE_INTENT`) and the demo does not show one.
- The three `MARKET_SEQUENCE_ANOMALY` warnings per round of ticks in the
  full status report are expected: the console numbers the feed sequence per
  instrument and the collector checks it per producer (observation O-1 of
  operator-procedures.md section 8.4).
- Offline and synthetic only. LIMITED_LIVE and LIVE are not reachable states.
