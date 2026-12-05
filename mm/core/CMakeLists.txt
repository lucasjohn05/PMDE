# core: deterministic, no I/O, no clocks, no threads. Links nothing.
add_library(mm_core INTERFACE)
target_include_directories(mm_core INTERFACE ${PROJECT_SOURCE_DIR})
