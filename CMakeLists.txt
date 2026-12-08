cmake_minimum_required(VERSION 3.20)
project(babobot CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# macOS ships LibreSSL without headers; prefer Homebrew's OpenSSL 3.
if(APPLE AND NOT DEFINED OPENSSL_ROOT_DIR AND EXISTS /opt/homebrew/opt/openssl@3)
    set(OPENSSL_ROOT_DIR /opt/homebrew/opt/openssl@3)
endif()
find_package(OpenSSL 3 REQUIRED)
find_package(ZLIB REQUIRED)  # Hyperliquid l2 diffs are deflate-compressed

# simdjson: JSON parser for venue messages (downloaded at configure time).
include(FetchContent)
FetchContent_Declare(simdjson
    URL https://github.com/simdjson/simdjson/archive/refs/tags/v3.10.1.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(simdjson)

set(BABO_WARNINGS -Wall -Wextra -Wpedantic)

# Shared code: logging, TLS, WebSocket, connections, parsing, state machine.
add_library(babo_core STATIC
    src/event_log.cpp
    src/log_reader.cpp
    src/tls.cpp
    src/ws.cpp
    src/connection.cpp
    src/fixed_point.cpp
    src/hl_parser.cpp
    src/decoder.cpp
    src/state_machine.cpp
)
target_include_directories(babo_core PUBLIC src)
target_link_libraries(babo_core PUBLIC OpenSSL::SSL OpenSSL::Crypto PRIVATE simdjson::simdjson ZLIB::ZLIB)
target_compile_options(babo_core PRIVATE ${BABO_WARNINGS})

# Recorder + state machine: connects to Hyperliquid, logs everything, prints mid prices.
add_executable(babobot src/main.cpp)
target_link_libraries(babobot PRIVATE babo_core)
target_compile_options(babobot PRIVATE ${BABO_WARNINGS})

# Prints a binary event log as text.
add_executable(babodump src/babodump.cpp)
target_link_libraries(babodump PRIVATE babo_core)
target_compile_options(babodump PRIVATE ${BABO_WARNINGS})
