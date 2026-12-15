#include "net/tls_ws.hpp"

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <boost/asio/ssl/host_name_verification.hpp>
#include <boost/beast/http.hpp>
#include <stdexcept>

namespace trade::net {

namespace http = boost::beast::http;

ssl::context make_client_tls() {
  ssl::context ctx(ssl::context::tls_client);
  ctx.set_default_verify_paths();
  ctx.set_verify_mode(ssl::verify_peer);
  return ctx;
}

namespace {

void prepare_tls(ssl::stream<beast::tcp_stream>& s, const std::string& host) {
  if (!SSL_set_tlsext_host_name(s.native_handle(), host.c_str())) {
    throw boost::system::system_error(
        boost::system::error_code(static_cast<int>(::ERR_get_error()), asio::error::get_ssl_category()));
  }
  s.set_verify_callback(ssl::host_name_verification(host));
}

}  // namespace

void ws_connect(WsStream& ws, const std::string& host, const std::string& port, const std::string& target,
                std::chrono::seconds idle_timeout) {
  auto& tls = ws.next_layer();
  auto& tcp_layer = beast::get_lowest_layer(ws);

  tcp::resolver resolver(ws.get_executor());
  auto results = resolver.resolve(host, port);
  tcp_layer.expires_after(std::chrono::seconds(15));
  tcp_layer.connect(results);
  tcp_layer.socket().set_option(tcp::no_delay(true));  // send small orders immediately
  tcp_layer.expires_never();

  prepare_tls(tls, host);
  tls.handshake(ssl::stream_base::client);

  websocket::stream_base::timeout opt{};
  opt.handshake_timeout = std::chrono::seconds(15);
  opt.idle_timeout = idle_timeout;
  opt.keep_alive_pings = false;  // Binance pings us; Beast answers automatically
  ws.set_option(opt);
  ws.set_option(websocket::stream_base::decorator(
      [](websocket::request_type& req) { req.set(http::field::user_agent, "trade-engine/0.1"); }));
  ws.read_message_max(8 << 20);
  ws.handshake(host, target);
}

HttpResult https_get(const std::string& host, const std::string& port, const std::string& target,
                     std::chrono::milliseconds timeout,
                     const std::vector<std::pair<std::string, std::string>>& headers) {
  asio::io_context ioc;
  ssl::context ctx = make_client_tls();
  ssl::stream<beast::tcp_stream> stream(ioc, ctx);
  prepare_tls(stream, host);

  tcp::resolver resolver(ioc);
  auto& tcp_layer = beast::get_lowest_layer(stream);
  tcp_layer.expires_after(timeout);

  // Run the whole exchange asynchronously so the timeout covers every step.
  HttpResult result;
  beast::flat_buffer buffer;
  http::request<http::empty_body> req{http::verb::get, target, 11};
  req.set(http::field::host, host);
  req.set(http::field::user_agent, "trade-engine/0.1");
  for (const auto& [k, v] : headers) req.set(k, v);
  http::response<http::string_body> res;
  boost::system::error_code failure;

  auto fail = [&](boost::system::error_code ec) {
    if (!failure) failure = ec;
  };
  resolver.async_resolve(host, port, [&](boost::system::error_code ec, tcp::resolver::results_type r) {
    if (ec) return fail(ec);
    tcp_layer.async_connect(r, [&](boost::system::error_code ec2, const tcp::endpoint&) {
      if (ec2) return fail(ec2);
      stream.async_handshake(ssl::stream_base::client, [&](boost::system::error_code ec3) {
        if (ec3) return fail(ec3);
        http::async_write(stream, req, [&](boost::system::error_code ec4, std::size_t) {
          if (ec4) return fail(ec4);
          http::async_read(stream, buffer, res, [&](boost::system::error_code ec5, std::size_t) {
            if (ec5) return fail(ec5);
            result.status = static_cast<int>(res.result_int());
            result.body = std::move(res.body());
          });
        });
      });
    });
  });
  ioc.run();
  if (failure) throw boost::system::system_error(failure, "https_get " + host + target);
  return result;
}

}  // namespace trade::net
