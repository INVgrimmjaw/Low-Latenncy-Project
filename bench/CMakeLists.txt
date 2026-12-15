add_executable(trade_bench bench_main.cpp)
target_link_libraries(trade_bench PRIVATE trade_lib benchmark::benchmark)
