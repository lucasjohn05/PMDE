cmake_minimum_required(VERSION 3.25)
project(ladder_mm LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(MM_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(MM_BUILD_TESTS "Build the GoogleTest suite" ON)

if(MM_SANITIZE)
    # Applied to everything, dependencies included, so ASan sees every
    # allocation. -fno-sanitize-recover makes any UBSan report a failure.
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all
                        -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

# Warnings are errors on our own targets only; dependencies keep theirs.
function(mm_strict target)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror
                                             -Wconversion -Wsign-conversion -Wshadow)
endfunction()

include(FetchContent)
set(FETCHCONTENT_QUIET ON)

# --- the four runtime dependencies (CLAUDE.md) -----------------------------
find_package(CURL REQUIRED)
find_package(OpenSSL REQUIRED)

FetchContent_Declare(nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
    URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d)
FetchContent_MakeAvailable(nlohmann_json)

# IXWebSocket with OpenSSL for TLS and without zlib (permessage-deflate),
# so it adds no dependency beyond the four.
set(USE_TLS ON CACHE BOOL "" FORCE)
set(USE_OPEN_SSL ON CACHE BOOL "" FORCE)
set(USE_ZLIB OFF CACHE BOOL "" FORCE)
FetchContent_Declare(ixwebsocket
    GIT_REPOSITORY https://github.com/machinezone/IXWebSocket.git
    GIT_TAG v11.4.5
    GIT_SHALLOW TRUE
    SYSTEM)  # its headers are not held to our warning flags
FetchContent_MakeAvailable(ixwebsocket)

# --- our code ----------------------------------------------------------------
add_subdirectory(core)
add_subdirectory(io)
add_subdirectory(log)
add_subdirectory(app)

if(MM_BUILD_TESTS)
    FetchContent_Declare(googletest
        URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
    enable_testing()
    add_subdirectory(tests)
endif()
