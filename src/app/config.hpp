#pragma once
// Application configuration, loaded from a TOML file. Prices and quantities
// are written as decimal strings ("0.01") and parsed exactly to fixed-point.

#include <string>

#include "engine/engine.hpp"
#include "gateway/binance_ws_gateway.hpp"
#include "gateway/sim_exchange.hpp"
#include "marketdata/binance_md_client.hpp"
#include "risk/risk_manager.hpp"
#include "strategy/market_maker.hpp"

namespace trade {

struct ThreadConfig {
  int md_core{2};
  int engine_core{3};
  int gateway_core{4};
  int log_core{-1};
  int log_sleep_ms{0};  // idle sleep of the logging thread; 0 = Quill's default (0.5 us, about a third of a core)
};

struct AppConfig {
  std::string symbol{"BTCUSDT"};
  std::string base_asset{"BTC"};
  std::string quote_asset{"USDT"};
  MdConfig md;
  ThreadConfig threads;
  MarketMakerParams mm;
  EngineConfig engine;
  RiskLimits risk;
  SimConfig sim;
  BinanceGatewayConfig gateway;
  std::string data_dir{"data"};
  std::string out_dir{"out"};
  std::string log_dir{"logs"};
};

// Throws std::runtime_error with a readable message on any problem.
AppConfig load_config(const std::string& path);

// Fills api_key / ed25519_key_path / hmac_secret from the environment
// (BINANCE_API_KEY, BINANCE_ED25519_KEY, BINANCE_API_SECRET), falling back to
// KEY=VALUE lines in ~/.trade/keys.env. Returns where they came from.
std::string load_credentials(BinanceGatewayConfig& gw);

// One-paragraph description of the effective settings, for the log.
std::string describe(const AppConfig& c);

}  // namespace trade
