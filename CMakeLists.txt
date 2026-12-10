cmake_minimum_required(VERSION 3.16)
project(HandoffAudit LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

enable_testing()

add_library(handoff_audit_core src/audit.cpp)
target_include_directories(handoff_audit_core PUBLIC src)
target_compile_options(handoff_audit_core PRIVATE -Wall -Wextra -Wpedantic)

add_executable(handoff_audit src/main.cpp)
target_link_libraries(handoff_audit PRIVATE handoff_audit_core)
target_compile_options(handoff_audit PRIVATE -Wall -Wextra -Wpedantic)

add_executable(audit_selftest tests/selftest.cpp)
target_link_libraries(audit_selftest PRIVATE handoff_audit_core)
target_compile_options(audit_selftest PRIVATE -Wall -Wextra -Wpedantic)

# The original repository contract: replay both bench cases exactly as the
# bench ELF consumes them, and check the reference-table probe.
add_test(NAME bench_1 COMMAND sh -c "exec \"$1\" < \"$2\"" _ "${CMAKE_CURRENT_SOURCE_DIR}/devices/bench.elf" "${CMAKE_CURRENT_SOURCE_DIR}/cases/primary.txt")
add_test(NAME bench_2 COMMAND sh -c "exec \"$1\" < \"$2\"" _ "${CMAKE_CURRENT_SOURCE_DIR}/devices/bench.elf" "${CMAKE_CURRENT_SOURCE_DIR}/cases/secondary.txt")

add_executable(fixture_probe fixture_probe.cpp)
target_compile_features(fixture_probe PRIVATE cxx_std_17)
add_test(NAME tables COMMAND fixture_probe "${CMAKE_CURRENT_SOURCE_DIR}/data/loads.csv")

# Audit self-checks: device model against the real ELF, deterministic output,
# and the two dispositions of the same open handoff slip.
add_test(NAME audit_probe COMMAND handoff_audit --root "${CMAKE_CURRENT_SOURCE_DIR}" --probe --text)
set_tests_properties(audit_probe PROPERTIES PASS_REGULAR_EXPRESSION "match=yes")

add_test(NAME audit_deterministic COMMAND sh -c
    "\"$1\" --root \"$2\" --fingerprint > \"$3\" && \"$1\" --root \"$2\" --fingerprint > \"$4\" && cmp -s \"$3\" \"$4\""
    _ "$<TARGET_FILE:handoff_audit>" "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/fp1" "${CMAKE_CURRENT_BINARY_DIR}/fp2")

add_test(NAME audit_selftest COMMAND audit_selftest "${CMAKE_CURRENT_SOURCE_DIR}")

add_test(NAME audit_missing COMMAND sh -c
    "\"$1\" --root \"$2\" --missing 0 --json | grep -q '\"weighings\":5'"
    _ "$<TARGET_FILE:handoff_audit>" "${CMAKE_CURRENT_SOURCE_DIR}")

# Evidence-collection invariance: the instrument's own stdout and exit status
# must be identical before and after the audit reads its transcripts.
add_test(NAME bench_output_stable COMMAND sh -c
    "a=$(\"$1\" < \"$2\"); ra=$?; b=$(\"$1\" < \"$2\"); rb=$?; [ \"$a\" = \"$b\" ] && [ \"$ra\" = \"$rb\" ]"
    _ "${CMAKE_CURRENT_SOURCE_DIR}/devices/bench.elf" "${CMAKE_CURRENT_SOURCE_DIR}/cases/primary.txt")
add_test(NAME bench_output_stable_east COMMAND sh -c
    "a=$(\"$1\" < \"$2\"); ra=$?; b=$(\"$1\" < \"$2\"); rb=$?; [ \"$a\" = \"$b\" ] && [ \"$ra\" = \"$rb\" ]"
    _ "${CMAKE_CURRENT_SOURCE_DIR}/devices/bench.elf" "${CMAKE_CURRENT_SOURCE_DIR}/cases/secondary.txt")

# The probe compares the real ELF against the reconstructed model on both
# channels and requires both to match.
add_test(NAME audit_probe_both COMMAND sh -c
    "\"$1\" --root \"$2\" --probe --json | grep -c '\"matches\":true' | grep -qx 2"
    _ "$<TARGET_FILE:handoff_audit>" "${CMAKE_CURRENT_SOURCE_DIR}")

# A malformed (short) transcript is an input error (exit 2), not a silent
# unresolved audit.
add_test(NAME audit_rejects_short COMMAND sh -c
    "head -n 5 \"$2\" > \"$3\"; \"$1\" --root \"$4\" --west \"$3\" >/dev/null 2>&1; [ $? -eq 2 ]"
    _ "$<TARGET_FILE:handoff_audit>" "${CMAKE_CURRENT_SOURCE_DIR}/cases/primary.txt"
      "${CMAKE_CURRENT_BINARY_DIR}/short.txt" "${CMAKE_CURRENT_SOURCE_DIR}")
