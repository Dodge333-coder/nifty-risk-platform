# ADR-0002: Build Reproducibility and Dependency Policy

- **Status:** ACCEPTED (ratified by Human Owner; C++20 baseline standard ratified)
- **Date:** 2026-09-30
- **Deciders:** Human owner (approver); Google Antigravity (author); Claude Code (independent reviewer, TPLAT-BR-002)

> **Canonical Ticket Identity:** This ADR was authored under canonical ticket `TPLAT-BR-001`. (Initial draft references to TPLAT-003 were corrected to avoid collision with reserved ticket numbers on the committed project board).

## Review and status record

- Authored as `TPLAT-BR-001` (Google Antigravity).
- Independently reviewed as `TPLAT-BR-002` (Claude Code): an initial review
  identified five blocking findings; after correction, the independent
  re-review returned APPROVE_FOR_STAGING. Review reports are external evidence.
- The reviewed document package was committed locally at `aaf052b`.
- The ADR was intentionally held as PROPOSED from `aaf052b` until TPLAT-BR-003.

## Acceptance record

- Formal acceptance of this ADR was authorized by the Human Owner under
  `TPLAT-BR-003` on 2026-09-30.
- ISO C++20 is explicitly ratified as the platform baseline language standard,
  satisfying the decision-record requirement in
  `docs/architecture/build-and-reproducibility.md` §2.1.
- Acceptance of this policy permits proceeding to implementation tickets, but
  acceptance alone does not commit build artifacts. Each implementation step
  requires its own human-gated ticket (canonical TPLAT-004 first).
- As of acceptance, no toolchain, dependency mechanism, CMake system, CI
  workflow, offline cache, or verification implementation has been performed.

## Context

The trading platform codebase will be implemented in C++ across multiple collaborative AI coding agents and human engineers. In multi-agent development environments, agents frequently suffer from subtle configuration drift:
- Introducing unpinned or transient third-party dependencies.
- Creating dirty in-source builds that pollute source control.
- Relying on ambient system libraries, unseeded random sources, or host-specific paths.
- Bypassing strict compiler warnings or architecture boundaries to satisfy local test scripts.

Because this platform enforces safety-critical pre-trade risk controls (RMS), deterministic replay, and hash-chained audit journaling, any non-determinism in compilation, dependency acquisition, or link-time boundaries directly threatens safety invariants (specifically INV-01, INV-02, and INV-19).

Before implementing C++ source code or build scaffolding, the platform requires an authoritative architectural policy governing build reproducibility, dependency provenance, compiler hygiene, runtime safety across build modes, and verification gates.

## Decision

1. **Documentation-first specification:** All build toolchain expectations, CMake architecture standards, dependency acquisition strategies, and verification ladders must be formally specified and reviewed in documentation before any code or build script is committed.
2. **Modern target-based CMake and out-of-source builds:** All future C++ components must be structured as target-based CMake libraries with explicit interface boundaries (`PRIVATE`, `PUBLIC`, `INTERFACE`). In-source builds are strictly forbidden; all build and test artifacts must be directed to git-ignored directories (`build/`, `out/`).
3. **Preset-driven workflows:** Configure, build, and test steps must be driven by version-controlled `CMakePresets.json` to guarantee identical flags across all developer and automated verification environments.
4. **Toolchain and environment capture:** Every build invocation must capture complete environment metadata (compiler identity, version string, target triple, CMake version, OS kernel, active build mode, and Git commit SHA) with developer paths normalized and redacted.
5. **Honest reproducibility standards:**
   - Deterministic test execution and bit-for-bit replay of journal decisions are future hard acceptance requirements.
   - Exact binary bit identity across different build environments is a measured, future-verified objective, not an unverified guarantee.
   - Known platform non-determinism (such as Windows PE header timestamps, PDB GUIDs, embedded paths, and debug metadata) must be documented, measured, and mitigated under controlled conditions before claiming binary reproducibility.
6. **Universal network and dependency acquisition restrictions:**
   - No agent, CI job, developer workflow, CMake configure/build preset, or automation may install tools or acquire dependencies from a network unless a separate explicit human approval gate authorizes that specific action.
   - This ban applies universally to compilers, SDKs, package managers (`vcpkg`, `conan`, `pip`), dependencies, transitive dependencies, CMake `FetchContent`/`ExternalProject`, CI runner downloads, and offline-cache refresh operations.
   - Future verification presets must operate fully offline and fail immediately if network access is attempted (for example, exploring `FETCHCONTENT_FULLY_DISCONNECTED` as a future CMake mechanism).
   - Offline dependency cache population requires explicit human authorization, cryptographic inventory verification, and strict agent exclusion.
7. **Runtime safety checks in all build modes:**
   - All RMS risk evaluations, order-state-machine validations, reconciliation checks, authorization verifications, and fail-closed halt triggers are runtime production logic.
   - They must execute with identical semantics in **every build mode**, including future `Release` builds, and must never be implemented solely via diagnostic assertion macros that can be compiled out via `NDEBUG`.
   - Build-mode variations (Debug vs. RelWithDebInfo vs. Release) may govern optimization and diagnostic trace depth, but never weaken safety invariants.
8. **Architectural boundary enforcement:**
   - Component dependency rules from `docs/architecture/component-boundaries.md` must be enforced at the build-system level (`A → B` means A is permitted to depend on / link / include B).
   - RMS must not link or include strategy, execution adapters, market-data adapters, or network/broker libraries. Strategy must not link RMS, execution adapters, or credentials.
   - Construction of authority-bearing types (`ExecutionRequest`) will be restricted via private/passkey patterns and architecture tests rather than friend declarations alone. Cross-component relative includes are prohibited.
9. **Tiered verification ladder:**
   - Per-change developer and CI gates execute a bounded subset (formatting, static analysis, unit tests, property tests, integration tests).
   - Release candidate approval requires execution of the complete ladder through fault injection, clean rebuilds, and independent reproduction on a second clean machine.

## Consequences

### Positive
- Prevents agent configuration drift and "works on my machine" failures.
- Establishes verifiable audit integrity and deterministic replayability.
- Enforces platform-level safety invariants (e.g. non-bypassable RMS, strategy isolation) at the compiler and linker level.
- Eliminates external supply-chain vulnerabilities through mandatory human gating for all tool and dependency acquisition.
- Guarantees that production risk checks cannot be silently compiled out of Release binaries.

### Negative
- Higher initial engineering effort and ceremony before code can be implemented.
- Slower onboarding of new third-party libraries due to mandatory audit, checksumming, and offline-cache requirements.
- Strict warning and static analysis profiles may require additional refactoring during initial scaffolding.

## Alternatives Considered

1. **Ad hoc local developer builds:**
   - *Rejected:* Agents choose their own compiler flags and directory layouts, leading to unrepeatable builds, hidden dependency leaks, and invalid test results.
2. **Dynamic dependency installation by agents:**
   - *Rejected:* Allowing agents to invoke package managers during execution risks supply-chain poisoning, unpinned transitive updates, and network dependency during critical verification cycles.
3. **In-source builds:**
   - *Rejected:* Modifies source trees, contaminates `git status`, and risks accidental check-in of build artifacts or generated binaries.
4. **Remote-only CI without local reproducibility:**
   - *Rejected:* Shifts verification burden entirely to cloud runners, slowing developer feedback loops and violating offline resilience principles.
5. **Implementation before build specification:**
   - *Rejected:* Writing domain logic before establishing build and boundary enforcement mechanisms leads to architectural erosion and dependency coupling that is difficult to reverse.

## Approval Requirements

- [x] Independent review and sign-off by Claude Code (under canonical review ticket `TPLAT-BR-002`).
- [x] Formal acceptance and ratification by the Human Owner (under `TPLAT-BR-003`, 2026-09-30).
- No C++ source code scaffolding may be introduced prior to this approval.
  (Satisfied by `TPLAT-BR-002` and `TPLAT-BR-003`; scaffolding still requires
  its own human-gated ticket, TPLAT-004.)
