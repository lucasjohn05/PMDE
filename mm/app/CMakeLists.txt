add_executable(mm_replay mm_replay.cpp)
target_link_libraries(mm_replay PRIVATE mm_core mm_io mm_log)
mm_strict(mm_replay)

add_executable(kalshi_check kalshi_check.cpp)
target_link_libraries(kalshi_check PRIVATE mm_io)
mm_strict(kalshi_check)
