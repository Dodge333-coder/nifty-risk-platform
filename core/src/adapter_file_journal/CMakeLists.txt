# adapter_file_journal: append-only file storage implementing the audit_api
# journal ports, with simulated fault injection for tests (TPLAT-014). It
# does file I/O, so it is kept out of domain_contracts and audit_api
# (component-boundaries.md section 2, rule 1; section 4). As an adapter_*
# target, only orchestration and tests may depend on it
# (scripts/check_dependency_direction.py).
add_library(adapter_file_journal STATIC
    file_journal.cpp
)
target_sources(adapter_file_journal
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/adapters/file_journal.hpp
)
target_link_libraries(adapter_file_journal
    PUBLIC
        audit_api
        domain_contracts
    PRIVATE
        tp_warnings
)
target_compile_features(adapter_file_journal PUBLIC cxx_std_20)
