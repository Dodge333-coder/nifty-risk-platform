# Offline harness tests (spec section 5). No test opens a socket or hands a
# request to the network stack; hosts are RFC 2606 reserved names only.

foreach(name endpoint_config backoff_queue credential_redaction transports handshake_drill canary_drill instrument_mapper strategy_drill risk_dashboard xts_md_feed iron_condor)
    add_executable(test_${name} test_${name}.cpp)
    target_link_libraries(test_${name} PRIVATE live_transport)
    add_test(NAME ${name} COMMAND test_${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 120)
endforeach()

add_executable(test_trending_fly test_trending_fly.cpp ${PROJECT_SOURCE_DIR}/src/trending_fly.cpp)
target_link_libraries(test_trending_fly PRIVATE live_transport)
add_test(NAME trending_fly COMMAND test_trending_fly)
set_tests_properties(trending_fly PROPERTIES TIMEOUT 120)

add_executable(test_vol_capture test_vol_capture.cpp ${PROJECT_SOURCE_DIR}/src/vol_capture.cpp)
target_link_libraries(test_vol_capture PRIVATE live_transport)
add_test(NAME vol_capture COMMAND test_vol_capture)
set_tests_properties(vol_capture PROPERTIES TIMEOUT 120)

add_executable(test_xts_gateway test_xts_gateway.cpp ${PROJECT_SOURCE_DIR}/src/xts_gateway.cpp ${PROJECT_SOURCE_DIR}/src/xts_gateway_pipe.cpp)
target_link_libraries(test_xts_gateway PRIVATE live_transport advapi32)
add_test(NAME xts_gateway COMMAND test_xts_gateway)
set_tests_properties(xts_gateway PROPERTIES TIMEOUT 120)

add_executable(test_long_probe test_long_probe.cpp ${PROJECT_SOURCE_DIR}/src/long_probe.cpp)
target_link_libraries(test_long_probe PRIVATE live_transport)
add_test(NAME long_probe COMMAND test_long_probe)
set_tests_properties(long_probe PROPERTIES TIMEOUT 120)

add_executable(test_itm_scalp test_itm_scalp.cpp)
target_link_libraries(test_itm_scalp PRIVATE live_itm_scalp_core)
add_test(NAME itm_scalp COMMAND test_itm_scalp)
set_tests_properties(itm_scalp PROPERTIES TIMEOUT 120)

add_executable(test_v6_live test_v6_live.cpp)
target_link_libraries(test_v6_live PRIVATE live_v6_core)
add_test(NAME v6_live COMMAND test_v6_live)
set_tests_properties(v6_live PROPERTIES TIMEOUT 120)
