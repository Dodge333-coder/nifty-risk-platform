# Risk-Limit Configuration Schema (Conceptual)

Status: DRAFT (TPLAT-001). **All values below are placeholders.** No real
limits, account identifiers, instruments, or credentials belong here or in any
committed config.

## 1. Principles

| Principle | Requirement |
|---|---|
| Separate from code | Limits live in configuration files, never as compiled constants. Code may define only schema and safe structural bounds (e.g. "must be > 0"). |
| Non-secret | Config contains no credentials, tokens, account IDs, endpoints, or PII. |
| Versioned | Each config has `schema_version`, `config_version`, and a content checksum. |
| Validated | Loaded config must pass schema + semantic validation (e.g. limits non-negative, child ≤ parent) or the system stays DISABLED. |
| Approved | Each `config_version` has a change record: author, reviewer(s), approver, reason, date. Author ≠ approver. |
| Effective time | `effective_from` timestamp; a config is not used before it. |
| Audited | Load, validation result, and activation are `AuditEvent`s. Every `RiskDecision` records the version + checksum. |
| Rollback | Previous approved versions retained; rollback is a new approved activation, not an edit. |
| No unsafe hot reload | Live config change only in HALTED/RECONCILING, or via a reviewed tighten-only path. Loosening always requires HALT → reload → reconcile → human enable. |
| Fail closed | Missing field ⇒ invalid; no implicit defaults for limits. |
| Mode-specific | Separate limit sets per mode (PAPER, SHADOW, future LIMITED_LIVE/LIVE). |

## 2. Conceptual structure

```yaml
# ILLUSTRATIVE SCHEMA SHAPE ONLY — every value is a placeholder.
schema_version: "<SCHEMA_VERSION>"
config_version: "<CONFIG_VERSION>"
checksum: "<CONTENT_HASH>"
effective_from: "<ISO8601_TIMESTAMP>"
change_record_id: "<CHANGE_RECORD_ID>"
mode: "<PAPER|SHADOW|LIMITED_LIVE_FUTURE|LIVE_FUTURE>"

global:
  max_gross_exposure: <PLACEHOLDER>
  max_net_exposure: <PLACEHOLDER>
  max_open_orders: <PLACEHOLDER>
  max_orders_per_window: <PLACEHOLDER>
  order_rate_window_ms: <PLACEHOLDER>

strategies:
  - strategy_id: "<STRATEGY_ID>"
    enabled: <true|false>
    max_position: <PLACEHOLDER>
    max_exposure: <PLACEHOLDER>
    allowed_order_types: ["<ORDER_TYPE>"]

underlyings:
  - underlying_key: "<UNDERLYING_KEY>"
    max_exposure: <PLACEHOLDER>

instruments:
  allow_list_ref: "<ALLOW_LIST_VERSION>"
  per_instrument_overrides: []

order:
  min_qty: <PLACEHOLDER>
  max_qty: <PLACEHOLDER>
  max_notional: <PLACEHOLDER>
  lot_rules: "CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION"

market_quality:
  max_data_age_ms: <PLACEHOLDER>
  max_price_deviation_bps: <PLACEHOLDER>
  require_two_sided_quote: <true|false>

loss:
  max_daily_loss: <PLACEHOLDER>
  max_drawdown: <PLACEHOLDER>
  on_breach: "<HALT|REDUCE_ONLY>"

margin:
  min_buffer: <PLACEHOLDER>
  source: "CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION"

session:
  trading_windows: ["<START>-<END>"]
  timezone: "<TZ>"
  max_clock_offset_ms: <PLACEHOLDER>

emergency:
  kill_switch_cancel_policy: "<CANCEL_ALL|CANCEL_RISK_INCREASING|LEAVE_WORKING>"
  auto_halt_on: ["<TRIGGER_CODES>"]
```

Hierarchy rule: a child limit (strategy/underlying/instrument) may only be
tighter than or equal to its parent; validation rejects otherwise.

## 3. Approval requirements

- Any limit intended for LIMITED_LIVE or LIVE requires human approval and
  confirmation against broker, firm, and compliance requirements
  (the open-questions register).
- Agents may propose schema changes; agents may not approve limit values.

## 4. Acceptance criteria

- [ ] Every section in the task (global, strategy, underlying, instrument,
      order, market-quality, loss/drawdown, margin, session, emergency) exists.
- [ ] No concrete numeric limit appears.
- [ ] Validation, checksum, effective time, approval, audit, rollback, and
      hot-reload rules are defined.
