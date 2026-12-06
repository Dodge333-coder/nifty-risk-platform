# Runbook: Operator Procedures

Status: DRAFT (TPLAT-043). Offline only: the platform runs in SHADOW or
PAPER on recorded or synthetic data. LIMITED_LIVE and LIVE are future modes;
nothing here authorizes them. Every broker-side step is
`CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION` (the open-questions register);
no broker behaviour is stated as fact.

Related documents: `kill-switch-and-recovery.md` (kill switch, scenarios,
recovery checklist), `incident-template.md` (incident note),
`docs/architecture/trading-state-machine.md` (states, events, fail-closed
triggers), `docs/architecture/system-context.md` (operator-control plane,
TB5), and `include/trading_platform/observability/observability.hpp` (alert
kinds and severities).

## 1. Roles and rules

| Role | Duty |
|---|---|
| Operator (on duty) | Runs these procedures; the only actor who may enable, kill, reset, or recover |
| Lead Operator | Owns an incident from halt to re-enable; writes the incident note |
| Independent Reviewer | A second person who did not cause the incident; reviews the note before re-enable |
| Risk Officer | Approves config changes and any resumption after a CRITICAL incident |
| Human Owner | Escalation point for anything these procedures do not cover |

- Only humans act on the operator-control plane (system-context.md TB5).
  Agents and strategies cannot halt, enable, reset, or change mode.
- Every operator action carries a non-zero `OperatorId` and a reason; the
  platform journals it. Operator zero is refused everywhere.
- Never record secrets, account numbers, client IDs, or credentials in any
  note, log, or report.
- When in doubt, halt (section 5). Halting is always safe; resuming is not.

## 2. Pre-market and startup

The state machine has states and events; the startup path is:

| Step | Event | State after | Operator check |
|---|---|---|---|
| 1 | (process start) | `BOOT` | Build ID and approved config version noted; restart never resumes a trading state |
| 2 | `CONFIG_LOADED` | `SELF_TEST` | Config parsed; mode is SHADOW (or PAPER) only; checksum matches the approved change record |
| 3 | `SELF_TESTS_PASSED` | `DATA_WARMUP` | Clock healthy, journal writable, free disk above threshold |
| 4 | `WARMUP_COMPLETE` | `RECONCILING` | Every allow-listed instrument has fresh, valid data |
| 5 | `RECONCILIATION_MATCH` | `RECONCILING` | MATCH journaled; a MATCH alone enables nothing |
| 6 | `HUMAN_ENABLE` | `SHADOW` or `PAPER` | Operator enables with name/role, time, and reason |

Checklist before step 6:

- [ ] Previous session's journal head (sequence and hash) matches the
      recorded end-of-day head (section 4).
- [ ] No open incident blocks resumption (`kill-switch-and-recovery.md`
      section 4).
- [ ] Config failure at step 1 or 2 ends in `DISABLED`
      (`RMS_CONFIG_INVALID`): do not retry with an unapproved config.
- [ ] A self-test failure ends in `DISABLED`: fix, then restart to `BOOT`.
- [ ] Reconciliation MISMATCH or unavailable ends in `HALTED`: follow
      section 6, never enable.
- [ ] An enable before MATCH is refused and fails closed to `HALTED`.

In SHADOW the runner (`ShadowRunner::start`, `reconcile`, `human_enable`)
only ever requests SHADOW and refuses a config whose mode is not SHADOW.

## 3. Intraday monitoring and alert triage

Watch the alert stream and the observability snapshot. Severity sets the
response time:

| Severity | Response |
|---|---|
| INFO | Read; no action unless unexpected |
| WARNING | Acknowledge; watch for repetition; note in the shift log |
| ERROR | Act now; check the trading state; open an incident if trading halted or the condition persists |
| CRITICAL | Act now; open an incident; halt (section 5) if the platform has not already halted |

Every alert kind (0-15):

| # | AlertKind | Severity | Meaning | Operator action | Escalation |
|---|---|---|---|---|---|
| 0 | `TRADING_STATE_CHANGED` | INFO | A transition was applied | Confirm it matches the expected startup or operator step | Unexpected transition: treat as #3 |
| 1 | `TRADING_HALTED` | CRITICAL | A transition ended in `HALTED` | Confirm the cause; preserve evidence; recovery (section 6) | Lead Operator; incident note |
| 2 | `TRADING_DISABLED` | CRITICAL | A transition ended in `DISABLED` | Do not restart until the cause is fixed; preserve evidence | Lead Operator and Risk Officer; incident note |
| 3 | `TRADING_TRANSITION_INVALID` | CRITICAL | The state machine rejected an input | Check whether the state fell to `HALTED`/`DISABLED`; find the source of the input | Lead Operator; incident note |
| 4 | `FUTURE_MODE_OBSERVED` | CRITICAL | `LIMITED_LIVE` or `LIVE` seen | Operator hard stop to `DISABLED` at once; no restart | Human Owner and Risk Officer immediately; incident note |
| 5 | `RECONCILIATION_MISMATCH` | CRITICAL | Internal and external state differ | Never enable; classify the difference (external order, position) | Lead Operator; Risk Officer for any correction |
| 6 | `MARKET_DATA_STALE_WARNING` | WARNING | Data older than the warning age | Watch the feed; prepare to halt | Repeats or turns into #7: Lead Operator |
| 7 | `MARKET_DATA_STALE_ERROR` | ERROR | Data older than the error age | Expect a halt at the halt age (SHADOW); if stale data persists without a halt, halt manually | Lead Operator |
| 8 | `MARKET_DATA_INVALID` | ERROR | Invalid price or out of sequence | RMS rejects affected intents (`RMS_MARKET_INVALID`); halt if it persists | Lead Operator if persistent |
| 9 | `MARKET_BOOK_CROSSED` | WARNING | Bid at or above ask | Note the instrument; RMS rejects affected intents | Repeats: treat as #8 |
| 10 | `MARKET_SEQUENCE_ANOMALY` | WARNING | Feed sequence gap or regression | Note the gap; check the feed or recording | Persistent: treat as #8 |
| 11 | `ORDER_STATE_UNKNOWN` | ERROR | A send outcome is unknown | Follow the "Unknown order state" row; in SHADOW nothing is sent, so this is a defect: halt | Lead Operator; incident note |
| 12 | `JOURNAL_SEQUENCE_ANOMALY` | CRITICAL | Journal gap or regression | Halt; preserve the journal; never resume over an unexplained gap | Lead Operator and Human Owner; incident note |
| 13 | `JOURNAL_RECORD_UNDECODABLE` | ERROR | A record could not be decoded | Preserve the journal; check build and format versions | Lead Operator; incident note |
| 14 | `JOURNAL_READ_FAILED` | CRITICAL | The journal could not be read | Halt; treat as "Disk / audit failure" or "Persistent journal failure" | Lead Operator and Human Owner; incident note |
| 15 | `EMERGENCY_RECORD` | CRITICAL | A record went to the secondary sink | The journal is down; preserve the secondary sink; never reset until the journal is writable | Lead Operator; incident note |

Severities are those in `observability.hpp`. Escalation is to people in
section 1; broker contacts are not used offline (section 5).

## 4. Normal shutdown (end of day)

1. **Working orders.** SHADOW: confirm none exist; the runner never
   registers one, and its execution port must show `submits() == 0` and
   `cancels() == 0`. PAPER: cancel every simulated working order (section 1.3
   policy of `kill-switch-and-recovery.md` only; no flattening or hedging
   order) and wait until each is terminal.
2. **Flat position.** Confirm the internal position is flat (SHADOW has no
   fill model, so it is always flat; PAPER positions come from simulated
   fills).
3. **Stop.** Operator hard stop to `DISABLED`, then shut the process down.
   Leaving `DISABLED` needs a restart to `BOOT`.
4. **Journal.** Each append is durable when it returns (the file journal
   flushes every record), so there is no separate flush step. Read the
   journal back (`JournalReader::read_all`, which verifies the hash chain)
   and record the head: record count, last sequence, and last hash.
5. **Digest.** Replay the day's journal (`ReplayEngine`) and confirm the
   replay digest equals the recorded one.
6. **Snapshot export.** Save the decision report and observability snapshot
   (`ShadowRunner::report()`) with the journal head in the shift log. See
   section 7: no production tool writes the report to a file yet.

## 5. Emergency halt

Halt at once when a CRITICAL alert has not already halted trading, when the
operator sees behaviour the procedures do not explain, or on any order from
the Risk Officer or Human Owner.

1. Issue the kill command with your operator ID and a reason
   (`ShadowRunner::operator_kill` in SHADOW;
   `KillSwitchController::activate_by_operator` in general). The state goes
   to `HALTED` and RMS rejects every new intent with `RMS_KILL_SWITCH`.
2. Working orders: only the pre-approved policy (`kill-switch-and-recovery.md`
   section 1.3). Never send a flattening or hedging order by hand from the
   platform.
3. Confirm the activation, the transition, and the cancel summary were
   journaled, or, if the journal is down, written to the secondary sink.
4. Open an incident note (`incident-template.md`) and notify the Lead
   Operator.
5. For an unrecoverable fault, or on the Risk Officer's order, hard stop to
   `DISABLED`.

**Every halt sets the latch (TPLAT-068).** The operator kill, a condition
the runner raises (stale or invalid market data, time unreliable, a journal
failure, RMS's cause), a loss or drawdown breach, and every cause the
orchestration engine raises (`ORDER_STATE_UNKNOWN`,
`INVALID_ORDER_TRANSITION`, `EXECUTION_DISCONNECT`, and its own journal,
clock, and allocation failures) all go through the kill switch: the latch is
set, the activation and the cancel summary are journaled, and the working
orders are cancelled per policy. Steps 2 to 5 above apply to each, and each
is recovered by the same two steps of section 6.

**Broker escalation (future live modes only).** Offline nothing reaches a
broker, so no broker call is ever needed. Open question Q16 (incident
escalation) records only an unverified candidate: a broker dealer desk
reachable by phone for an emergency manual square-off. Its contacts, hours,
and procedure are `CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION`; no contact
details are kept in this repository. Before any live mode, Q16 must be
confirmed and this step rewritten.

## 6. Recovery

Follow `kill-switch-and-recovery.md` sections 3 and 4. In order:

1. **Root cause.** Identify the cause and record it in the incident note
   (5-whys, the invariant or `FailClosedCause` involved). Unknown cause: do
   not resume.
2. **Freeze evidence.** Journal segment and head hash, secondary-sink
   records, config version and checksum, build ID, git commit, alert list,
   observability snapshot. Do not delete or rotate anything.
3. **Clear the cause.** For example: fresh data for the configured period;
   journal writable; clock stable; approved config loaded.
4. **Kill-switch reset (step one).** An operator resets the latch through
   `KillSwitchController::reset`, which needs an `OperatorAuthority` that only
   the operator-control plane can create, for a non-zero operator, with a
   reason. The reset is journaled before the latch clears; with the journal
   down it is refused and the latch stays set. The state stays `HALTED`, and
   RMS still rejects (`RMS_TRADING_DISABLED`). Every halt sets the latch,
   including a halt the orchestration engine raised (TPLAT-068), so this step
   is never skipped.
5. **Trading recovery (step two).**
   - `OPERATOR_RECOVERY` (from `recovery_input`): `HALTED` to `RECONCILING`.
     Before the reset it is refused with `CAUSE_NOT_CLEARED`.
   - Reconciliation `MATCH`, journaled. MISMATCH or unavailable returns to
     `HALTED`.
   - `HUMAN_ENABLE` into the lowest suitable mode (SHADOW or PAPER). An
     enable before MATCH fails closed to `HALTED`.
6. **Sign-off.** The Independent Reviewer reviews the incident note before
   the enable; the operator who caused an unreviewed config change may not
   re-enable.

A `DISABLED` platform does not recover in place: fix the cause, then restart
to `BOOT` and run section 2.

## 7. Known limitations

1. **Recovery tool is offline only (TPLAT-064, committed at a886051).** The
   offline operator console `kill_switch::OperatorConsole`
   (`include/trading_platform/runner/operator_console.hpp`) is the only
   production code that creates an `OperatorAuthority`. With
   `runner::PlatformRunner` (PAPER on the synthetic XTS v2 sandbox, or SHADOW)
   it runs section 5 (`emergency_halt`) and section 6 as a tool:
   `reset_latch` (step one), then `request_recovery`, `reconcile`, and
   `human_enable` (step two), each refusal failing closed;
   `trading_platform_runner` drives it from a script or the console. It is a
   structural control, not authentication, and it never reaches a broker.
   Since TPLAT-068 a halt raised by the orchestration engine sets the latch
   like every other halt, so the console's two-step recovery is the same for
   all halts. The runner applies no reconciliation resolution: an order left
   in `RECONCILIATION_REQUIRED` (for example after an invalid transition)
   keeps reconciliation from reaching MATCH through the console, and trading
   stays `HALTED`. `ShadowRunner` still exposes no recovery. The DRYRUN-043-01 human sign-off
   (section 8) is COMPLETE: two different humans ran the TPLAT-070 pack with
   this console (sections 8.2 to 8.5) and signed section 8.6. LIMITED_LIVE
   and LIVE stay NO-GO.
2. **Approved but unsent requests.** The kill-switch latch blocks new RMS
   approvals, but an `ExecutionRequest` approved before activation and not
   yet sent is not blocked by the latch (TPLAT-040 open item). In SHADOW
   nothing is sent, so this cannot cause an order offline.
3. **Clock jumps: journal time is monotonic (resolved by TPLAT-067).** A
   backward clock jump still fails closed (`TIME_UNRELIABLE`). Journal record
   times no longer go backward: when a component journals at an earlier
   clock reading (for example the kill switch after the jump), the journal
   writer stores a `CLOCK_REGRESSION` record that keeps that reading, then
   the record itself at the previous record's time. Replay passes such
   records through but refuses (`CLOCK_REGRESSION`) a config activation,
   evaluation input, or decision whose time was clamped; treat that journal
   as evidence. Journals written before TPLAT-067 can still go backward and
   are not replayed.
4. **Synthetic margin.** SHADOW passes a fixed synthetic margin view to RMS;
   the real margin source is open (Q18). Margin results in SHADOW say
   nothing about live margin.

Also: no production tool writes the report or snapshot to a file (section 4
step 6); there is no shadow fill model, so position, exposure, loss, and
drawdown limits never bind in SHADOW; Q16 is unverified (section 5).

## 8. Simulated runbook dry-run record

DRYRUN-043-01 has two parts. Section 8.1 is the agent desk check of
TPLAT-043, kept unchanged as history except its sign-off row. Sections 8.2
to 8.6 are the human walk-through pack of TPLAT-070: two different humans
run it with the TPLAT-064 console and sign section 8.6. An agent never
fills, pre-fills, or simulates a sign-off row. TPLAT-044 section 7 item 5 is
met: on 2/10/2026 the Lead Operator (Operator A) and the Independent
Reviewer (Reviewer B) walked commit `eee22ff` in SHADOW and PAPER and signed both rows
of section 8.6 in a human-authorized commit (`2156925`, merged `936d8ae`;
asserted by `tests/test_platform_runner.cpp` since `3cff89b`). Items 1 to 4
of TPLAT-044 section 7 stay unmet. LIMITED_LIVE and LIVE stay NO-GO.

### 8.1 Agent desk check (TPLAT-043, historical)

| Field | Value |
|---|---|
| Dry-run ID | DRYRUN-043-01 |
| Date | 2026-10-01 |
| Type | Simulated, offline tabletop walk-through against test evidence |
| Performed by | Claude Code (agent, author of TPLAT-043). Agents are not operators: this record is a desk check of the procedures, not an operator action |
| Synthetic operator | `OperatorId{7001}` (the operator in `shadow_rehearsal_test`); `kill_switch_test` uses `OperatorId{31}` |
| Build / commit | Base `1ac9d22`, working tree with the TPLAT-043 changes |
| Evidence | `scripts/verify_offline.ps1` run of 2026-10-01 (handoff section 6): `shadow_rehearsal_test` and `kill_switch_test` passed with 0 failures |
| Human sign-off | COMPLETE: signed in section 8.6 by two different humans (Lead Operator Operator A and Independent Reviewer Reviewer B, 2/10/2026, commit walked `eee22ff`, signed at `2156925`, merged `936d8ae`) |

| Step | Procedure | What was walked through | Evidence (test checks) | Result |
|---|---|---|---|---|
| 1 | Startup (section 2) | BOOT to SHADOW with MATCH and `HUMAN_ENABLE` by operator 7001; refusals of a zero operator, an enable before MATCH, and a zero staleness limit | `shadow_rehearsal_test`: "full day: HUMAN_ENABLE by the operator, requesting SHADOW"; startup refusal checks | PASS |
| 2 | Monitoring (section 3) | Full synthetic day: 3,375 ticks, 1,122 evaluations, decision report and observability snapshot; zero sends | `shadow_rehearsal_test` full-day and report checks; `check_zero_sends` | PASS |
| 3 | Injected stale-data halt (sections 3, 5) | Feed silent for five minutes; heartbeat fails closed; `MARKET_DATA_STALE_ERROR` (#7) then `TRADING_HALTED` (#1); later intents rejected; no enable from `HALTED`; replay matches | `test_fault_staleness`: "staleness: heartbeat fails closed on stale data", "staleness: stale-data error alert raised", "staleness: no enable from HALTED" | PASS |
| 4 | Checklist (runbook section 3) | Each item walked; live-only items (execution adapter, external positions) marked N/A in SHADOW | Section 3 of `kill-switch-and-recovery.md` | PASS (N/A items noted) |
| 5 | Recovery (section 6) | Not possible through `ShadowRunner` (limitation 1); walked with the kill-switch scenarios instead: recovery before reset refused (`CAUSE_NOT_CLEARED`), reset journaled, enable before MATCH back to `HALTED`, MATCH alone enables nothing, `HUMAN_ENABLE` resumes | `kill_switch_test` scenarios 10 and 11 ("s11: OPERATOR_RECOVERY -> RECONCILING", "s11: enable before MATCH refused (HALTED)", "s11: HUMAN_ENABLE -> PAPER") | PASS, with deviation: resumed into PAPER with operator 31, not SHADOW with operator 7001 |

Findings from the desk check:

- Recovery cannot yet be run end to end in SHADOW (limitation 1). Resolved
  for the human walk-through by the TPLAT-064 console: section 8.4.
- The report and snapshot exist only in memory (section 7).
- No defect in the procedures' order of steps was found.

### 8.2 Human walk-through pack (TPLAT-070): preparation

**Who.** The Lead Operator runs the walk-through. The Independent Reviewer
is a different person: they watch the run or repeat it on the same commit,
compare the outputs with sections 8.3 and 8.5, and check the evidence. Both
sign section 8.6 only for what they did themselves.

**What it is.** An offline drill on synthetic data with
`trading_platform_runner` (`src/platform_runner/main.cpp`): a `ManualClock`
that moves only by `advance`, recorded market data fed by `tick`, in-process
loopback transports for the XTS translation self-tests, and the synthetic
XTS v2 sandbox as the PAPER venue (SHADOW has no venue). Nothing opens a
connection, reads a credential, or reaches a broker. The operator IDs 7001
(SHADOW) and 31 (PAPER) and the config approvers `author-a` and
`approver-b` are synthetic placeholders, not people.

**Console commands.** The console is text, not buttons. Each command line
is echoed after `> `; the next line is `ok` or `error <reason>` with the
trading state and the kill-switch latch (`latch=SET` or `latch=CLEAR`).

| Command | Console action (`kill_switch::OperatorConsole`) | Runbook section |
|---|---|---|
| `status` | `status()`: trading state, mode, latch and cause, self-tests, counters, intents, alerts, observability snapshot | 3 |
| `halt <operator> <reason>` | `emergency_halt()`: kill switch, cause `KILL_SWITCH`, source `OPERATOR_COMMAND` | 5 |
| `reset <operator> <reason>` | `reset_latch()`: recovery step one; journaled before the latch clears; state stays `HALTED` | 6 step 4 |
| `recover <operator>` | `request_recovery()`: recovery step two, `OPERATOR_RECOVERY`, `HALTED` to `RECONCILING` | 6 step 5 |
| `reconcile` | `reconcile()`: reconciliation; MATCH is journaled | 2 step 5, 6 step 5 |
| `enable <operator> <mode>` | `human_enable()`: `HUMAN_ENABLE` into the configured mode | 2 step 6, 6 step 5 |
| `stop <operator>` | `hard_stop()`: `OPERATOR_HARD_STOP` to `DISABLED` | 4 step 3, 5 step 5 |

The drill also uses `start`, `tick`, `heartbeat`, `advance`, `intent`,
`venue` (PAPER venue script), and `quit`
(`include/trading_platform/runner/operator_console.hpp`).

**Before the run.** On the Windows build machine, in the repository root:

1. Record the commit: `git rev-parse HEAD`. Confirm `git status --porcelain`
   prints nothing.
2. Build and verify (PowerShell):
   `cmd /c '"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && powershell -NoProfile -ExecutionPolicy Bypass -File scripts\verify_offline.ps1'`.
   It must end in PASS. The console binary is then
   `build\debug\src\platform_runner\trading_platform_runner.exe`.
3. Make a working folder outside the repository. Nothing from it is
   committed; its files are evidence, kept with the incident or shift log.
4. Create the six input files below in the working folder, byte for byte,
   with LF line endings and a final LF. The config loader refuses a CR
   (exit status 3, "the offline composition could not be built"), so an
   editor that saves CRLF breaks step 1.

`risk-shadow.cfg`:

```text
# TPLAT-064 runner config; synthetic placeholder values only.
schema_version = 1
config_version = RISK-RUNNER-64
checksum = c93c07046992e8a5bac3b197865db5d1db82051d4c7ef538103f7c4ef615c208
mode = SHADOW
effective_from = 2026-01-05T03:00:00Z
change_record_id = CR-2026-0640
allowed_modes = [SHADOW]
allowed_instruments = [101, 102]
allowed_strategies = [5]
allowed_order_types = [LIMIT, MARKET]
max_market_data_age_ms = 1500
max_price_deviation_bps = 250
min_order_quantity = 1
max_order_quantity = 1000
lot_size = 1
max_order_notional = 50000.5
max_open_orders = 10
max_orders_per_window = 3
order_rate_window_ms = 1000
max_position = 500
max_gross_exposure = 200000
max_net_exposure = 100000
max_daily_loss = 10000
max_drawdown = 20000
loss_breach_policy = REDUCE_ONLY
min_margin_buffer = 100.25
decision_ttl_ms = 5000
```

`approval-shadow.txt`:

```text
config_version = RISK-RUNNER-64
checksum = c93c07046992e8a5bac3b197865db5d1db82051d4c7ef538103f7c4ef615c208
change_record_id = CR-2026-0640
author = author-a
approver = approver-b
approved_at_ns = 1767578400000000000
```

`risk-paper.cfg`:

```text
# TPLAT-064 runner config; synthetic placeholder values only.
schema_version = 1
config_version = RISK-RUNNER-64
checksum = 76ecf9f7bdf61d9485d5541370adedea08ab8ab8ea8561cfaecc3bdd5cce3ddd
mode = PAPER
effective_from = 2026-01-05T03:00:00Z
change_record_id = CR-2026-0640
allowed_modes = [PAPER]
allowed_instruments = [101, 102]
allowed_strategies = [5]
allowed_order_types = [LIMIT, MARKET]
max_market_data_age_ms = 1500
max_price_deviation_bps = 250
min_order_quantity = 1
max_order_quantity = 1000
lot_size = 1
max_order_notional = 50000.5
max_open_orders = 10
max_orders_per_window = 3
order_rate_window_ms = 1000
max_position = 500
max_gross_exposure = 200000
max_net_exposure = 100000
max_daily_loss = 10000
max_drawdown = 20000
loss_breach_policy = REDUCE_ONLY
min_margin_buffer = 100.25
decision_ttl_ms = 5000
```

`approval-paper.txt`:

```text
config_version = RISK-RUNNER-64
checksum = 76ecf9f7bdf61d9485d5541370adedea08ab8ab8ea8561cfaecc3bdd5cce3ddd
change_record_id = CR-2026-0640
author = author-a
approver = approver-b
approved_at_ns = 1767578400000000000
```

`walk-shadow.txt`:

```text
# DRYRUN-043-01 human walk-through (TPLAT-070), SHADOW, operator 7001
# Step 1: startup (section 2)
status
start
tick 101 BEST_BID 99.95 100
tick 101 BEST_ASK 100.05 100
tick 101 TRADE 100 100
tick 102 BEST_BID 249.95 100
tick 102 BEST_ASK 250.05 100
tick 102 TRADE 250 100
heartbeat
enable 0 SHADOW
enable 7001 PAPER
enable 7001 SHADOW
recover 7001
reconcile
enable 7001 SHADOW
# Step 2: monitoring (section 3)
intent 101 5 BUY 10 LIMIT 100
advance 1
heartbeat
status
# Step 3: injected stale-data halt (sections 3 and 5)
advance 121000
heartbeat
intent 101 5 BUY 10 LIMIT 100
enable 7001 SHADOW
status
# Step 4: recovery from the stale-data halt (section 6)
recover 7001
reset 0 fresh data restored
reset 7001 fresh data restored
reset 7001 again
recover 7001
enable 7001 SHADOW
recover 7001
tick 101 BEST_BID 99.95 100
tick 101 BEST_ASK 100.05 100
tick 101 TRADE 100 100
tick 102 BEST_BID 249.95 100
tick 102 BEST_ASK 250.05 100
tick 102 TRADE 250 100
reconcile
enable 7001 SHADOW
# Step 5: emergency halt and two-step recovery (sections 5 and 6)
halt 7001 incident drill
status
recover 7001
reset 7001 root cause recorded; evidence frozen
recover 7001
reconcile
enable 7001 LIVE
recover 7001
reconcile
enable 7001 SHADOW
# Step 6: end of day (section 4)
stop 7001
enable 7001 SHADOW
status
quit
```

`walk-paper.txt` (the same drill in PAPER with operator 31; it adds one
`venue` line so that the PAPER order is filled by the synthetic sandbox):

```text
# DRYRUN-043-01 human walk-through (TPLAT-070), PAPER, operator 31
# Step 1: startup (section 2)
status
start
tick 101 BEST_BID 99.95 100
tick 101 BEST_ASK 100.05 100
tick 101 TRADE 100 100
tick 102 BEST_BID 249.95 100
tick 102 BEST_ASK 250.05 100
tick 102 TRADE 250 100
heartbeat
enable 0 PAPER
enable 31 SHADOW
enable 31 PAPER
recover 31
reconcile
enable 31 PAPER
# Step 2: monitoring (section 3)
venue 90000 FILL 10 100
intent 101 5 BUY 10 LIMIT 100
advance 1
heartbeat
status
# Step 3: injected stale-data halt (sections 3 and 5)
advance 121000
heartbeat
intent 101 5 BUY 10 LIMIT 100
enable 31 PAPER
status
# Step 4: recovery from the stale-data halt (section 6)
recover 31
reset 0 fresh data restored
reset 31 fresh data restored
reset 31 again
recover 31
enable 31 PAPER
recover 31
tick 101 BEST_BID 99.95 100
tick 101 BEST_ASK 100.05 100
tick 101 TRADE 100 100
tick 102 BEST_BID 249.95 100
tick 102 BEST_ASK 250.05 100
tick 102 TRADE 250 100
reconcile
enable 31 PAPER
# Step 5: emergency halt and two-step recovery (sections 5 and 6)
halt 31 incident drill
status
recover 31
reset 31 root cause recorded; evidence frozen
recover 31
reconcile
enable 31 LIVE
recover 31
reconcile
enable 31 PAPER
# Step 6: end of day (section 4)
stop 31
enable 31 PAPER
status
quit
```

The configs are the synthetic RISK-RUNNER-64 config of
`tests/test_platform_runner.cpp` (effective 2026-01-05T03:00:00Z, approved at
02:00:00Z). The start time `--start-ns 1767584100000000000` is
2026-01-05T03:35:00Z, after both.

### 8.3 Running the walk-through

Run SHADOW first, then PAPER, from the working folder (`<repo>` is the
repository root). Each run uses a journal file that does not exist yet:
`FileJournal::open` continues the hash chain of an existing file, so a
second run into the same file is a different journal.

**Interactive (the Lead Operator types each command).** Start the console:

```text
"<repo>\build\debug\src\platform_runner\trading_platform_runner.exe" --risk-config risk-shadow.cfg --approval approval-shadow.txt --start-ns 1767584100000000000 --journal journal-shadow.log
```

The first line is `# trading_platform_runner (TPLAT-064): offline only;
LIVE is NO-GO`. Type the lines of `walk-shadow.txt` one at a time (comment
lines may be skipped) and compare each result with the expected transcript
in section 8.5 before typing the next. After `quit` the console prints
`# commands 53 errors 12` and exits with status 0. Repeat for PAPER with
`risk-paper.cfg`, `approval-paper.txt`, `walk-paper.txt`, and
`journal-paper.log`; it ends with `# commands 54 errors 12`.

**Scripted (the evidence transcript).** Run each script into a new journal
and keep the transcript:

```text
"<repo>\build\debug\src\platform_runner\trading_platform_runner.exe" --risk-config risk-shadow.cfg --approval approval-shadow.txt --start-ns 1767584100000000000 --script walk-shadow.txt --journal evidence-journal-shadow.log > evidence-transcript-shadow.txt
"<repo>\build\debug\src\platform_runner\trading_platform_runner.exe" --risk-config risk-paper.cfg --approval approval-paper.txt --start-ns 1767584100000000000 --script walk-paper.txt --journal evidence-journal-paper.log > evidence-transcript-paper.txt
```

Then record the SHA-256 of the four evidence files (PowerShell:
`Get-FileHash -Algorithm SHA256 evidence-*`). The run is deterministic: on
the same commit and inputs, the Lead Operator's and the Independent
Reviewer's transcripts and journals have the same hashes. A difference is a
finding: stop and record it.

Exit status: 0 when the session ran, 2 on a usage or file error (including
a journal file that cannot be opened), 3 when the composition could not be
built (for example a config with a CR or a wrong checksum).

### 8.4 Steps, expected results, and the step 5 deviation

Each step names the script lines, the expected results (section 8.5 has
every command's result), and what to check in the `status` output. The
SHADOW run uses operator 7001 and mode SHADOW; the PAPER run uses operator
31 and mode PAPER.

| Step | Runbook | Commands | Expected results | Check in `status` |
|---|---|---|---|---|
| 1. Startup | 2 | `status`, `start`, six `tick`s, `heartbeat`, three refused enables, `recover`, `reconcile`, `enable` | First `status`: `trading_state BOOT`, every self-test `NOT_RUN`. `start` gives `DATA_WARMUP`; the warm-up `heartbeat` gives `RECONCILING`. `enable 0 ...` is `error INVALID_OPERATOR`; the other mode is `error MODE_NOT_CONFIGURED` (nothing applied); an enable before MATCH is `error FAIL_CLOSED state=HALTED latch=CLEAR`. `recover` returns to `RECONCILING`; after `reconcile` (MATCH) the enable gives `ok state=SHADOW` or `ok state=PAPER` | (second `status`) every `self_test{...} PASS`; `reachable_state` lists no `LIMITED_LIVE` or `LIVE` |
| 2. Monitoring | 3 | (PAPER: `venue 90000 FILL 10 100`), `intent`, `advance 1`, `heartbeat`, `status` | `ok` in the trading mode | SHADOW: `requests_sent 0`, `requests_withheld 1` (zero sends). PAPER: `requests_sent 1`, intent `client_order_id=90000 send=SENT`, `engine_unresolved 0`. Both: `tp_reconciliations_total{status="MATCH"} 1` |
| 3. Stale-data halt | 3, 5 | `advance 121000`, `heartbeat`, `intent`, `enable`, `status` | `heartbeat`: `error FAIL_CLOSED state=HALTED latch=SET`. The intent is accepted as a command but rejected by RMS. The enable is refused (`FAIL_CLOSED`) | `kill_switch_active 1`, `kill_switch_cause MARKET_DATA_INVALID`; alerts `MARKET_DATA_STALE_ERROR` (#7) and `TRADING_HALTED ... cause=MARKET_DATA_INVALID` (#1); `rejections_by_primary_code{code="RMS_TRADING_DISABLED"} 1` |
| 4. Recovery from the stale-data halt | 6 | `recover` (refused), `reset 0 ...` (refused), `reset`, `reset ... again` (refused), `recover`, `enable` (refused before MATCH), `recover`, six fresh `tick`s, `reconcile`, `enable` | `recover` before the reset: `error FAIL_CLOSED state=HALTED latch=SET` (`CAUSE_NOT_CLEARED`). `reset 0`: `error INVALID_OPERATOR`. `reset`: `ok state=HALTED latch=CLEAR` (state stays `HALTED`). A second reset: `error KILL_SWITCH_REFUSED`. `recover`: `RECONCILING`. An enable before MATCH: `error FAIL_CLOSED state=HALTED`. Then `recover`, fresh data, MATCH, and the enable resumes the mode | (none in this step; the next `status` shows `latch_resets 1`) |
| 5. Emergency halt and two-step recovery | 5, 6 | `halt ... incident drill`, `status`, `recover` (refused), `reset`, `recover`, `reconcile`, `enable ... LIVE` (refused), `recover`, `reconcile`, `enable` | `halt`: `ok state=HALTED latch=SET`. `recover` before the reset: `error FAIL_CLOSED`. `reset`: `ok state=HALTED latch=CLEAR`. `recover`, `reconcile`: `RECONCILING`. `enable ... LIVE`: `error FAIL_CLOSED state=HALTED` (a future mode fails closed). Then `recover`, MATCH, and the enable resumes the mode | `kill_switch_cause KILL_SWITCH`, `operator_halts 1`, `latch_resets 1`, alert `TRADING_HALTED ... cause=KILL_SWITCH` |
| 6. End of day | 4 | `stop`, `enable` (refused), `status`, `quit` | `stop`: `ok state=DISABLED latch=CLEAR`; the enable from `DISABLED`: `error FAIL_CLOSED state=DISABLED`; `quit`: `ok quit` | `trading_state DISABLED`, `latch_resets 2`, alert `TRADING_DISABLED`; SHADOW still `requests_sent 0`, PAPER `requests_sent 1` |

**Step 5 deviation of the desk check, resolved.** The TPLAT-043 desk check
could not run recovery through `ShadowRunner` and walked it in PAPER with
operator 31 in `kill_switch_test` instead (section 8.1, step 5). With the
TPLAT-064 console, `runner::PlatformRunner` runs the canonical two-step
recovery in both modes: step one `reset` (`reset_latch`), then step two
`recover` (`request_recovery`), `reconcile`, and `enable` (`human_enable`).
Steps 4 and 5 above run it in SHADOW with operator 7001 and in PAPER with
operator 31, each refusal failing closed. `ShadowRunner` still exposes no
recovery; the pack does not use it.

**Observations from the agent's pre-run (TPLAT-070).** The author ran both
scripts with the console binary on the TPLAT-069 tree to confirm sections
8.4 and 8.5. This is not an operator action and not a sign-off. It found:

- O-1. The two warm-up rounds of six `tick`s each raise three
  `MARKET_SEQUENCE_ANOMALY` (#10, WARNING) alerts. The console numbers the
  feed sequence per instrument, and the observability collector checks it
  per producer, so instrument 102's first ticks look like a regression.
  Expected in this pack; not an operator error. Recorded for a later row.
- O-2. An enable before MATCH, or of a future mode, halts without setting
  the latch (`latch=CLEAR`, cause `-`): the state machine refused the input,
  no fail-closed trigger fired. Recovery from it is `recover`, `reconcile`,
  `enable`, without a reset (steps 1 and 5).
- O-3. A stale-data halt is journaled with cause `MARKET_DATA_INVALID`: the
  runner folds stale, out-of-sequence, invalid, and crossed data into that
  cause. Alert #7 `MARKET_DATA_STALE_ERROR` precedes it.
- O-4. PAPER needs the order's events applied before a halt. If a halt
  comes while the order is still working, or before a `heartbeat` applies
  its fill, the order stays unresolved, reconciliation reports MISMATCH,
  and trading stays `HALTED` (limitation 1: the runner applies no
  reconciliation resolution). This is why the PAPER script runs
  `advance 1` and `heartbeat` after the intent.

### 8.5 Expected transcripts

Every command line and the first line of its result, in order (the full
`status` report after each `# platform status (TPLAT-064)` line is not
repeated here; section 8.4 lists what to check in it). A transcript that
differs from these lines is a finding.

SHADOW (`walk-shadow.txt`):

```text
> status
# platform status (TPLAT-064)
> start
ok state=DATA_WARMUP latch=CLEAR
> tick 101 BEST_BID 99.95 100
ok state=DATA_WARMUP latch=CLEAR
> tick 101 BEST_ASK 100.05 100
ok state=DATA_WARMUP latch=CLEAR
> tick 101 TRADE 100 100
ok state=DATA_WARMUP latch=CLEAR
> tick 102 BEST_BID 249.95 100
ok state=DATA_WARMUP latch=CLEAR
> tick 102 BEST_ASK 250.05 100
ok state=DATA_WARMUP latch=CLEAR
> tick 102 TRADE 250 100
ok state=DATA_WARMUP latch=CLEAR
> heartbeat
ok state=RECONCILING latch=CLEAR
> enable 0 SHADOW
error INVALID_OPERATOR state=RECONCILING latch=CLEAR
> enable 7001 PAPER
error MODE_NOT_CONFIGURED state=RECONCILING latch=CLEAR
> enable 7001 SHADOW
error FAIL_CLOSED state=HALTED latch=CLEAR
> recover 7001
ok state=RECONCILING latch=CLEAR
> reconcile
ok state=RECONCILING latch=CLEAR
> enable 7001 SHADOW
ok state=SHADOW latch=CLEAR
> intent 101 5 BUY 10 LIMIT 100
ok state=SHADOW latch=CLEAR
> advance 1
ok now=1767584100001000000
> heartbeat
ok state=SHADOW latch=CLEAR
> status
# platform status (TPLAT-064)
> advance 121000
ok now=1767584221001000000
> heartbeat
error FAIL_CLOSED state=HALTED latch=SET
> intent 101 5 BUY 10 LIMIT 100
ok state=HALTED latch=SET
> enable 7001 SHADOW
error FAIL_CLOSED state=HALTED latch=SET
> status
# platform status (TPLAT-064)
> recover 7001
error FAIL_CLOSED state=HALTED latch=SET
> reset 0 fresh data restored
error INVALID_OPERATOR state=HALTED latch=SET
> reset 7001 fresh data restored
ok state=HALTED latch=CLEAR
> reset 7001 again
error KILL_SWITCH_REFUSED state=HALTED latch=CLEAR
> recover 7001
ok state=RECONCILING latch=CLEAR
> enable 7001 SHADOW
error FAIL_CLOSED state=HALTED latch=CLEAR
> recover 7001
ok state=RECONCILING latch=CLEAR
> tick 101 BEST_BID 99.95 100
ok state=RECONCILING latch=CLEAR
> tick 101 BEST_ASK 100.05 100
ok state=RECONCILING latch=CLEAR
> tick 101 TRADE 100 100
ok state=RECONCILING latch=CLEAR
> tick 102 BEST_BID 249.95 100
ok state=RECONCILING latch=CLEAR
> tick 102 BEST_ASK 250.05 100
ok state=RECONCILING latch=CLEAR
> tick 102 TRADE 250 100
ok state=RECONCILING latch=CLEAR
> reconcile
ok state=RECONCILING latch=CLEAR
> enable 7001 SHADOW
ok state=SHADOW latch=CLEAR
> halt 7001 incident drill
ok state=HALTED latch=SET
> status
# platform status (TPLAT-064)
> recover 7001
error FAIL_CLOSED state=HALTED latch=SET
> reset 7001 root cause recorded; evidence frozen
ok state=HALTED latch=CLEAR
> recover 7001
ok state=RECONCILING latch=CLEAR
> reconcile
ok state=RECONCILING latch=CLEAR
> enable 7001 LIVE
error FAIL_CLOSED state=HALTED latch=CLEAR
> recover 7001
ok state=RECONCILING latch=CLEAR
> reconcile
ok state=RECONCILING latch=CLEAR
> enable 7001 SHADOW
ok state=SHADOW latch=CLEAR
> stop 7001
ok state=DISABLED latch=CLEAR
> enable 7001 SHADOW
error FAIL_CLOSED state=DISABLED latch=CLEAR
> status
# platform status (TPLAT-064)
> quit
ok quit
```

PAPER (`walk-paper.txt`):

```text
> status
# platform status (TPLAT-064)
> start
ok state=DATA_WARMUP latch=CLEAR
> tick 101 BEST_BID 99.95 100
ok state=DATA_WARMUP latch=CLEAR
> tick 101 BEST_ASK 100.05 100
ok state=DATA_WARMUP latch=CLEAR
> tick 101 TRADE 100 100
ok state=DATA_WARMUP latch=CLEAR
> tick 102 BEST_BID 249.95 100
ok state=DATA_WARMUP latch=CLEAR
> tick 102 BEST_ASK 250.05 100
ok state=DATA_WARMUP latch=CLEAR
> tick 102 TRADE 250 100
ok state=DATA_WARMUP latch=CLEAR
> heartbeat
ok state=RECONCILING latch=CLEAR
> enable 0 PAPER
error INVALID_OPERATOR state=RECONCILING latch=CLEAR
> enable 31 SHADOW
error MODE_NOT_CONFIGURED state=RECONCILING latch=CLEAR
> enable 31 PAPER
error FAIL_CLOSED state=HALTED latch=CLEAR
> recover 31
ok state=RECONCILING latch=CLEAR
> reconcile
ok state=RECONCILING latch=CLEAR
> enable 31 PAPER
ok state=PAPER latch=CLEAR
> venue 90000 FILL 10 100
ok state=PAPER latch=CLEAR
> intent 101 5 BUY 10 LIMIT 100
ok state=PAPER latch=CLEAR
> advance 1
ok now=1767584100001000000
> heartbeat
ok state=PAPER latch=CLEAR
> status
# platform status (TPLAT-064)
> advance 121000
ok now=1767584221001000000
> heartbeat
error FAIL_CLOSED state=HALTED latch=SET
> intent 101 5 BUY 10 LIMIT 100
ok state=HALTED latch=SET
> enable 31 PAPER
error FAIL_CLOSED state=HALTED latch=SET
> status
# platform status (TPLAT-064)
> recover 31
error FAIL_CLOSED state=HALTED latch=SET
> reset 0 fresh data restored
error INVALID_OPERATOR state=HALTED latch=SET
> reset 31 fresh data restored
ok state=HALTED latch=CLEAR
> reset 31 again
error KILL_SWITCH_REFUSED state=HALTED latch=CLEAR
> recover 31
ok state=RECONCILING latch=CLEAR
> enable 31 PAPER
error FAIL_CLOSED state=HALTED latch=CLEAR
> recover 31
ok state=RECONCILING latch=CLEAR
> tick 101 BEST_BID 99.95 100
ok state=RECONCILING latch=CLEAR
> tick 101 BEST_ASK 100.05 100
ok state=RECONCILING latch=CLEAR
> tick 101 TRADE 100 100
ok state=RECONCILING latch=CLEAR
> tick 102 BEST_BID 249.95 100
ok state=RECONCILING latch=CLEAR
> tick 102 BEST_ASK 250.05 100
ok state=RECONCILING latch=CLEAR
> tick 102 TRADE 250 100
ok state=RECONCILING latch=CLEAR
> reconcile
ok state=RECONCILING latch=CLEAR
> enable 31 PAPER
ok state=PAPER latch=CLEAR
> halt 31 incident drill
ok state=HALTED latch=SET
> status
# platform status (TPLAT-064)
> recover 31
error FAIL_CLOSED state=HALTED latch=SET
> reset 31 root cause recorded; evidence frozen
ok state=HALTED latch=CLEAR
> recover 31
ok state=RECONCILING latch=CLEAR
> reconcile
ok state=RECONCILING latch=CLEAR
> enable 31 LIVE
error FAIL_CLOSED state=HALTED latch=CLEAR
> recover 31
ok state=RECONCILING latch=CLEAR
> reconcile
ok state=RECONCILING latch=CLEAR
> enable 31 PAPER
ok state=PAPER latch=CLEAR
> stop 31
ok state=DISABLED latch=CLEAR
> enable 31 PAPER
error FAIL_CLOSED state=DISABLED latch=CLEAR
> status
# platform status (TPLAT-064)
> quit
ok quit
```

### 8.6 Sign-off (human)

Filled only by the two humans who did the walk-through, each for their own
row, in a human-authorized commit. Never filled, pre-filled, or simulated by
an agent. The Lead Operator and the Independent Reviewer are different
people. The evidence reference names the commit walked, the modes run, and
the SHA-256 of the evidence transcripts and journals (section 8.3). How a
signer is identified (name, initials, or an internal reference) is the Human
Owner's decision at signing; no contact detail or credential is recorded.


| Role | Name | Date | Commit walked | Modes run | Evidence reference | Signature |
|---|---|---|---|---|---|---|
| Lead Operator | Operator A | 2/10/2026 | eee22ff | SHADOW, PAPER | evidence-journal-paper.log 69F362E4A3C6966688A39127EC66C1D346585CAB728E83CB2F8D64A6B76B0BB4; evidence-journal-shadow.log 1C19273975E0F07F72006D25CD0B7A3D46C69AA7239D4F536524CC98B1F7204C; evidence-transcript-paper.txt 12C6C6951BE2C962C1BE927C74743F66CDDDEF1DB5B9328BB9A437DA4367DCA6; evidence-transcript-shadow.txt 0BC2C0C92AAB1209EF09653BBF453186FA5EA777488936FB9A98EE0D7E34B169 | OA |
| Independent Reviewer | Reviewer B | 2/10/2026 | eee22ff | SHADOW, PAPER | evidence-journal-paper.log 69F362E4A3C6966688A39127EC66C1D346585CAB728E83CB2F8D64A6B76B0BB4; evidence-journal-shadow.log 1C19273975E0F07F72006D25CD0B7A3D46C69AA7239D4F536524CC98B1F7204C; evidence-transcript-paper.txt 12C6C6951BE2C962C1BE927C74743F66CDDDEF1DB5B9328BB9A437DA4367DCA6; evidence-transcript-shadow.txt 0BC2C0C92AAB1209EF09653BBF453186FA5EA777488936FB9A98EE0D7E34B169 | RB |

