# The live loop is a library so tests can drive it.
add_library(mm_app STATIC live_loop.cpp alert_feed.cpp)
target_include_directories(mm_app PUBLIC ${PROJECT_SOURCE_DIR})
target_link_libraries(mm_app PUBLIC mm_core mm_io mm_log)
mm_strict(mm_app)

add_executable(mm_replay mm_replay.cpp)
target_link_libraries(mm_replay PRIVATE mm_core mm_io mm_log)
mm_strict(mm_replay)

add_executable(kalshi_check kalshi_check.cpp)
target_link_libraries(kalshi_check PRIVATE mm_io)
mm_strict(kalshi_check)

add_executable(mm_live mm_live.cpp)
target_link_libraries(mm_live PRIVATE mm_app)
mm_strict(mm_live)

add_executable(mm_alert mm_alert.cpp)
target_link_libraries(mm_alert PRIVATE mm_app)
mm_strict(mm_alert)

# Q17's one-off check (docs/open-questions.md); sends an order only with
# --send-one-order.
add_executable(ioc_probe ioc_probe.cpp)
target_link_libraries(ioc_probe PRIVATE mm_app)
mm_strict(ioc_probe)
