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

include(FetchContent)

# rigtorp/SPSCQueue: header-only single-producer single-consumer queue, used
# to pass actions from the state machine thread to the networking thread.
FetchContent_Declare(spscqueue
    URL https://github.com/rigtorp/SPSCQueue/archive/refs/tags/v1.1.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR no-cmake  # header only: download, but don't build its own CMake project (tests etc.)
)
FetchContent_MakeAvailable(spscqueue)
add_library(spscqueue INTERFACE)
target_include_directories(spscqueue SYSTEM INTERFACE ${spscqueue_SOURCE_DIR}/include)

set(BABO_WARNINGS -Wall -Wextra -Wpedantic)

# Reactor backend: kqueue on macOS/BSD, epoll on Linux.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(BABO_REACTOR_BACKEND src/reactor_epoll.cpp)
else()
    set(BABO_REACTOR_BACKEND src/reactor_kqueue.cpp)
endif()

# Shared code: logging, TLS, WebSocket, connections, parsing, state machine.
add_library(babo_core STATIC
    src/event_log.cpp
    src/log_reader.cpp
    src/event_queue.cpp
    src/tls.cpp
    src/ws.cpp
    src/connection.cpp
    src/fixed_point.cpp
    src/hl_parser.cpp
    src/decoder.cpp
    src/state_machine.cpp
    src/state_tracker.cpp
    src/strategies.cpp
    src/order_manager.cpp
    src/strategy.cpp
    src/action.cpp
    src/reactor.cpp
    src/resolver.cpp
    src/feed.cpp
    ${BABO_REACTOR_BACKEND}
)
target_include_directories(babo_core PUBLIC src)
target_link_libraries(babo_core PUBLIC OpenSSL::SSL OpenSSL::Crypto spscqueue PRIVATE ZLIB::ZLIB)
target_compile_options(babo_core PRIVATE ${BABO_WARNINGS})

# Recorder + state machine: connects to Hyperliquid, logs everything, prints mid prices.
add_executable(babobot src/main.cpp)
target_link_libraries(babobot PRIVATE babo_core)
target_compile_options(babobot PRIVATE ${BABO_WARNINGS})

# Prints a binary event log as text.
add_executable(babodump src/babodump.cpp)
target_link_libraries(babodump PRIVATE babo_core)
target_compile_options(babodump PRIVATE ${BABO_WARNINGS})

# Event queue: correctness test + latency benchmark against the old file approach.
add_executable(queue_test tests/queue_test.cpp)
target_link_libraries(queue_test PRIVATE babo_core)
target_compile_options(queue_test PRIVATE ${BABO_WARNINGS})

# Step 10 strategy formulas against the worked example in the notes.
add_executable(strategy_test tests/strategy_test.cpp)
target_link_libraries(strategy_test PRIVATE babo_core)
target_compile_options(strategy_test PRIVATE ${BABO_WARNINGS})

# Reactor timers (deferred cancellation), with AddressSanitizer + UBSan: built
# from the reactor sources directly so they are instrumented too.
add_executable(reactor_test tests/reactor_test.cpp src/reactor.cpp ${BABO_REACTOR_BACKEND})
target_include_directories(reactor_test PRIVATE src)
target_compile_options(reactor_test PRIVATE ${BABO_WARNINGS} -fsanitize=address,undefined -fno-omit-frame-pointer)
target_link_options(reactor_test PRIVATE -fsanitize=address,undefined)

# State machine benchmark on a recording (e.g. virtual vs static dispatch).
add_executable(replay_bench tests/replay_bench.cpp src/alloc_counter.cpp)
target_link_libraries(replay_bench PRIVATE babo_core)
target_compile_options(replay_bench PRIVATE ${BABO_WARNINGS})

# Prints every decoded event of a recording (to compare parser versions).
add_executable(schema_inventory tools/schema_inventory.cpp)
target_link_libraries(schema_inventory PRIVATE babo_core ZLIB::ZLIB)
target_compile_options(schema_inventory PRIVATE ${BABO_WARNINGS})

add_executable(bbo_vs_l2 tools/bbo_vs_l2.cpp)
target_link_libraries(bbo_vs_l2 PRIVATE babo_core)
target_compile_options(bbo_vs_l2 PRIVATE ${BABO_WARNINGS})

add_executable(decode_dump tests/decode_dump.cpp)
target_link_libraries(decode_dump PRIVATE babo_core)
target_compile_options(decode_dump PRIVATE ${BABO_WARNINGS})

# Hyperliquid parser: strict on malformed input, tolerant of key order/extra fields.
add_executable(hl_parser_test tests/hl_parser_test.cpp)
target_link_libraries(hl_parser_test PRIVATE babo_core)
target_compile_options(hl_parser_test PRIVATE ${BABO_WARNINGS})

# The bot with heap allocation counting per thread (prints steady-state
# allocations of the networking and state machine threads at exit).
add_executable(babobot_allocs src/main.cpp src/alloc_counter.cpp)
target_link_libraries(babobot_allocs PRIVATE babo_core)
target_compile_definitions(babobot_allocs PRIVATE BABO_COUNT_ALLOCS)
target_compile_options(babobot_allocs PRIVATE ${BABO_WARNINGS})
