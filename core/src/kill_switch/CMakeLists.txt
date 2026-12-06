# kill_switch: the kill-switch latch, its activation on operator command, every
# fail-closed trigger, and loss/drawdown breach, the PAPER/SHADOW cancel policy
# through the execution port, and the human-only reset (TPLAT-040;
# kill-switch-and-recovery.md sections 1-3; INV-13). Pure: no I/O, no clock
# reads (the clock is injected), no randomness, no threads. It journals through
# the audit_api JournalWriter port and sends cancels through execution_api.
# Depends only on domain_contracts, audit_api, and execution_api; it never sends
# an order (scripts/check_dependency_direction.py; kill_switch_test scan).
add_library(kill_switch STATIC
    kill_switch.cpp
)
target_sources(kill_switch
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/kill_switch/kill_switch.hpp
)
target_link_libraries(kill_switch
    PUBLIC
        domain_contracts
        audit_api
        execution_api
    PRIVATE
        tp_warnings
)
target_compile_features(kill_switch PUBLIC cxx_std_20)
