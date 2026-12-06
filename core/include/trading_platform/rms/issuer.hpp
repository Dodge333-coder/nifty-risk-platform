#pragma once

// The only definition of rms::ExecutionRequestIssuer (TPLAT-020; INV-01;
// component-boundaries.md section 3, rule R2; ADR-0002 decision 8).
//
// domain::ExecutionIssuanceKey can be created only by this class, and
// domain::ExecutionRequest can be issued only with that key. This class in
// turn has no public members: only RiskEngine can call issue(), and it does
// so only after the APPROVED RiskDecision has been durably journaled
// (INV-14). rms_test checks that no other production file defines this class
// or creates the key.

#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>

namespace trading_platform::rms {

class RiskEngine;

class ExecutionRequestIssuer {
  public:
    ExecutionRequestIssuer() = delete;

  private:
    friend class RiskEngine;

    // Issues the request for an APPROVED decision, carrying the kill-switch
    // latch epoch RMS evaluated it under (TPLAT-052); see
    // domain::ExecutionRequest::issue for the checks.
    static domain::Result<domain::ExecutionRequest> issue(domain::ContractHeader header,
                                                          domain::OrderId client_order_id,
                                                          const domain::RiskDecision& decision,
                                                          domain::KillSwitchEpoch kill_switch_epoch,
                                                          domain::Timestamp now);
};

}  // namespace trading_platform::rms
