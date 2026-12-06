#pragma once

// Process-local crash policy (ADR-0005 H10: crash dumps that capture process
// memory are disabled).
//
// apply_process_crash_policy() changes this process only; it never writes the
// registry, changes Windows Error Reporting settings of the host, or adds a
// library. It:
// - sets the error mode so no fault dialog or report UI is shown;
// - installs an unhandled-exception filter that terminates the process at
//   once, so the fault never reaches Windows Error Reporting (no dump);
// - stops abort() from requesting a fault report;
// - replaces the C runtime invalid-parameter handler (which would otherwise
//   request a report) with immediate termination.
//
// A __fastfail raised by the C runtime or the OS bypasses every process-local
// hook; disabling dumps for that case needs host policy and is out of scope
// (recorded in the handoff).
//
// The harness entry point calls this first. Nothing here throws.

#include <cstdint>

namespace live_transport {

inline constexpr std::uint32_t crash_exit_code = 0xC0DE0001U;

void apply_process_crash_policy() noexcept;

struct CrashPolicyState {
    bool no_fault_dialogs;        // SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX.
    bool exception_filter_installed;
    bool abort_report_disabled;
    bool invalid_parameter_handler_installed;
};

// What apply_process_crash_policy() has set in this process.
CrashPolicyState query_crash_policy() noexcept;

}  // namespace live_transport
