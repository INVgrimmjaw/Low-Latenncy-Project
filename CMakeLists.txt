cmake_minimum_required(VERSION 3.25)
project(trade VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(TRADE_NATIVE "Tune for this machine's CPU (-march=native)" ON)
option(TRADE_TESTS "Build unit tests" ON)
option(TRADE_BENCH "Build benchmarks" ON)

include(cmake/deps.cmake)

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(Boost 1.81 REQUIRED)

# Shared compile settings for everything we own (not for third-party code).
add_library(trade_options INTERFACE)
target_compile_options(trade_options INTERFACE
  -Wall -Wextra -Wpedantic
  $<$<BOOL:${TRADE_NATIVE}>:-march=native>)
target_include_directories(trade_options INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(trade_options INTERFACE BOOST_ASIO_NO_DEPRECATED)

add_library(trade_lib STATIC
  src/core/tsc_clock.cpp
  src/core/log.cpp
  src/marketdata/binance_parse.cpp
  src/net/tls_ws.cpp
  src/marketdata/binance_md_client.cpp
  src/gateway/signer.cpp
  src/gateway/binance_ws_api.cpp
  src/gateway/binance_ws_gateway.cpp
  src/backtest/recorder.cpp
  src/backtest/replayer.cpp
  src/app/config.cpp
)
target_link_libraries(trade_lib PUBLIC
  trade_options
  Threads::Threads
  OpenSSL::SSL OpenSSL::Crypto
  Boost::headers
  simdjson::simdjson
  quill::quill
  tomlplusplus::tomlplusplus)

add_executable(trade src/app/main.cpp)
target_link_libraries(trade PRIVATE trade_lib)

if(TRADE_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(TRADE_BENCH)
  add_subdirectory(bench)
endif()
