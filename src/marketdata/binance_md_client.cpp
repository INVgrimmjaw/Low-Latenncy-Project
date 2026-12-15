#include "marketdata/binance_md_client.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <functional>
#include <thread>

#include "core/log.hpp"
#include "core/thread_utils.hpp"
#include "core/tsc_clock.hpp"
#include "net/tls_ws.hpp"

namespace trade {

namespace {

std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

constexpr Nanos kSec = 1'000'000'000;

}  // namespace

BinanceMdClient::BinanceMdClient(MdConfig cfg, MdQueue* engine_q, MdQueue* recorder_q)
    : cfg_(std::move(cfg)), engine_q_(engine_q), recorder_q_(recorder_q), sync_(cfg_.tick_size, cfg_.verify_book), verifier_(cfg_.tick_size) {
  diff_.bids.reserve(5000);
  diff_.asks.reserve(5000);
  snap_.bids.reserve(5000);
  snap_.asks.reserve(5000);
  verify_snap_.bids.reserve(1000);
  verify_snap_.asks.reserve(1000);
}

void BinanceMdClient::publish(const MdEvent& ev) {
  const std::size_t n = ev.used_bytes();
  auto push = [&](MdQueue& q) {
    auto fill = [&](MdEvent& slot) {
      std::memcpy(static_cast<void*>(&slot), &ev, n);  // copy only the populated bytes
      slot.publish_tsc = rdtsc();
    };
    if (q.try_push_with(fill)) return;
    counters_.queue_stalls.fetch_add(1, std::memory_order_relaxed);
    while (!q.try_push_with(fill)) {
      if (stop_->load(std::memory_order_relaxed)) return;
      cpu_relax();
    }
  };
  if (engine_q_ != nullptr) push(*engine_q_);
  if (recorder_q_ != nullptr) push(*recorder_q_);
}

void BinanceMdClient::publish_reset() {
  MdEvent ev{};
  ev.type = MdType::BookReset;
  ev.flags = kFirstChunk | kLastChunk;
  ev.local_ns = wall_ns();
  ev.recv_tsc = rdtsc();
  publish(ev);
}

void BinanceMdClient::run(const std::atomic<bool>& stop) {
  stop_ = &stop;
  int backoff_s = 1;
  while (!stop.load(std::memory_order_relaxed)) {
    bool had_data = false;
    try {
      session(stop, had_data);
    } catch (const std::exception& e) {
      TLOG_ERROR("md: connection error: {}", e.what());
    }
    publish_reset();
    sync_.reset();
    verifier_.cancel();
    need_snapshot_ = false;
    if (stop.load(std::memory_order_relaxed)) break;

    counters_.reconnects.fetch_add(1, std::memory_order_relaxed);
    if (had_data) backoff_s = 1;
    TLOG_WARN("md: reconnecting in {}s", backoff_s);
    const Nanos until = mono_ns() + backoff_s * kSec;
    while (mono_ns() < until && !stop.load(std::memory_order_relaxed)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    backoff_s = std::min(backoff_s * 2, 30);
  }
}

void BinanceMdClient::session(const std::atomic<bool>& stop, bool& had_data) {
  net::asio::io_context ioc;
  net::ssl::context tls = net::make_client_tls();
  net::WsStream ws(ioc, tls);

  const std::string sym = lower(cfg_.symbol);
  const std::string target = "/stream?streams=" + sym + "@depth@" + std::to_string(cfg_.depth_interval_ms) + "ms/" +
                             sym + "@bookTicker/" + sym + "@trade";
  TLOG_INFO("md: connecting wss://{}:{}{}", cfg_.ws_host, cfg_.ws_port, target);
  net::ws_connect(ws, cfg_.ws_host, cfg_.ws_port, target, std::chrono::seconds(cfg_.idle_timeout_s));
  TLOG_INFO("md: connected");

  net::beast::flat_buffer buf;
  boost::system::error_code read_error;
  auto guard = net::asio::make_work_guard(ioc);  // keep poll() working between reads

  // Each completed frame is handled inside the completion handler, then the
  // next read is started: no extra hop between receive and parse.
  std::function<void()> start_read = [&] {
    ws.async_read(buf, [&](boost::system::error_code ec, std::size_t) {
      const Tsc recv_tsc = rdtsc();
      if (ec) {
        read_error = ec;
        return;
      }
      const auto data = buf.cdata();
      on_frame(std::string_view(static_cast<const char*>(data.data()), data.size()), recv_tsc);
      had_data = true;
      buf.consume(buf.size());
      start_read();
    });
  };
  start_read();

  const Nanos now = mono_ns();
  next_stats_ns_ = now + cfg_.stats_interval_s * kSec;
  next_verify_ns_ = now + cfg_.verify_interval_s * kSec;
  next_snapshot_ns_ = 0;

  while (!stop.load(std::memory_order_relaxed)) {
    if (cfg_.busy_poll) {
      ioc.poll();
    } else {
      ioc.run_one_for(std::chrono::milliseconds(100));
    }
    if (read_error) throw boost::system::system_error(read_error, "md read");

    const Nanos t = mono_ns();
    if (need_snapshot_ && t >= next_snapshot_ns_) fetch_snapshot();
    if (cfg_.verify_book && sync_.synced() && !verifier_.active() && t >= next_verify_ns_) {
      next_verify_ns_ = t + cfg_.verify_interval_s * kSec;
      run_verification();
    }
    if (t >= next_stats_ns_) {
      next_stats_ns_ = t + cfg_.stats_interval_s * kSec;
      log_stats();
    }
  }
  boost::system::error_code ignored;
  net::beast::get_lowest_layer(ws).socket().close(ignored);
}

void BinanceMdClient::on_frame(std::string_view frame, Tsc recv_tsc) {
  counters_.frames.fetch_add(1, std::memory_order_relaxed);
  const Nanos local_ns = wall_ns();
  auto emit = [this](const MdEvent& ev) { publish(ev); };

  switch (parser_.parse_frame(frame, diff_, tob_, trade_)) {
    case StreamKind::Depth: {
      const auto st = sync_.on_diff(diff_, recv_tsc, local_ns, emit);
      if (st == BookSync::Status::NeedSnapshot) {
        need_snapshot_ = true;
        if (sync_.gaps() > counters_.gaps.load(std::memory_order_relaxed)) {
          counters_.gaps.store(sync_.gaps(), std::memory_order_relaxed);
          TLOG_WARN("md: sequence gap at U={} (local id {}), resyncing", diff_.first_id, sync_.last_update_id());
        }
      } else if (st == BookSync::Status::Applied && verifier_.active()) {
        switch (verifier_.on_applied(diff_, sync_.mirror())) {
          case BookVerifier::Result::Match:
            counters_.verify_match.fetch_add(1, std::memory_order_relaxed);
            TLOG_INFO("md: book verified against REST snapshot (top {} levels match)", cfg_.verify_depth);
            break;
          case BookVerifier::Result::Mismatch:
            counters_.verify_mismatch.fetch_add(1, std::memory_order_relaxed);
            TLOG_ERROR("md: BOOK MISMATCH vs REST snapshot: {}; resyncing", verifier_.detail());
            // never keep trading on a book known to be wrong: the engine pulls
            // its quotes on the reset and rebuilds from a fresh snapshot
            sync_.force_resync(recv_tsc, local_ns, emit);
            need_snapshot_ = true;
            break;
          case BookVerifier::Result::Abandoned:
            counters_.verify_abandoned.fetch_add(1, std::memory_order_relaxed);
            TLOG_WARN("md: verification abandoned: {}", verifier_.detail());
            break;
          case BookVerifier::Result::Pending: break;
        }
      }
      break;
    }
    case StreamKind::BookTicker: {
      MdEvent ev{};
      ev.type = MdType::TopOfBook;
      ev.flags = kFirstChunk | kLastChunk;
      ev.first_id = ev.last_id = tob_.update_id;
      ev.local_ns = local_ns;
      ev.recv_tsc = recv_tsc;
      ev.tob = tob_.tob;
      publish(ev);
      break;
    }
    case StreamKind::Trade: {
      MdEvent ev{};
      ev.type = MdType::Trade;
      ev.flags = kFirstChunk | kLastChunk;
      ev.exch_ns = trade_.trade_ns;
      ev.local_ns = local_ns;
      ev.recv_tsc = recv_tsc;
      ev.trade = trade_.tick;
      publish(ev);
      break;
    }
    case StreamKind::Other: break;
    case StreamKind::Error:
      counters_.parse_errors.fetch_add(1, std::memory_order_relaxed);
      TLOG_ERROR("md: parse error: {} (frame {} bytes)", parser_.last_error(), frame.size());
      return;
  }
  const auto ns = static_cast<std::uint64_t>(TscClock::to_ns(rdtsc() - recv_tsc));
  parse_hist_.record(ns);
  parse_window_.record(ns);
}

void BinanceMdClient::fetch_snapshot() {
  const std::string target =
      "/api/v3/depth?symbol=" + cfg_.symbol + "&limit=" + std::to_string(cfg_.snapshot_limit);
  try {
    auto res = net::https_get(cfg_.rest_host, cfg_.rest_port, target, std::chrono::seconds(10));
    if (res.status != 200) {
      TLOG_ERROR("md: snapshot HTTP {}: {}", res.status, res.body.substr(0, 200));
      // 429 / 418 mean we are rate limited or banned: back off hard
      next_snapshot_ns_ = mono_ns() + (res.status == 429 || res.status == 418 ? 60 : 2) * kSec;
      return;
    }
    if (!parser_.parse_snapshot(res.body, snap_)) {
      TLOG_ERROR("md: snapshot parse error: {}", parser_.last_error());
      next_snapshot_ns_ = mono_ns() + 2 * kSec;
      return;
    }
  } catch (const std::exception& e) {
    TLOG_ERROR("md: snapshot fetch failed: {}", e.what());
    next_snapshot_ns_ = mono_ns() + 2 * kSec;
    return;
  }
  counters_.snapshots.fetch_add(1, std::memory_order_relaxed);
  auto emit = [this](const MdEvent& ev) { publish(ev); };
  const auto st = sync_.on_snapshot(snap_, rdtsc(), wall_ns(), emit);
  if (st == BookSync::Status::NeedSnapshot) {
    TLOG_WARN("md: snapshot {} could not be joined to the stream, refetching", snap_.last_update_id);
    next_snapshot_ns_ = mono_ns() + kSec / 2;
    return;
  }
  need_snapshot_ = false;
  TLOG_INFO("md: book synced at update id {} ({} bids, {} asks in snapshot)", sync_.last_update_id(),
            snap_.bids.size(), snap_.asks.size());
}

void BinanceMdClient::run_verification() {
  const std::string target = "/api/v3/depth?symbol=" + cfg_.symbol + "&limit=100";
  try {
    auto res = net::https_get(cfg_.rest_host, cfg_.rest_port, target, std::chrono::seconds(10));
    if (res.status != 200 || !parser_.parse_snapshot(res.body, verify_snap_)) {
      TLOG_WARN("md: verification snapshot unavailable (HTTP {})", res.status);
      return;
    }
  } catch (const std::exception& e) {
    TLOG_WARN("md: verification snapshot failed: {}", e.what());
    return;
  }
  switch (verifier_.begin(verify_snap_, sync_.mirror(), cfg_.verify_depth)) {
    case BookVerifier::Result::Match:
      counters_.verify_match.fetch_add(1, std::memory_order_relaxed);
      TLOG_INFO("md: book verified against REST snapshot (top {} levels match)", cfg_.verify_depth);
      break;
    case BookVerifier::Result::Mismatch:
      counters_.verify_mismatch.fetch_add(1, std::memory_order_relaxed);
      TLOG_ERROR("md: BOOK MISMATCH vs REST snapshot: {}", verifier_.detail());
      break;
    case BookVerifier::Result::Abandoned:
      counters_.verify_abandoned.fetch_add(1, std::memory_order_relaxed);
      TLOG_INFO("md: verification skipped: {}", verifier_.detail());
      break;
    case BookVerifier::Result::Pending: break;
  }
}

void BinanceMdClient::log_stats() {
  TLOG_INFO("md: frames={} gaps={} snapshots={} parse_err={} stalls={} verify ok/bad/skip={}/{}/{} | parse+publish {}",
            counters_.frames.load(), counters_.gaps.load(), counters_.snapshots.load(), counters_.parse_errors.load(),
            counters_.queue_stalls.load(), counters_.verify_match.load(), counters_.verify_mismatch.load(),
            counters_.verify_abandoned.load(), parse_window_.summary());
  parse_window_.reset();
}

}  // namespace trade
