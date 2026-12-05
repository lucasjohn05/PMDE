# io: everything that touches the outside world. Turns Kalshi's wire
# formats and PMDE's files into core events.
add_library(mm_io STATIC
    config.cpp
    feeds.cpp
    http.cpp
    kalshi_auth.cpp
    kalshi_rest.cpp
    kalshi_ws.cpp
    kalshi_ws_parse.cpp
    order_sender.cpp
    replay_reader.cpp
    series_fees.cpp
    rfc3339.cpp
)
target_include_directories(mm_io PUBLIC ${PROJECT_SOURCE_DIR})
target_link_libraries(mm_io PUBLIC mm_core nlohmann_json::nlohmann_json CURL::libcurl
                                   OpenSSL::Crypto ixwebsocket)
mm_strict(mm_io)
