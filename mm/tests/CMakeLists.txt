add_executable(mm_tests
    alert_feed_test.cpp
    alert_taker_test.cpp
    book_test.cpp
    config_test.cpp
    consistency_test.cpp
    feeds_test.cpp
    fees_test.cpp
    fill_sim_test.cpp
    kalshi_auth_test.cpp
    kalshi_rest_test.cpp
    kalshi_ws_parse_test.cpp
    kalshi_ws_test.cpp
    ladder_model_test.cpp
    ladder_test.cpp
    series_fees_test.cpp
    live_loop_test.cpp
    order_sender_test.cpp
    quoter_test.cpp
    replay_reader_test.cpp
    rfc3339_test.cpp
    risk_inventory_orders_test.cpp
    strategy_test.cpp
    strike_test.cpp
    types_test.cpp
)
target_link_libraries(mm_tests PRIVATE mm_core mm_io mm_log mm_app ixwebsocket GTest::gtest_main)
target_compile_definitions(mm_tests PRIVATE MM_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
                                            MM_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
mm_strict(mm_tests)

include(GoogleTest)
gtest_discover_tests(mm_tests DISCOVERY_MODE PRE_TEST)

# mm_replay end to end: a 3c cross between two rungs for 3 seconds.
add_test(NAME mm_replay.finds_a_violation
         COMMAND mm_replay --session ${CMAKE_CURRENT_SOURCE_DIR}/data/violation_session.jsonl
                 --series ${CMAKE_CURRENT_SOURCE_DIR}/data/replay_series.json)
set_tests_properties(mm_replay.finds_a_violation PROPERTIES
    PASS_REGULAR_EXPRESSION "violations: 1 episodes, 1 with at least 1 contract.*G-3.480 +G-3.485 .* 3c .*\\(3.0s\\)")
# The same from stdin (--session -), the way a compressed file is read:
# zcat x.jsonl.gz | mm_replay --session - ...
add_test(NAME mm_replay.session_from_stdin
         COMMAND sh -c "$<TARGET_FILE:mm_replay> --session - --series '${CMAKE_CURRENT_SOURCE_DIR}/data/replay_series.json' < '${CMAKE_CURRENT_SOURCE_DIR}/data/violation_session.jsonl'")
set_tests_properties(mm_replay.session_from_stdin PROPERTIES
    PASS_REGULAR_EXPRESSION "violations: 1 episodes, 1 with at least 1 contract.*G-3.480 +G-3.485 .* 3c .*\\(3.0s\\)")
add_test(NAME mm_replay.gz_session_says_how
         COMMAND mm_replay --session x.jsonl.gz --series ${CMAKE_CURRENT_SOURCE_DIR}/data/replay_series.json)
set_tests_properties(mm_replay.gz_session_says_how PROPERTIES
    PASS_REGULAR_EXPRESSION "is compressed: run zcat 'x.jsonl.gz' \\| mm_replay --session -")
add_test(NAME mm_replay.rejects_unknown_options COMMAND mm_replay --nope 1)
set_tests_properties(mm_replay.rejects_unknown_options PROPERTIES WILL_FAIL TRUE)

# The backtest end to end, with the fair-market gap guard off (the fixture
# is a 33c disagreement). At t=1.0s we bid 39c on G-3.480 (under the 40c
# ask; fair is about 73c); the order rests at 1.25s, so the 1.1s print
# misses it and the 3.0s print of 8 at 39c fills our 5. G-3.480 settles
# Yes: 5 x (100c - 39c) = $3.05. The series is quadratic (replay_series.json),
# so the maker fill pays no fee.
add_test(NAME mm_replay.backtest
         COMMAND mm_replay --session ${CMAKE_CURRENT_SOURCE_DIR}/data/violation_session.jsonl
                 --params ${CMAKE_CURRENT_SOURCE_DIR}/data/replay_params.json
                 --series ${CMAKE_CURRENT_SOURCE_DIR}/data/replay_series.json
                 --config ${CMAKE_CURRENT_SOURCE_DIR}/data/replay_config_no_gap_guard.json
                 --trades ${CMAKE_CURRENT_SOURCE_DIR}/data/replay_trades.jsonl
                 --markets ${CMAKE_CURRENT_SOURCE_DIR}/data/replay_markets.json
                 --log ${CMAKE_CURRENT_BINARY_DIR}/backtest_events.jsonl)
set_tests_properties(mm_replay.backtest PROPERTIES
    PASS_REGULAR_EXPRESSION "1 fills, 5.00 contracts, fees [$]0.0000.*P&L after fees, settled: [$]3.0500")

# The pessimistic bound: the 3.0s print is at our 39c, not through it, so
# nothing fills.
add_test(NAME mm_replay.backtest_through_only
         COMMAND mm_replay --session ${CMAKE_CURRENT_SOURCE_DIR}/data/violation_session.jsonl
                 --params ${CMAKE_CURRENT_SOURCE_DIR}/data/replay_params.json
                 --series ${CMAKE_CURRENT_SOURCE_DIR}/data/replay_series.json
                 --config ${CMAKE_CURRENT_SOURCE_DIR}/data/replay_config_no_gap_guard.json
                 --trades ${CMAKE_CURRENT_SOURCE_DIR}/data/replay_trades.jsonl
                 --markets ${CMAKE_CURRENT_SOURCE_DIR}/data/replay_markets.json
                 --queue through_only
                 --log ${CMAKE_CURRENT_BINARY_DIR}/backtest_through_only.jsonl)
set_tests_properties(mm_replay.backtest_through_only PROPERTIES
    PASS_REGULAR_EXPRESSION "0 fills, 0.00 contracts.*settled: [$]0.0000")

# Fees come only from a series file, never a default.
add_test(NAME mm_replay.requires_series_fees
         COMMAND mm_replay --session ${CMAKE_CURRENT_SOURCE_DIR}/data/violation_session.jsonl)
set_tests_properties(mm_replay.requires_series_fees PROPERTIES WILL_FAIL TRUE)
add_test(NAME mm_replay.refuses_unconfirmed_fee_types
         COMMAND mm_replay --session ${CMAKE_CURRENT_SOURCE_DIR}/data/violation_session.jsonl
                 --series ${CMAKE_CURRENT_SOURCE_DIR}/data/maker_fee_series.json)
set_tests_properties(mm_replay.refuses_unconfirmed_fee_types PROPERTIES WILL_FAIL TRUE)

# The same backtest with the default 15c guard: G-3.480's fair (about 73c)
# is too far from its market, so it is never quoted and nothing fills.
add_test(NAME mm_replay.backtest_gap_guard
         COMMAND mm_replay --session ${CMAKE_CURRENT_SOURCE_DIR}/data/violation_session.jsonl
                 --params ${CMAKE_CURRENT_SOURCE_DIR}/data/replay_params.json
                 --series ${CMAKE_CURRENT_SOURCE_DIR}/data/replay_series.json
                 --trades ${CMAKE_CURRENT_SOURCE_DIR}/data/replay_trades.jsonl
                 --markets ${CMAKE_CURRENT_SOURCE_DIR}/data/replay_markets.json
                 --log ${CMAKE_CURRENT_BINARY_DIR}/backtest_gap_guard.jsonl)
set_tests_properties(mm_replay.backtest_gap_guard PROPERTIES
    PASS_REGULAR_EXPRESSION "0 fills, 0.00 contracts")
