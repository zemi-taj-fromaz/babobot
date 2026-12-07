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

add_executable(babobot
    src/main.cpp
    src/event_log.cpp
    src/tls.cpp
    src/ws.cpp
    src/connection.cpp
)
target_link_libraries(babobot PRIVATE OpenSSL::SSL OpenSSL::Crypto)
target_compile_options(babobot PRIVATE -Wall -Wextra -Wpedantic)
