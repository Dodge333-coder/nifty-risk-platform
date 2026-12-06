# Trading Platform

A C++-first engineering repository for a future market-data, deterministic
strategy, independent risk-management, execution-adapter, replay, audit, and
reconciliation platform.

## Current status

Repository bootstrap only.

No market-data integration, broker/execution integration, credential handling,
live process, automation, or trading functionality exists in this baseline.

## Safety principles

- Development begins in documentation, simulation, replay, and mock environments.
- Risk controls must be independent of strategy logic and fail closed.
- No secret, token, credential, or private key belongs in source control.
- No live connectivity or order capability is added without separate review and
  explicit approval.
- All material changes require reproducible build/test evidence and review.

## Repository governance

Architecture decisions, risk invariants, and runbooks are maintained under
`docs/` (see `docs/README.md`).
