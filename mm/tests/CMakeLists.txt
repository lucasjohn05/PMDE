add_executable(mm_tests
    price_test.cpp
)
target_link_libraries(mm_tests PRIVATE mm_core GTest::gtest_main)
mm_strict(mm_tests)

include(GoogleTest)
gtest_discover_tests(mm_tests DISCOVERY_MODE PRE_TEST)
