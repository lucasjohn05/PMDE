add_executable(mm_tests
    book_test.cpp
    consistency_test.cpp
    fees_test.cpp
    ladder_model_test.cpp
    ladder_test.cpp
    replay_reader_test.cpp
    rfc3339_test.cpp
    strike_test.cpp
    types_test.cpp
)
target_link_libraries(mm_tests PRIVATE mm_core mm_io GTest::gtest_main)
target_compile_definitions(mm_tests PRIVATE MM_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
mm_strict(mm_tests)

include(GoogleTest)
gtest_discover_tests(mm_tests DISCOVERY_MODE PRE_TEST)

# mm_replay end to end: a 3c cross between two rungs for 3 seconds.
add_test(NAME mm_replay.finds_a_violation
         COMMAND mm_replay --session ${CMAKE_CURRENT_SOURCE_DIR}/data/violation_session.jsonl)
set_tests_properties(mm_replay.finds_a_violation PROPERTIES
    PASS_REGULAR_EXPRESSION "violations: 1 episodes, 1 with at least 1 contract.*G-3.480 +G-3.485 .* 3c .*\\(3.0s\\)")
add_test(NAME mm_replay.rejects_unknown_options COMMAND mm_replay --nope 1)
set_tests_properties(mm_replay.rejects_unknown_options PROPERTIES WILL_FAIL TRUE)
