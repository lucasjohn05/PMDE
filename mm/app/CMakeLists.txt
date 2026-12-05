add_executable(mm_replay mm_replay.cpp)
target_link_libraries(mm_replay PRIVATE mm_core mm_io mm_log)
mm_strict(mm_replay)
