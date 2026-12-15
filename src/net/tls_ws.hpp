#pragma once
// TLS WebSocket and HTTPS helpers on Boost.Beast / Boost.Asio / OpenSSL.

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <chrono>
#include <string>
#include <utility>
#include <vector>

namespace trade::net {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace ssl = boost::asio::ssl;
namespace websocket = boost::beast::websocket;
using tcp = boost::asio::ip::tcp;

using WsStream = websocket::stream<ssl::stream<beast::tcp_stream>>;

// TLS client context that verifies servers against the system CA store.
ssl::context make_client_tls();

// Resolves, connects (TCP_NODELAY), does the TLS handshake with SNI and
// hostname verification, then the WebSocket upgrade. Synchronous; throws
// boost::system::system_error on failure. `idle_timeout` applies to later
// async reads: no data (including pings) for that long fails the read.
void ws_connect(WsStream& ws, const std::string& host, const std::string& port, const std::string& target,
                std::chrono::seconds idle_timeout);

struct HttpResult {
  int status{0};
  std::string body;
};

// Synchronous HTTPS GET with a total timeout. Throws on network/TLS errors.
HttpResult https_get(const std::string& host, const std::string& port, const std::string& target,
                     std::chrono::milliseconds timeout,
                     const std::vector<std::pair<std::string, std::string>>& headers = {});

}  // namespace trade::net
