# audit_api: journal record format, hash-chain verification, SHA-256, the
# JournalWriter/JournalReader ports, and the in-memory fake (TPLAT-014;
# component-boundaries.md section 2, audit-api). No I/O and no clock reads;
# file storage is the adapter_file_journal adapter. Depends only on
# domain_contracts (scripts/check_dependency_direction.py).
add_library(audit_api STATIC
    journal.cpp
    memory_journal.cpp
)
target_sources(audit_api
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${PROJECT_SOURCE_DIR}/include
        FILES
            ${PROJECT_SOURCE_DIR}/include/trading_platform/audit/sha256.hpp
            ${PROJECT_SOURCE_DIR}/include/trading_platform/audit/journal.hpp
            ${PROJECT_SOURCE_DIR}/include/trading_platform/audit/memory_journal.hpp
)
target_link_libraries(audit_api
    PUBLIC
        domain_contracts
    PRIVATE
        tp_warnings
)
target_compile_features(audit_api PUBLIC cxx_std_20)
