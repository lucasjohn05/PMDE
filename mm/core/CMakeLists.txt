# core: deterministic, no I/O, no clocks, no threads. Links nothing but
# the standard library.
add_library(mm_core STATIC
    alert_taker.cpp
    book.cpp
    consistency.cpp
    events.cpp
    fees.cpp
    fill_sim.cpp
    inventory.cpp
    ladder.cpp
    ladder_model.cpp
    orders.cpp
    quoter.cpp
    risk.cpp
    strategy.cpp
    strike.cpp
)
target_include_directories(mm_core PUBLIC ${PROJECT_SOURCE_DIR})
mm_strict(mm_core)
