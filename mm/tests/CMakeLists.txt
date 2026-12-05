add_executable(mm_tests
    book_test.cpp
    consistency_test.cpp
    fees_test.cpp
    ladder_model_test.cpp
    ladder_test.cpp
    strike_test.cpp
    types_test.cpp
)
target_link_libraries(mm_tests PRIVATE mm_core GTest::gtest_main)
mm_strict(mm_tests)

include(GoogleTest)
gtest_discover_tests(mm_tests DISCOVERY_MODE PRE_TEST)
