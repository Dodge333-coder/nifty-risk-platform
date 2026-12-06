#include <live_transport/crash_policy.hpp>

#include <windows.h>

#include <atomic>
#include <cstdlib>

namespace live_transport {

namespace {

std::atomic<bool> filter_installed{false};
std::atomic<bool> abort_disabled{false};
std::atomic<bool> handler_installed{false};

LONG WINAPI terminate_without_dump(EXCEPTION_POINTERS* /*info*/)
{
    TerminateProcess(GetCurrentProcess(), crash_exit_code);
    return EXCEPTION_EXECUTE_HANDLER;
}

void invalid_parameter(const wchar_t* /*expression*/, const wchar_t* /*function*/,
                       const wchar_t* /*file*/, unsigned int /*line*/, std::uintptr_t /*reserved*/)
{
    TerminateProcess(GetCurrentProcess(), crash_exit_code);
}

}  // namespace

void apply_process_crash_policy() noexcept
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    SetUnhandledExceptionFilter(&terminate_without_dump);
    filter_installed = true;
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    abort_disabled = true;
    _set_invalid_parameter_handler(&invalid_parameter);
    handler_installed = true;
}

CrashPolicyState query_crash_policy() noexcept
{
    const UINT mode = GetErrorMode();
    const UINT wanted = SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX;
    const bool handler_current = _get_invalid_parameter_handler() == &invalid_parameter;
    return CrashPolicyState{(mode & wanted) == wanted, filter_installed.load(),
                            abort_disabled.load(), handler_installed.load() && handler_current};
}

}  // namespace live_transport
