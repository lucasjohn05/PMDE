# log: the event log, JSON Lines.
add_library(mm_log STATIC event_log.cpp)
target_include_directories(mm_log PUBLIC ${PROJECT_SOURCE_DIR})
target_link_libraries(mm_log PUBLIC mm_core nlohmann_json::nlohmann_json)
mm_strict(mm_log)
