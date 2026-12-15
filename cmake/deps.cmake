# Third-party dependencies, pinned to exact release tags.
include(FetchContent)
set(FETCHCONTENT_QUIET ON)

function(trade_fetch name url)
  FetchContent_Declare(${name} URL ${url} DOWNLOAD_EXTRACT_TIMESTAMP TRUE SYSTEM)
endfunction()

# simdjson: SIMD JSON parser used for every Binance message.
set(SIMDJSON_DEVELOPER_MODE OFF CACHE BOOL "" FORCE)
set(SIMDJSON_BUILD_STATIC_LIB ON CACHE BOOL "" FORCE)
trade_fetch(simdjson https://github.com/simdjson/simdjson/archive/refs/tags/v3.13.0.tar.gz)

# Quill: asynchronous logger; the hot thread only copies arguments into a queue.
set(QUILL_DISABLE_NON_PREFIXED_MACROS OFF CACHE BOOL "" FORCE)
trade_fetch(quill https://github.com/odygrd/quill/archive/refs/tags/v7.5.0.tar.gz)

# toml++: config files.
trade_fetch(tomlplusplus https://github.com/marzer/tomlplusplus/archive/refs/tags/v3.4.0.tar.gz)

FetchContent_MakeAvailable(simdjson quill tomlplusplus)

if(TRADE_TESTS)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
  trade_fetch(googletest https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz)
  FetchContent_MakeAvailable(googletest)
endif()

if(TRADE_BENCH)
  set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_WERROR OFF CACHE BOOL "" FORCE)
  trade_fetch(benchmark https://github.com/google/benchmark/archive/refs/tags/v1.9.4.tar.gz)
  FetchContent_MakeAvailable(benchmark)
endif()
