# Build, Reproducibility, and Verification Architecture

Status: DRAFT (TPLAT-BR-001) — requires independent review (TPLAT-BR-002) and human approval.

> **Canonical Ticket Identity:** This specification was authored under canonical ticket `TPLAT-BR-001`. (Initial draft references to TPLAT-003 were updated to prevent collision with reserved ticket numbers on the committed project board).

## 1. Goals and non-goals

### 1.1 Goals
- **Reproducibility objective:** Ensure that given an identical source tree (Git commit SHA), toolchain manifest, dependency checksums, and configuration inputs, the build system produces deterministic test and replay outputs as a hard acceptance requirement. Bit-for-bit binary identity across distinct environments is a measured, future-verified objective rather than an unverified assumption.
- **Traceability:** Every compiled artifact, test log, and replay report must be unambiguously linkable to a specific source SHA, compiler build ID, dependency inventory, and operator change approval.
- **Safe multi-agent development:** Prevent autonomous or semi-autonomous AI coding agents from drifting into ad hoc build configurations, introducing unreviewed third-party code, or bypassing safety architecture via compiler or linker settings.
- **Offline and restricted-network resilience:** All routine developer and CI builds, unit tests, property tests, and replay validations must execute entirely offline without requiring network egress or ambient package downloads.
- **Windows-first development with cross-platform targets:** Support local development on modern Windows systems (MSVC / clang-cl toolchains) while ensuring CMake targets and compiler abstractions cleanly translate to future headless Linux CI environments.
- **Strict directory hygiene:** Maintain total separation between source code, static documentation, configuration templates, out-of-source build outputs, and local runtime scratch space.

### 1.2 Non-goals
- **No claim of current hermeticity or binary identity:** True hermeticity and binary bit identity are future targets that must be empirically measured and verified under controlled conditions. Platform-specific factors—including Windows PE header timestamps, PDB stream GUIDs, embedded source file paths, linker non-determinism, debug metadata, locale/timezone settings, and absolute-path leakage—must be systematically recorded, investigated, and mitigated before any binary reproducibility claim is asserted.
- **No current toolchain installation:** This document specifies target requirements, policies, and evaluation criteria. It does not assert that any compiler, package manager, CMake version, or build tool is currently installed or configured on the host.
- **No live connectivity or release automation:** No build step or script in this specification authorizes, configures, or initiates live execution, broker connectivity, or remote deployment pipelines.

## 2. Supported language and toolchain policy

### 2.1 C++ language standard baseline
- **Target standard:** Modern C++ (C++20 baseline, with prospective C++23 features evaluated on a strict compiler-support basis).
- **Decision record requirement:** The exact C++ standard version must be formally ratified in an architecture decision record prior to writing the first C++ source file.
- **Feature restriction:** Features relying on non-deterministic behavior (e.g. unseeded random devices, ambient system clock queries outside injected interfaces, uninitialized memory reads) are prohibited in domain logic.

### 2.2 Compiler families and target environments
- **Supported compiler targets (future targets, not detected facts):**
  - **Windows:** Microsoft Visual C++ (MSVC / `cl.exe` from Visual Studio / Build Tools) and LLVM/Clang (`clang-cl.exe`).
  - **Linux (future CI / headless replay):** LLVM/Clang and GCC on supported enterprise Linux distributions.
- **Host vs. target platform:** Architecture target is 64-bit exclusively (`x86_64` / `x64`). 32-bit builds are unsupported.
- **Build modes:** Standard CMake configurations supported: `Debug`, `Release`, and `RelWithDebInfo`.

### 2.3 Runtime safety checks in every build mode
- **Mandatory production safety logic:** All RMS pre-trade checks, order-state-machine transition guards, reconciliation verifications, authorization checks, and fail-closed halt triggers are runtime production logic. They must execute with identical semantics in **every build mode**, including future `Release` builds.
- **Prohibition of assertion-only safety checks:** Core risk and safety checks must **never** be implemented solely via diagnostic assertion macros (such as standard `<cassert>` `assert()`) that can be compiled out by defining `NDEBUG`.
- **Diagnostic variance only:** Build-mode distinctions (Debug vs. RelWithDebInfo vs. Release) may govern optimization levels, runtime symbol availability, and non-safety diagnostic logging depth, but must never weaken, bypass, or disable any RMS invariant or state-machine validation.
- *Status statement:* No compiler flags or build configurations are currently set.

### 2.4 Build environment evidence capture
Every build invocation intended for verification, handoff, or release candidate evidence must capture and log an immutable environment manifest containing:
- Operating system version, kernel/build number, and host architecture.
- Compiler identity, complete version string, and target triple.
- CMake executable path and version.
- Build tool (Ninja / MSBuild) path and version.
- Preset identity and active build mode (`Debug`, `Release`, `RelWithDebInfo`).
- Effective compile and link flags.
- Exact dependency versions and inventory checksums.
- Path normalization and redaction: All recorded build logs and manifests must apply path normalization to redact local usernames, machine names, and developer-specific directory prefixes to ensure environment neutrality.
- Git status, active branch, and exact commit SHA.

## 3. CMake and preset policy

### 3.1 Target-based modern CMake
- **Modern target architecture:** All build definitions must use target-based CMake (`cmake_minimum_required(VERSION 3.25...)` target). Global directory-level commands (`include_directories()`, `link_libraries()`, `add_definitions()`) are forbidden.
- **Visibility boundaries:** All compiler flags, definitions, and include paths must be scoped using `PRIVATE`, `PUBLIC`, or `INTERFACE` on specific library/executable targets.
- **Out-of-source builds:** In-source builds are strictly forbidden. The source tree must remain completely unmodified by configuration, generation, compilation, or testing.
- **Directory hygiene:** All build artifacts must reside in dedicated, git-ignored directories (e.g. `build/`, `out/`). Generated files must be emitted into the build directory, never into the source hierarchy.

### 3.2 Preset architecture (`CMakePresets.json`)
Future configuration must use standardized `CMakePresets.json` (version 6+ schema) to eliminate agent-specific command-line variations:
- **Developer presets:** Local presets for interactive debugging, rapid unit test cycles, and static analysis on developer workstations.
- **CI / verification presets:** Strict presets for clean-tree builds, warnings-as-errors enforcement, sanitizer runs, and offline regression verification.
- **Preset separation:** User-specific overrides must be isolated to untracked `CMakeUserPresets.json`, keeping `CMakePresets.json` version-controlled and reproducible.

### 3.3 Target configure/build/test sequence (conceptual)
When implemented in a future build scaffolding ticket, the verification workflow must follow an explicit, clean sequence:
1. `cmake --preset <ci-preset>` (Configure and generate out-of-source build graph).
2. `cmake --build --preset <ci-build-preset>` (Compile with warnings-as-errors).
3. `ctest --preset <ci-test-preset>` (Execute offline test ladder).

## 4. Dependency policy

### 4.1 Dependency governance and inventory
- **Explicit inventory:** No third-party library or header may be introduced without an entry in a tracked dependency inventory documenting library name, exact version, homepage/upstream repository, license type, purpose, and approving change record.
- **License compliance:** Permitted licenses are restricted to permissive open-source licenses (e.g. MIT, Apache 2.0, BSD-2/3-Clause). Copyleft licenses (GPL, AGPL, LGPL) are prohibited unless explicitly reviewed and approved by human compliance.
- **Integrity verification:** Every external source archive or package must have an authoritative cryptographic hash (SHA-256) recorded and validated prior to extraction or compilation.
- **Transitive dependency ban:** Transitive dependencies introduced by top-level packages must be individually inspected, checksummed, and license-verified. Silent, unpinned transitive additions are prohibited.
- **Software Bill of Materials (SBOM):** Future release builds must generate an automated SBOM detailing all compiled third-party components and their cryptographic digests.

### 4.2 Dependency acquisition strategies (comparative evaluation)
Before selecting an implementation strategy in a future ticket, the following approaches must be evaluated against platform requirements:

| Strategy | Advantages | Disadvantages | Suitability for TPLAT |
|---|---|---|---|
| **Vendoring (`third_party/`)** | High reproducibility potential; 100% offline at build time; no package manager required; trivial auditability in Git history. | Repository bloat for large libraries; manual update friction; binary identity still subject to compiler/linker factors. | Highly suitable for small, critical, header-only or self-contained libraries (e.g. formatting, JSON, testing). |
| **Lockfile / Content-addressed archive (`FetchContent` with offline cache)** | Clean repo root; exact SHA-256 hash pinning; automated by CMake; allows local mirroring. | Requires network on initial fetch; risk of build failure if external host is down without local cache mirror. | Viable if paired with a mandatory pre-populated offline source cache directory. |
| **vcpkg (Manifest mode with asset caching)** | Strong Windows/MSVC integration; curated ports; binary and source caching; CMake toolchain integration. | Complex infrastructure; large dependency footprint; requires bootstrapping vcpkg executable; port script churn. | Viable for Windows development provided asset caching is enforced for offline builds. |
| **Conan (Lockfiles with local remote)** | Robust cross-platform package management; strict dependency graph lockfiles; binary recipe control. | Requires Python runtime; additional tooling overhead; requires hosting or caching a dedicated package repository. | Heavyweight for initial phases; deferred consideration for enterprise-scale distribution. |

*Selection rule:* No acquisition strategy is currently selected. The initial strategy will be formally chosen in a dedicated design ticket.

### 4.3 Universal network and dependency acquisition restrictions
- **Universal authorization requirement:** No agent, CI job, developer workflow, CMake configure/build preset, or automation may install tools or acquire dependencies from a network unless a separate explicit human approval gate authorizes that specific action. This restriction applies unconditionally to:
  - Compiler, SDK, and build tool installations or updates.
  - Package manager execution (`vcpkg`, `conan`, `pip`, `npm`, etc.).
  - Direct or transitive dependency retrieval.
  - CMake configure-time network operations (including `FetchContent`, `ExternalProject`, or `file(DOWNLOAD)`).
  - Offline-cache population, seeding, or refresh operations.
  - CI runner package downloads or registry queries.
- **Fully offline verification condition:**
  - Verification presets must be configured to fail immediately rather than attempt network access.
  - Verification builds must explicitly disable/prohibit all configure-time and build-time download mechanisms (for example, exploring CMake's `FETCHCONTENT_FULLY_DISCONNECTED=ON` as one possible future mechanism, without claiming it is currently configured).
  - Routine developer checks and CI verification must pass in a network-denied, disconnected environment as an explicit verification gate.
- **Offline cache procedure policy:**
  - Any population or refresh of an offline dependency cache requires a dedicated ticket with explicit human approval.
  - All artifacts ingested into the cache must have their provenance, version, license, and SHA-256 digest recorded in the dependency inventory.
  - Cache location, storage architecture, and retention rules are future environment decisions that must be documented in a separate runbook.
  - Cache restore procedures must verify cryptographic checksums against the inventory prior to compilation.
  - No coding agent may refresh, populate, or mutate the offline cache autonomously.

## 5. Warning, analysis, and formatting policy

### 5.1 Warnings-as-errors policy
All code owned by this repository must compile with **warnings treated as errors** across all supported compilers:
- **MSVC target profile:** `/W4`, `/WX`, `/permissive-`, `/w14242`, `/w14254`, `/w14263`, `/w14265`, `/w14287`, `/we4289`, `/w14296`, `/w14311`, `/w14545`, `/w14546`, `/w14547`, `/w14549`, `/w14555`, `/w14619`, `/w14640`, `/w14826`, `/w14905`, `/w14906`, `/w14928`.
- **Clang/GCC target profile:** `-Wall`, `-Wextra`, `-Werror`, `-Wpedantic`, `-Wconversion`, `-Wsign-conversion`, `-Wshadow`, `-Wnon-virtual-dtor`, `-Wold-style-cast`, `-Wcast-align`, `-Wunused`, `-Woverloaded-virtual`, `-Wnull-dereference`, `-Wdouble-promotion`, `-Wformat=2`, `-Wimplicit-fallthrough`.
- **Exceptions and suppressions:** Warning suppressions on owned code are treated as safety deviations. Suppressions must be:
  1. Localized to the minimal possible scope (single line or function via compiler pragmas).
  2. Accompanied by a detailed comment citing the safety rationale and issue tracker ID.
  3. Approved by an independent human reviewer.
  4. Global warning disables (e.g. adding `/wdXXXX` or `-Wno-XXX` to CMake target flags) are prohibited for owned code.

### 5.2 Third-party boundary handling
- Third-party headers must be consumed using `SYSTEM` includes in CMake (`target_include_directories(... SYSTEM ...)`).
- Compiler warnings emanating from third-party code must not fail the build, but third-party headers must not bleed warnings into owned compilation units.

### 5.3 Formatting and static analysis
- **Automated formatting:** All C++ source and header files must conform to a tracked `.clang-format` configuration. Formatting checks must be enforced via an offline gate.
- **Static analysis:** Clang-Tidy (`.clang-tidy`) and MSVC Code Analysis (`/analyze`) must be integrated into the verification pipeline. Checks must include modern C++ core guidelines, concurrency guidelines, and bug-prone pattern detection.
- **Include hygiene:** Include-what-you-use (IWYU) principles must be followed to avoid transitive header dependencies and reduce build times.
- **Banned APIs and patterns:**
  - Standard C unsafe I/O and memory functions (`strcpy`, `sprintf`, `gets`, `strtok`) are banned.
  - Raw pointer resource ownership (`new`, `delete`) is banned in favor of RAII and smart pointers.
  - Ambient time queries (`std::chrono::system_clock::now()`) outside injected clock abstractions are banned in domain and RMS logic.
  - Non-deterministic pseudo-random number engines (`std::rand`) outside reproducible property harnesses are banned.

## 6. Sanitizer, fuzz, property, and fault-injection policy

### 6.1 Runtime sanitizers (toolchain-qualified)
Runtime sanitizers must be applied in accordance with toolchain and platform capabilities:
- **AddressSanitizer (ASan):** Target for Debug and RelWithDebInfo builds to detect buffer overflows, use-after-free, stack-use-after-return, and memory corruption. (Supported on both MSVC and Clang/GCC).
- **UndefinedBehaviorSanitizer (UBSan):** Target for detecting signed integer overflow, null-pointer dereferences, misaligned pointers, and undefined type punning on platforms where toolchain support exists (primarily Clang/GCC; not universally supported under native MSVC).
- **ThreadSanitizer (TSan):** Target for multi-threaded concurrency validation on supported platforms (primarily Clang/GCC on Linux; not supported under native MSVC).
- **Iterator debugging:** MSVC iterator debugging (`_ITERATOR_DEBUG_LEVEL=2`) must be enabled in Debug configurations to catch container iterator invalidations.

*Status statement:* No sanitizer runtime or build configuration exists in the repository currently.

### 6.2 Deterministic property-based testing and fuzzing
- **Property-based testing:** Invariant checking (e.g. INV-01 through INV-19 from `docs/risk/rms-invariants.md`) must be tested across broad randomized state spaces using deterministic pseudorandom seeds. A failing property test must output the exact minimal seed required to reproduce the failure.
- **Fuzz testing:** Data ingress points—including market-data normalization, journal event deserialization, and risk-limit configuration parsing—must be fuzzed using LibFuzzer or equivalent tooling to guarantee that malformed or malicious payloads fail closed without crashing or corrupting memory.

### 6.3 Fault injection harness
Domain contracts and state machines must be subjected to programmatic fault injection across injected port interfaces:
- **Persistence faults:** Simulate partial journal writes, read-only disk errors, and file corruption to verify immediate transition to `HALTED` or `DISABLED` (`RMS_AUDIT_UNAVAILABLE`).
- **Clock faults:** Simulate clock jumps, backward drift, and excessive synchronization latency to verify fail-closed halting (`RMS_TIME_UNRELIABLE`).
- **Adapter transport faults:** Simulate transport disconnects, message timeouts, or connection reset events (exact semantics `CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION`) to verify proper transition to `SUBMITTED_UNKNOWN` and `RECONCILIATION_REQUIRED`.

## 7. Test, replay, and reproducibility ladder

### 7.1 The verification ladder
Verification activities are structured into a multi-tier ladder:
- **Routine developer / per-change CI gate:** Bounded subset executed on every change (Level 0 through Level 4).
- **Periodic / release candidate gate:** Full ladder executed before release candidate sign-off (Level 0 through Level 8).

```text
Ladder Level             Verification Activity                              Gate Scope
-------------------------------------------------------------------------------------------------------
Level 0: Formatting      clang-format, LF line endings, whitespace hygiene  Per-change CI & developer
Level 1: Static Analysis Compiler warnings-as-errors, Clang-Tidy, banned API Per-change CI & developer
Level 2: Unit Tests      Isolated deterministic unit tests vs mocked ports  Per-change CI & developer
Level 3: Property Tests  Randomized invariant tests with recorded seeds     Per-change CI & developer
Level 4: Integration    Component boundary interactions (e.g. RMS+Journal) Per-change CI & developer
-------------------------------------------------------------------------------------------------------
Level 5: Replay Tests    Replay of recorded journals (decision hash check)  Release candidate
Level 6: Fault Injection Injected clock jumps, disk faults, disconnects    Release candidate
Level 7: Clean Rebuild   Full rebuild in clean directory with zero cache    Release candidate
Level 8: Reproduction    Independent reproduction on clean second machine   Release candidate
```

*Status statement:* The ladder defines future acceptance criteria. No automated test runner or CI pipeline currently executes.

### 7.2 Test fixture provenance and safety
- **Synthetic and historical fixtures:** Test fixtures (market-data captures, replay journals, configuration samples) must be completely synthetic or anonymized historical records.
- **Integrity verification:** Every fixture file must have a corresponding SHA-256 digest recorded in its parent directory.
- **Zero credential rule:** Test fixtures must never contain live account numbers, passwords, API tokens, secret keys, or broker URLs. Any fixture containing sensitive data must be rejected immediately.

### 7.3 Evidence retention
Build and test runs must generate structured evidence manifests saved to out-of-source artifact directories. These artifacts must be retained alongside release candidates.

## 8. Component boundary enforcement

### 8.1 Build-time link and visibility boundaries
The component boundaries defined in committed `docs/architecture/component-boundaries.md` must be enforced at the compiler and linker level via CMake target graphs.

**Diagram notation:** `A → B` means **`A` is permitted to depend on / link / include `B`**.

```text
                               domain-contracts
                             (base shared layer)
                                      ^
         +-------------+--------------+--------------+-------------+
         |             |              |              |             |
   market-data     strategy          rms       execution-api   audit-api
  (data ingest) (compute/signals)  (risk gate)   (interface)   (interface)
         ^             ^              ^              ^             ^
         |             |              |              |             |
         |             +-------+------+              |             |
         |                     |                     |             |
   market-data-adapter   orchestration       execution-adapter  audit-journal
    (mock/sim/future)    (wires via DI)      (mock/sim/future)   (append-only)
```

### 8.2 Boundary rules and constraints
1. **Domain contracts as base:** `domain-contracts` contains only immutable value objects and interfaces. It depends on nothing platform-specific.
2. **Strategy isolation:** `strategy` depends exclusively on `domain-contracts` (and approved read-only market state views). It is strictly forbidden from linking or including `rms`, `execution-api`, concrete execution adapters, network transports, or broker APIs.
3. **RMS independence:** `rms` depends only on `domain-contracts` and injected read-only ports (clock, state views, risk config). It must **never** link or include `strategy`, `execution-api`, concrete execution adapters, market-data adapters, network transports, or broker implementation libraries.
4. **Execution adapter gate:** Concrete execution adapters depend on `domain-contracts` and implement `execution-api`. They accept only immutable, RMS-approved `ExecutionRequest` value objects and must never link or depend on `strategy` or RMS internals.
5. **Audit / journal access:** `audit-api` defines logging interfaces usable across components without creating lateral bypasses. Concrete `audit-journal` implementations are wired by orchestration.
6. **Orchestration layer:** `orchestration` wires components via constructor dependency injection. Only orchestration references concrete adapters.
7. **No bypass path:** No compiler flag, linker setting, or intermediate target may create a direct path from `strategy` to an execution adapter or bypass the RMS.

### 8.3 Enforcement mechanisms (planned future controls)
To ensure structural boundaries cannot be eroded by future code edits, the following mechanisms are required:
- **Target visibility:** CMake targets must explicitly declare `INTERFACE`, `PUBLIC`, and `PRIVATE` dependencies. `strategy` and `rms` targets must not include adapter targets in their link graphs.
- **Forbidden-link verification:** Automated CI checks must inspect the generated CMake target graph (`cmake --graphviz` or equivalent) and fail if any forbidden edge exists.
- **Include-layer checks:** Include paths must be restricted to target include directories. Cross-component relative includes (e.g. `#include "../strategy/..."` or `#include "../rms/..."`) are strictly prohibited and must be blocked by linting or static analysis.
- **Passkey-style construction control:** To prevent unauthorized creation of authority-bearing types (such as `ExecutionRequest`), C++ construction must be restricted using private/passkey patterns (where only the RMS engine possesses the private key token required to construct an `ExecutionRequest`), combined with architecture tests. Friend declarations alone are considered insufficient because they do not protect against unauthorized linkage within the same namespace or translation unit.
- **Architecture static analysis:** Periodic static analysis rules must verify that domain components contain no prohibited system or networking includes.

*Status statement:* None of these enforcement mechanisms currently exist in the repository; they are required design constraints for future build scaffolding.

## 9. Release and evidence policy

### 9.1 Release candidate bundle requirements
A future release candidate (RC) package is an audited, reproducible evidence bundle consisting of:
- **Source provenance:** Exact Git commit SHA from `main`, with clean working-tree attestation (`git status --porcelain` is empty).
- **Environment manifest:** Exact compiler version, build tool version, OS build, and architecture, with developer paths redacted.
- **Preset and build parameters:** Preset identity, active build mode, and effective compile and link flags.
- **Dependency manifest:** Full SBOM listing every compiled dependency and its SHA-256 digest.
- **Configuration identity:** Active risk configuration schema version and content checksum.
- **Build log:** Complete build transcript demonstrating zero compiler warnings and zero errors under strict warning profiles.
- **Full-ladder verification evidence:** Complete, passing test execution logs across all ladder levels (Level 0 through Level 8, including independent reproduction).
- **Static analysis and sanitizer reports:** Clean reports from Clang-Tidy, ASan, and platform-supported sanitizers.
- **Fixture and journal digests:** Recorded SHA-256 digests of all synthetic test fixtures and replay journals used during verification.
- **Binary digests:** Cryptographic hashes (SHA-256 and SHA-512) of all compiled binaries and libraries.
- **Release notes and governance sign-offs:** Change record identifying the author, independent reviewer, and human approver.

### 9.2 Local vs. remote CI evidence
- **Local developer evidence:** Preliminary evidence generated in the developer worktree to validate compliance before requesting review.
- **Authoritative CI evidence:** Cryptographically captured, immutable build and test logs produced by an isolated, non-interactive CI runner.

*Status statement:* No release packaging, build automation, or release pipeline exists currently.

## 10. Future implementation gates

Transition from specification to implementation must proceed through discrete, human-gated tickets with canonical naming:

```text
[TPLAT-BR-001: Build & Reproducibility Spec] (Current)
                    |
                    v [Human Approval Gate]
[Future Scaffolding Ticket: C++ Build Skeleton & Toolchain Verification]
  - Out-of-source CMake scaffolding
  - Target-based library definitions (domain-contracts stub)
  - Warnings-as-errors configuration
  - Clean local build & test execution
                    |
                    v [Human Approval Gate]
[Future Hygiene Ticket: Secret Scanning & CI Hygiene]
  - Offline pre-commit secret scanners
  - Static analysis configuration (.clang-format, .clang-tidy)
  - Offline-first CI verification
                    |
                    v [Human Approval Gate]
[Phase 1 Implementation: Contracts & Core State Machines]
```

*Board governance note:* All ticket numbering and project board updates remain reserved for separate human approval. Future work must not conflict with committed ticket definitions on the project board.

Every gate requires:
1. Complete ticket packet with scope, exclusions, and verification commands.
2. Independent review by a separate agent family or human.
3. Explicit human owner authorization before code is committed to `main`.
4. Strict enforcement of `LIVE-IMPACT: NONE` (no live broker or market data access).
