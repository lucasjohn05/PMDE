# log: the event log, JSON Lines.
add_library(mm_log INTERFACE)
target_include_directories(mm_log INTERFACE ${PROJECT_SOURCE_DIR})
target_link_libraries(mm_log INTERFACE mm_core nlohmann_json::nlohmann_json)
