# replay: deterministic replay of RMS decisions from the audit journal
# (TPLAT-022; component-boundaries.md section 4). It re-evaluates journaled
# risk inputs through rms and compares the decisions byte for byte. No I/O and
# no clock reads; the journal reader and the clock are injected. Depends only
# on domain_contracts, audit_api, and rms
# (scripts/check_dependency_direction.py).
add_library(replay STATIC
    replay_engine.cpp
)
target_sources(replay
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/replay/replay_engine.hpp
)
target_link_libraries(replay
    PUBLIC
        domain_contracts
        audit_api
        rms
    PRIVATE
        tp_warnings
)
target_compile_features(replay PUBLIC cxx_std_20)
