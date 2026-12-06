# Incident Note Template

Status: DRAFT (TPLAT-043). Copy this template for each incident; fill every
field or write `N/A` with a reason. Used by `operator-procedures.md`
(sections 5 and 6) and `kill-switch-and-recovery.md` (section 3, first item).

Rules:

- **No secrets.** No credentials, tokens, keys, account numbers, client IDs,
  or personal data. Refer to people by role and operator ID.
- **Times** are UTC, ISO 8601, with the platform `Timestamp` in nanoseconds
  where the journal has one.
- **Facts only.** Mark anything not confirmed as `UNCONFIRMED`; broker-side
  facts stay `CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION`.
- Filled-in notes hold operational evidence; keep them where the Human Owner
  decides, not in a public location.

## 1. Incident metadata

| Field | Value |
|---|---|
| Incident ID | `INC-YYYYMMDD-NN` |
| Title | |
| Severity | SEV-1 (CRITICAL alert or `DISABLED`) / SEV-2 (`HALTED`) / SEV-3 (ERROR, no halt) / SEV-4 (WARNING) |
| Mode at start | SHADOW / PAPER / REPLAY |
| Detected at (UTC, ns) | |
| Halted at (UTC, ns) | |
| Re-enabled at (UTC, ns) | |
| Detected by | Alert kind and number / operator / test |
| Lead Operator (role, operator ID) | |
| Status | OPEN / MONITORING / RESOLVED / CLOSED |

## 2. Timeline

One row per event, in time order; copy state transitions from the journal.

| UTC time | Timestamp (ns) | Journal seq | Event | State before | State after | Actor (system / operator ID) | Note |
|---|---|---|---|---|---|---|---|
| | | | | | | | |

## 3. Trigger and impact

| Field | Value |
|---|---|
| `FailClosedCause` | `MARKET_DATA_INVALID` / `JOURNAL_WRITE_FAILURE` / `JOURNAL_WRITE_FAILURE_PERSISTENT` / `TIME_UNRELIABLE` / `EXECUTION_DISCONNECT` / `ORDER_STATE_UNKNOWN` / `CONFIG_MISMATCH` / `RECONCILIATION_MISMATCH` / `KILL_SWITCH` / `INVALID_ORDER_TRANSITION` / none |
| Kill-switch source | Operator command / fail-closed trigger / loss breach / none |
| Runbook scenario row (`kill-switch-and-recovery.md` section 2) | |
| Alert kinds raised (number and name) | |
| RMS rejection codes seen | |
| Orders affected (count; states) | |
| Orders or cancels sent (SHADOW must be 0) | |
| Position impact | |
| Journal records to the secondary sink | |

## 4. Root cause analysis

**5 whys:**

1. Why?
2. Why?
3. Why?
4. Why?
5. Why?

**Root cause (one sentence):**

**Invariant mapping:**

| Invariant or rule (`rms-invariants.md` INV-xx, state-machine row, runbook rule) | Held / violated | Evidence |
|---|---|---|
| | | |

**Contributing factors:**

## 5. Evidence preservation inventory

Nothing listed here may be deleted or rotated until the incident is closed.

| Item | Value |
|---|---|
| Git commit SHA of the build | |
| Build ID / environment manifest | |
| Active config version | |
| Active config checksum (SHA-256) | |
| Approved change record ID | |
| Journal segment (file, first and last sequence) | |
| Journal head at halt (record count, last hash) | |
| Journal head at re-enable (record count, last hash) | |
| Secondary-sink records (count, location) | |
| Replay result (decision digests equal? error?) | |
| Observability snapshot / decision report saved (location) | |
| Alert log saved (location) | |

## 6. Recovery verification

| Check | Result | Evidence |
|---|---|---|
| Cause cleared (how verified) | | |
| Recovery checklist (`kill-switch-and-recovery.md` section 3) complete | | |
| No "Do NOT resume" condition (section 4) holds | | |
| Kill-switch reset: operator ID, time, reason; journaled (seq) | | |
| Operator authority verified (non-zero operator; authority from the operator-control plane) | | |
| `OPERATOR_RECOVERY` applied (seq) | | |
| Reconciliation MATCH record (seq, record hash) | | |
| `HUMAN_ENABLE`: operator ID, mode, time, reason (seq) | | |
| Resumed mode (lowest suitable) | | |
| Re-enabling operator is not the actor of an unreviewed config change | | |

## 7. Corrective and preventive actions (CAPA)

| ID | Action | Type (corrective / preventive) | Owner (role) | Ticket | Due date | Review date | Status |
|---|---|---|---|---|---|---|---|
| CAPA-1 | | | | | | | |

## 8. Lessons learned

## 9. Sign-off

At least two different people sign: the Lead Operator and an Independent
Reviewer who did not cause the incident. The Risk Officer also signs for
SEV-1, for any config or position correction, and before any resumption
after a CRITICAL alert.

| Role | Name | Date (UTC) | Signature |
|---|---|---|---|
| Lead Operator | | | |
| Independent Reviewer | | | |
| Risk Officer | | | |
