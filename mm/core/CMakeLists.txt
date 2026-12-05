# core: deterministic, no I/O, no clocks, no threads. Links nothing but
# the standard library.
add_library(mm_core STATIC
    book.cpp
    consistency.cpp
    events.cpp
    fees.cpp
    ladder.cpp
    ladder_model.cpp
    strike.cpp
)
target_include_directories(mm_core PUBLIC ${PROJECT_SOURCE_DIR})
mm_strict(mm_core)
