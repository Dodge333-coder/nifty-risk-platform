# Live Transport Harness: Repository Governance and Implementing Parameters

Status: ACCEPTED (see Acceptance record). Governance and parameter record
only; no code, no repository creation, no broker access, no live capability.

## 1. Status and scope notice

This document records the decisions that ADR-0005
(`docs/adr/0005-out-of-tree-live-transport-harness-architecture.md`,
ACCEPTED) leaves to "the ticket that creates" the out-of-tree live transport
harness (ADR-0005 H1, H2, open questions 2 to 4). It is authored in TPLAT-072
on base `eee22ff` and governs the companion track row LIVE-TR-001.

It authorizes **no implementation**: it creates no harness repository, no
core export, no transport code, no build target, no network library link in
any target, no credential handling, and no connection. LIVE-TR-001 stays
`BLOCKED` until this ticket is COMPLETE and the Human Owner authorizes
LIVE-TR-001 by its own Gate 0 (ADR-0001; ADR-0005 H11, last paragraph).

**`LIMITED_LIVE` and `LIVE` remain NO-GO / BLOCKED (fail closed).** The
signed TPLAT-044 live-readiness gate review (a decision record not included
in this export) stays binding without change; items 1 to 4 of its section 7 stay unmet,
and item 5 is met (DRYRUN-043-01 signed by two different humans in
`docs/runbooks/operator-procedures.md` section 8.6).
Nothing here lifts the NO-GO, unblocks TPLAT-065, or adds a value to
`ReachableTradingState`.

Where this document and ADR-0005 differ, ADR-0005 governs. ADR-0005 is not
edited by this ticket: its open questions 2 to 4 are answered here (sections
2 and 5) and the ADR text still lists them as open. Recording these answers
in ADR-0005 itself needs an addendum ticket with its own Gate 0.

## 2. Harness repository policy (ADR-0005 open question 4)

| Item | Decision |
|---|---|
| Location | `live-transport/`, a separate project beside `core/` and outside the core tree (H1) |
| Owner | The Human Owner |
| Creation | Creating the repository, and any remote for it, is a Human Owner action (ADR-0001 section 7; H1). It happens only under LIVE-TR-001's Gate 0, not under TPLAT-072 |
| Review model | ADR-0001 applies unchanged: author != reviewer, reviewer from a different agent family or the human; execution adapters are critical (ADR-0001 section 3); every write, stage, and commit needs Human Owner authorization; no `Co-Authored-By` trailer |
| Toolchain | MSVC 19.44, `/std:c++20 /W4 /WX /permissive-`; CMake with presets; Ninja generator |
| Dependency policy | Windows SDK system libraries only: `winhttp.lib` and `ws2_32.lib`, linked by harness targets only; no third-party library and no package manager (no vcpkg, Conan, `FetchContent`, or vendored source) |
| Verification script | `verify_transport.ps1` in the harness repository (section 4) |

The toolchain version is the one stated at the TPLAT-072 Gate 0; the
LIVE-TR-001 Gate 0 confirms it against the installed Build Tools.

## 3. Core consumption (ADR-0005 H1, H2)

- The two projects live side by side in one repository: `core/` (this tree)
  and `live-transport/` (the harness). The harness consumes the core from the
  sibling directory `../core`; there is no pinned clone or export.
- The harness reads only the core's public headers (`core/include/`) and the
  libraries built from it. It never writes to `core/`.
- The dependency is one-way: nothing under `core/` includes from, links
  against, or refers to `live-transport/`.
- History: during private development the harness consumed the core through
  a standalone clone pinned at commit `3cff89b` (LIVE-TR-001). That pin was
  retired when the two projects were published together.

## 4. Verification (`verify_transport.ps1`)

Every harness build runs, in order, and fails closed on the first failure:

1. The core's `scripts/verify_offline.ps1` PASS on `core/`, unchanged (H2).
2. A check that the harness build wrote nothing under `core/`, so a modified
   core fails the run.
3. The harness build under the section 2 toolchain, warnings as errors.
4. A link-edge check: only harness targets link `winhttp.lib` or
   `ws2_32.lib`; core targets' link edges are those of the core's own build
   (H2).
5. A source scan: no `SECURITY_FLAG_IGNORE_*` value, no option that disables
   certificate, revocation, or host name checks, no bundled certificate or
   trust store, and no URI with a host name other than an RFC 2606 reserved
   name in source, tests, or fixtures (H5, H8).
6. A secret scan equivalent to the core's `scan_secrets.py`.
7. The offline harness test suite (section 5).

The script runs offline; no step contacts a remote host.

## 5. TLS verification strategy (ADR-0005 H5)

- No private trust store, no `SECURITY_FLAG_IGNORE_*` flag, and no change to
  the Windows certificate store of the host, in any build, mode, or test.
- The offline harness test suite exercises only boundaries that are reached
  before a request is handed to the network stack, plus the transport's own
  bookkeeping:
  - endpoint URI parsing and validation (H8);
  - refusal of a non-TLS scheme: `NOT_SENT` from `send()`, `NOT_STARTED`
    from `open()` (H5);
  - validation of every timeout and backoff value against its range,
    failing closed at start-up (H6, H7);
  - credential handling: opaque move-only values, wiping on destruction,
    and removal of the variable from the process environment (H9);
  - send-window fencing: a closed window closes the handle and discards a
    late response (H6);
  - telemetry redaction against the H10 allow-list.
- Tests use only RFC 2606 reserved names and open no socket.
- **End-to-end TLS chain and revocation validation against a real endpoint
  is out of scope.** It is deferred until the ADR-0005 H11 sequence is
  complete and the Human Owner and compliance have ruled on ADR-0005 open
  question 1. No connection is authorized by TPLAT-072 or LIVE-TR-001.

## 6. Implementing parameters

### 6.1 Platform

- Minimum operating system: Windows 11 or Windows Server 2022, for TLS 1.3
  in WinHTTP; TLS 1.2 is the minimum protocol and SSL 3, TLS 1.0, and TLS 1.1
  are disabled (H5).
- Certificate pinning: off. The full chain is validated against the system
  trust store with a host name match and hard-fail revocation (H5). Pinning
  stays deferred (ADR-0005 open question 2).
- Send concurrency: `send()` stays blocking and synchronous, bounded by the
  send window (ADR-0005 open question 3). Whether the composition root needs
  a separate sending thread is not decided here; any port change goes through
  ADR-0004 E2 in this repository (H3).

### 6.2 Limits

Every value is injected at start-up (H8) and validated against its range; a
missing or out-of-range value fails closed before any connection (H6).
Values marked *Gate 0* were set at the TPLAT-072 Gate 0. Values marked
*proposed* are proposed by the author and are confirmed or changed in review.

| Limit | Default | Allowed range | Source |
|---|---|---|---|
| HTTP send window (total deadline per request) | 500 ms | 100 to 5,000 ms | Gate 0 (default, ceiling); proposed (floor) |
| Connect timeout | 1,000 ms | 100 to 3,000 ms | Gate 0 (default, ceiling); proposed (floor) |
| Resolve timeout | 1,000 ms | 100 to 3,000 ms | proposed |
| TLS handshake timeout | 1,000 ms | 100 to 3,000 ms | proposed |
| Receive timeout (HTTP response) | bounded by the send window | not above the send window | proposed |
| Stream keep-alive window | 25,000 ms | 5,000 to 60,000 ms | proposed |
| Reconnect base delay | 250 ms | 100 to 1,000 ms | Gate 0 (default); proposed (range) |
| Reconnect delay cap | 5,000 ms | base delay to 5,000 ms | Gate 0 (default, ceiling) |
| Reconnect attempts | 5 | 1 to 5 | Gate 0 (default, ceiling) |
| Stream receive queue | 4,096 frames | 256 to 65,536 frames | proposed |

Backoff (proposed form): attempt *n* (from 1) waits a uniformly random delay
between 0 and `min(cap, base * 2^(n-1))` ("full jitter"). The random source
is injected, so tests are deterministic. After the last attempt the
transport stays disconnected until `open()` is called again (H7).

## 7. Decision map: ADR-0005 H1 to H11

| ADR-0005 | Where this document applies it | Consistent |
|---|---|---|
| H1 Separate repository, one-way dependency | Sections 2, 3: separate `live-transport/` project, one-way dependency on `../core`, nothing written to `core/` by the harness | Yes |
| H2 Offline proof and harness verification | Section 4 steps 1, 2, 4; this repository's checks unchanged | Yes |
| H3 Ports implemented as they are | Section 6.1: port changes only through ADR-0004 E2 here | Yes |
| H4 Port contracts | Section 5 (`NOT_SENT` / `NOT_STARTED` only before handoff); section 6.2 (bounded queue). All post-handoff failures stay `OUTCOME_UNKNOWN` | Yes |
| H5 TLS and certificates | Sections 4 step 5, 5, 6.1 | Yes |
| H6 Timeouts and send-window fencing | Section 6.2; fencing tested offline (section 5) | Yes |
| H7 Reconnection and backoff | Section 6.2 backoff values and form; no re-send of non-idempotent requests | Yes |
| H8 Endpoints injected at run time | Sections 4 step 5, 5: reserved names only; no broker host, path, URI, or IP address in either repository | Yes |
| H9 Credentials as opaque handles | Section 5; reading a real credential stays Human-only | Yes |
| H10 Redaction | Section 5 (redaction tests against the allow-list) | Yes |
| H11 Mandatory sequence | Sections 1 and 5: no connection to a real endpoint before H11 items 1 to 4 and a ruling on ADR-0005 open question 1 | Yes |

## 8. Open items

1. ADR-0005 open question 1 (sandbox testing and the TPLAT-044 order) stays
   open for the Human Owner and compliance.
2. Recording sections 2 and 6.1 in ADR-0005 itself needs an addendum ticket.
3. The *proposed* values of section 6.2 are confirmed or changed in review.
4. LIVE-TR-001's Gate 0 fixes its file list and commands.
5. Resolved in LIVE-TR-001: `verify_offline.ps1` needs a git working tree,
   so it cannot run unchanged in a `git archive` export. Under LIVE-TR-001's
   Gate 0 the pin mechanism became a standalone clone, and
   `verify_offline.ps1` passed unchanged inside it (section 4 step 1). The
   export was never edited. The pin has since been retired (section 3).

## 9. Acceptance criteria

- [x] Google Antigravity's independent review returns no unresolved blocking
      findings (REV-TPLAT-072-01).
- [x] Human Owner authorizes the local commit of TPLAT-072 (committed at
      e02e6af).
- [x] `scripts/verify_offline.ps1` PASS on the committed tree.

## 10. Acceptance record

- Authored in TPLAT-072 by Claude Code on base `eee22ff`.
- Ratified on 2026-10-02: Google Antigravity's independent review
  REV-TPLAT-072-01 approved TPLAT-072 for staging with no unresolved blocking
  findings, and the Human Owner authorized the local commit `e02e6af`.
  `scripts/verify_offline.ps1` passed on that tree. All three criteria are
  met; the status line was updated to ACCEPTED in Gate A housekeeping
  (2026-10-02).
- Acceptance records governance policy and implementing parameters only. It
  does not create the harness repository or the core export, does not
  authorize LIVE-TR-001 (which stays `BLOCKED` until its own Gate 0), and
  does not authorize network access, broker contact, credentials, or live
  work. TPLAT-044 section 7 remains binding: `LIMITED_LIVE` and `LIVE` stay
  **NO-GO / BLOCKED (fail closed)**.
- Amended in TPLAT-073 by Claude Code on base `3cff89b` (reviewer: Google
  Antigravity; Human Owner authorization by Gate 0) to reconcile the record
  with LIVE-TR-001, committed at `38cdda8` in the harness repository:
  section 3 then recorded the pin `3cff89b` and the standalone-clone export
  mechanism (replacing `eee22ff` and `git archive`; both since superseded by
  the side-by-side layout now in section 3), section 8 item 5 is
  resolved, and the status notice records TPLAT-044 section 7 item 5 as met
  (DRYRUN-043-01). Section 1 keeps base `eee22ff` as history. The amendment
  changes no decision of ADR-0005, lifts no NO-GO, and authorizes no
  connection.
