#include "app/config.hpp"

#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <toml++/toml.hpp>

#include "core/decimal.hpp"

namespace trade {

namespace {

class Reader {
 public:
  explicit Reader(const toml::table& t) : t_(t) {}

  std::string str(const char* path, const std::string& def) const {
    return t_.at_path(path).value_or(def);
  }
  int integer(const char* path, int def) const {
    return static_cast<int>(t_.at_path(path).value_or(static_cast<std::int64_t>(def)));
  }
  double real(const char* path, double def) const { return t_.at_path(path).value_or(def); }
  bool boolean(const char* path, bool def) const { return t_.at_path(path).value_or(def); }

  // Decimal given as "0.01" (exact) or as a number.
  std::int64_t fixed(const char* path, const char* def) const {
    auto node = t_.at_path(path);
    std::int64_t v = 0;
    if (!node) {
      parse_fixed(def, v);
      return v;
    }
    if (auto s = node.value<std::string>()) {
      if (!parse_fixed(*s, v)) throw std::runtime_error(std::string("config: ") + path + " is not a decimal: " + *s);
      return v;
    }
    if (auto i = node.value<std::int64_t>()) return *i * kScale;
    if (auto d = node.value<double>()) return from_double(*d);
    throw std::runtime_error(std::string("config: ") + path + " must be a decimal string");
  }

 private:
  const toml::table& t_;
};

std::string upper(std::string s) {
  for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

}  // namespace

AppConfig load_config(const std::string& path) {
  toml::table tbl;
  try {
    tbl = toml::parse_file(path);
  } catch (const toml::parse_error& e) {
    std::ostringstream os;
    os << "config " << path << ": " << e.description() << " (line " << e.source().begin.line << ")";
    throw std::runtime_error(os.str());
  }
  const Reader r(tbl);
  AppConfig c;

  c.symbol = upper(r.str("market.symbol", c.symbol));
  c.base_asset = upper(r.str("market.base_asset", c.base_asset));
  c.quote_asset = upper(r.str("market.quote_asset", c.quote_asset));
  const Price tick = r.fixed("market.tick_size", "0.01");
  if (tick <= 0) throw std::runtime_error("config: market.tick_size must be > 0");

  c.md.symbol = c.symbol;
  c.md.tick_size = tick;
  c.md.ws_host = r.str("market.ws_host", c.md.ws_host);
  c.md.ws_port = r.str("market.ws_port", c.md.ws_port);
  c.md.rest_host = r.str("market.rest_host", c.md.rest_host);
  c.md.rest_port = r.str("market.rest_port", c.md.rest_port);
  c.md.depth_interval_ms = r.integer("market.depth_interval_ms", c.md.depth_interval_ms);
  c.md.snapshot_limit = r.integer("market.snapshot_limit", c.md.snapshot_limit);
  c.md.verify_book = r.boolean("market.verify_book", c.md.verify_book);
  c.md.verify_interval_s = r.integer("market.verify_interval_s", c.md.verify_interval_s);
  c.md.busy_poll = r.boolean("market.busy_poll", c.md.busy_poll);

  c.threads.md_core = r.integer("threads.md_core", c.threads.md_core);
  c.threads.engine_core = r.integer("threads.engine_core", c.threads.engine_core);
  c.threads.gateway_core = r.integer("threads.gateway_core", c.threads.gateway_core);
  c.threads.log_core = r.integer("threads.log_core", c.threads.log_core);
  c.threads.log_sleep_ms = r.integer("threads.log_sleep_ms", c.threads.log_sleep_ms);
  if (c.threads.log_sleep_ms < 0) throw std::runtime_error("config: threads.log_sleep_ms must be >= 0");

  c.mm.tick_size = tick;
  c.mm.quote_qty = r.fixed("strategy.quote_qty", "0.0001");
  c.mm.min_half_spread_ticks = r.integer("strategy.min_half_spread_ticks", c.mm.min_half_spread_ticks);
  c.mm.vol_mult = r.real("strategy.vol_mult", c.mm.vol_mult);
  c.mm.ewma_alpha = r.real("strategy.ewma_alpha", c.mm.ewma_alpha);
  c.mm.skew_ticks_at_max_inventory = r.integer("strategy.skew_ticks_at_max_inventory", c.mm.skew_ticks_at_max_inventory);
  c.mm.max_inventory = r.fixed("strategy.max_inventory", "0.001");

  c.engine.tick_size = tick;
  c.engine.requote_ticks = r.integer("engine.requote_ticks", c.engine.requote_ticks);
  c.engine.min_requote_interval_ns = static_cast<Nanos>(r.integer("engine.min_requote_interval_ms", 100)) * 1'000'000;
  c.engine.kill_file = r.str("engine.kill_file", c.engine.kill_file);
  c.engine.stats_interval_ns = static_cast<Nanos>(r.integer("engine.stats_interval_s", 10)) * 1'000'000'000;

  c.risk.max_order_qty = r.fixed("risk.max_order_qty", "0.001");
  c.risk.max_position = r.fixed("risk.max_position", "0.002");
  c.risk.max_order_notional = r.fixed("risk.max_order_notional", "500");
  c.risk.price_band_bps = r.integer("risk.price_band_bps", c.risk.price_band_bps);
  c.risk.max_open_orders = r.integer("risk.max_open_orders", c.risk.max_open_orders);
  c.risk.max_orders_per_window = r.integer("risk.max_orders_per_10s", c.risk.max_orders_per_window);
  c.risk.window_ns = 10'000'000'000;
  c.risk.daily_loss_limit = r.fixed("risk.daily_loss_limit", "50");

  c.sim.latency_ns = static_cast<Nanos>(r.real("sim.latency_ms", 50.0) * 1e6);
  c.sim.maker_fee_ppm = static_cast<std::int64_t>(r.real("sim.maker_fee_bps", 10.0) * 100.0 + 0.5);

  c.gateway.symbol = c.symbol;
  c.gateway.base_asset = c.base_asset;
  c.gateway.quote_asset = c.quote_asset;
  c.gateway.host = r.str("gateway.host", c.gateway.host);
  c.gateway.port = r.str("gateway.port", c.gateway.port);
  c.gateway.target = r.str("gateway.target", c.gateway.target);
  c.gateway.recv_window_ms = r.integer("gateway.recv_window_ms", c.gateway.recv_window_ms);
  c.gateway.busy_poll = r.boolean("gateway.busy_poll", c.gateway.busy_poll);
  c.gateway.drop_file = r.str("gateway.drop_file", c.gateway.drop_file);

  c.data_dir = r.str("paths.data_dir", c.data_dir);
  c.out_dir = r.str("paths.out_dir", c.out_dir);
  c.log_dir = r.str("paths.log_dir", c.log_dir);

  if (c.mm.quote_qty > c.risk.max_order_qty)
    throw std::runtime_error("config: strategy.quote_qty exceeds risk.max_order_qty");
  if (c.mm.max_inventory > c.risk.max_position)
    throw std::runtime_error("config: strategy.max_inventory exceeds risk.max_position");
  return c;
}

std::string load_credentials(BinanceGatewayConfig& gw) {
  auto env = [](const char* k) -> std::string {
    const char* v = std::getenv(k);
    return v != nullptr ? v : "";
  };
  gw.api_key = env("BINANCE_API_KEY");
  gw.ed25519_key_path = env("BINANCE_ED25519_KEY");
  gw.hmac_secret = env("BINANCE_API_SECRET");
  if (!gw.api_key.empty()) return "environment";

  const char* home = std::getenv("HOME");
  if (home == nullptr) return "none";
  const std::string path = std::string(home) + "/.trade/keys.env";
  std::ifstream in(path);
  if (!in) return "none";
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') continue;
    const auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string k = line.substr(0, eq), v = line.substr(eq + 1);
    while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
    if (k == "BINANCE_API_KEY") gw.api_key = v;
    else if (k == "BINANCE_ED25519_KEY") gw.ed25519_key_path = v;
    else if (k == "BINANCE_API_SECRET") gw.hmac_secret = v;
  }
  return gw.api_key.empty() ? "none" : path;
}

std::string describe(const AppConfig& c) {
  std::ostringstream os;
  os << c.symbol << " tick " << FixedStr(c.mm.tick_size).view() << " | quote " << FixedStr(c.mm.quote_qty).view()
     << " max inv " << FixedStr(c.mm.max_inventory).view() << " min half-spread " << c.mm.min_half_spread_ticks
     << " ticks, vol x" << c.mm.vol_mult << ", skew " << c.mm.skew_ticks_at_max_inventory << " ticks at max"
     << " | risk: max pos " << FixedStr(c.risk.max_position).view() << ", max order "
     << FixedStr(c.risk.max_order_qty).view() << ", band " << c.risk.price_band_bps << "bps, "
     << c.risk.max_orders_per_window << " orders/10s, loss limit " << FixedStr(c.risk.daily_loss_limit).view()
     << " | sim latency " << c.sim.latency_ns / 1'000'000 << "ms, maker fee " << c.sim.maker_fee_ppm / 100.0
     << "bps";
  return os.str();
}

}  // namespace trade
