add_executable(trade_tests
  test_core.cpp
  test_order_book.cpp
  test_book_sync.cpp
  test_binance_parse.cpp
  test_oms.cpp
  test_risk.cpp
  test_market_maker.cpp
  test_sim_exchange.cpp
  test_engine.cpp
  test_ws_api.cpp
  test_recorder.cpp
)
target_link_libraries(trade_tests PRIVATE trade_lib GTest::gtest_main)

include(GoogleTest)
gtest_discover_tests(trade_tests DISCOVERY_TIMEOUT 60)
