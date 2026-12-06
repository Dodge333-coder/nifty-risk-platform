# demo_scenario_test (cmake -P): runs the repository's offline demo
# (demo/scenario.txt at the repository root, then demo/restart.txt on the same journal) through
# trading_platform_runner and checks the exit status and the key transcript
# lines, so that CI proves the demo still works. Synthetic data only; the
# journal is written under the build tree (WORK_DIR), never in the sources.
#
# Inputs: -DRUNNER=<runner exe> -DDEMO_DIR=<repo>/demo -DWORK_DIR=<build dir>

foreach(var RUNNER DEMO_DIR WORK_DIR)
    if(NOT DEFINED ${var})
        message(FATAL_ERROR "demo_scenario_test: ${var} is not set")
    endif()
endforeach()

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")
set(journal "${WORK_DIR}/journal.log")

function(run_session script start_ns out_var)
    execute_process(
        COMMAND "${RUNNER}"
            --risk-config "${DEMO_DIR}/risk_config.cfg"
            --approval "${DEMO_DIR}/approval.txt"
            --start-ns ${start_ns}
            --script "${DEMO_DIR}/${script}"
            --journal "${journal}"
        RESULT_VARIABLE code
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err)
    if(NOT code EQUAL 0)
        message(FATAL_ERROR "demo_scenario_test: ${script} exited with ${code}\n${out}\n${err}")
    endif()
    set(${out_var} "${out}" PARENT_SCOPE)
endfunction()

function(expect transcript needle)
    string(FIND "${transcript}" "${needle}" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "demo_scenario_test: transcript lacks:\n${needle}")
    endif()
endfunction()

# Session 1: the scenario.
run_session(scenario.txt 1772423100000000000 s1)
foreach(needle
        "> start\nok state=DATA_WARMUP latch=CLEAR\n"
        "> intent 101 5 SELL 65 LIMIT 120.5\nerror WRONG_STATE state=DATA_WARMUP"
        "> heartbeat\nok state=RECONCILING latch=CLEAR\n"
        "> enable 7 PAPER\nerror FAIL_CLOSED state=HALTED latch=CLEAR\n"
        "> enable 7 PAPER\nok state=PAPER latch=CLEAR\n"
        "> halt 7 kill switch drill\nok state=HALTED latch=SET\n"
        "> enable 7 PAPER\nerror FAIL_CLOSED state=HALTED latch=SET\n"
        "intent id=1 instrument=101 state=PAPER status=APPROVED primary=- client_order_id=90000 send=SENT"
        "intent id=2 instrument=101 state=PAPER status=REJECTED primary=RMS_PRICE_BAND"
        "intent id=3 instrument=102 state=PAPER status=REJECTED primary=RMS_ORDER_SIZE"
        "intent id=4 instrument=102 state=PAPER status=REJECTED primary=RMS_MARKET_STALE"
        "intent id=5 instrument=102 state=PAPER status=APPROVED primary=- client_order_id=90001 send=SENT"
        "intent id=6 instrument=101 state=HALTED status=REJECTED primary=RMS_TRADING_DISABLED"
        "kill_switch_cause KILL_SWITCH\n"
        "engine_unresolved 0\n"
        "engine_cancels_sent 1\n"
        "tp_reconciliations_total{status=\"MATCH\"} 1\n"
        "> stop 7\nok state=DISABLED"
        "# commands 40 errors 3\n")
    expect("${s1}" "${needle}")
endforeach()

# Session 2: a restart on the same journal. FileJournal::open verifies the
# whole hash chain before the runner can start.
run_session(restart.txt 1772423400000000000 s2)
foreach(needle
        "> intent 101 5 SELL 65 LIMIT 120.5\nerror WRONG_STATE state=RECONCILING"
        "> enable 7 PAPER\nok state=PAPER latch=CLEAR\n"
        "# commands 13 errors 2\n")
    expect("${s2}" "${needle}")
endforeach()

message(STATUS "demo_scenario_test: demo scenario and restart transcripts as expected")
