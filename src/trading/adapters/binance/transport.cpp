#include "trading/adapters/binance/transport.h"

#include <boost/asio/ssl/host_name_verification.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <openssl/hmac.h>

#include <array>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace trading::binance {
namespace {
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ws = beast::websocket;
using Tcp = asio::ip::tcp;

struct Url {
  std::string host;
  std::string port;
  std::string target;
  std::string authority;
};

template <typename Start, typename Cancel>
void runTimed(asio::io_context& io, std::chrono::milliseconds timeout,
               Start start, Cancel cancel) {
  io.restart();
  struct State { boost::system::error_code failure; bool expired{false}; bool completed{false}; };
  auto state = std::make_shared<State>();
  auto timer = std::make_shared<asio::steady_timer>(io);
  timer->expires_after(timeout);
  timer->async_wait([state, cancel, &io](boost::system::error_code error) {
    if (!error && !state->completed) { state->expired = true; cancel(); io.stop(); }
  });
  start([state, timer, &io](boost::system::error_code error, auto&&...) {
    state->failure = error;
    state->completed = true;
    timer->cancel();
    // A websocket can retain its own idle timer after handshake completion.
    // Finish this operation immediately instead of waiting for unrelated timers.
    io.stop();
  });
  io.run();
  if (state->expired) { throw std::runtime_error("Binance transport operation timed out"); }
  if (state->failure) { throw boost::system::system_error(state->failure); }
}

Url parseUrl(const std::string& value, const std::string& scheme) {
  if (!value.starts_with(scheme + "://")) {
    throw std::invalid_argument("Binance transport requires TLS URLs");
  }
  const auto start = scheme.size() + 3;
  const auto slash = value.find('/', start);
  const auto authority = value.substr(start, slash - start);
  const auto colon = authority.find(':');
  Url url{authority.substr(0, colon),
          colon == std::string::npos ? "443" : authority.substr(colon + 1),
          slash == std::string::npos ? "/" : value.substr(slash), authority};
  if (url.host.empty() || url.port.empty() || authority.find('@') != std::string::npos) {
    throw std::invalid_argument("invalid Binance endpoint");
  }
  return url;
}

template <typename Stream>
void connectTls(Stream& stream, asio::io_context& io, const Url& url,
                std::chrono::milliseconds timeout) {
  Tcp::resolver resolver(io);
  if (!SSL_set_tlsext_host_name(stream.native_handle(), url.host.c_str())) {
    throw std::runtime_error("TLS server-name setup failed");
  }
  stream.set_verify_mode(asio::ssl::verify_peer);
  stream.set_verify_callback(asio::ssl::host_name_verification(url.host));
  const auto cancel = [&] {
    resolver.cancel();
    boost::system::error_code ignored;
    beast::get_lowest_layer(stream).socket().close(ignored);
  };
  Tcp::resolver::results_type addresses;
  runTimed(io, timeout, [&](auto completed) {
    resolver.async_resolve(url.host, url.port,
        [&, completed](boost::system::error_code error, Tcp::resolver::results_type result) {
          addresses = std::move(result); completed(error);
        });
  }, cancel);
  runTimed(io, timeout, [&](auto completed) {
    beast::get_lowest_layer(stream).async_connect(addresses, completed);
  }, cancel);
  runTimed(io, timeout, [&](auto completed) {
    stream.async_handshake(asio::ssl::stream_base::client, completed);
  }, cancel);
}

class TlsTransport final : public Transport {
 public:
  HttpResponse request(const std::string& method, const std::string& value,
                       const std::string& api_key,
                       std::chrono::milliseconds timeout) override {
    const auto url = parseUrl(value, "https");
    asio::io_context io;
    asio::ssl::context tls(asio::ssl::context::tls_client);
    tls.set_default_verify_paths();
    beast::ssl_stream<beast::tcp_stream> stream(io, tls);
    connectTls(stream, io, url, timeout);
    http::request<http::empty_body> request(http::string_to_verb(method), url.target, 11);
    request.set(http::field::host, url.authority);
    request.set(http::field::user_agent, "EasyTrader-Binance/1");
    if (!api_key.empty()) {
      request.set("X-MBX-APIKEY", api_key);
    }
    const auto cancel = [&] {
      boost::system::error_code ignored;
      beast::get_lowest_layer(stream).socket().close(ignored);
    };
    runTimed(io, timeout, [&](auto completed) { http::async_write(stream, request, completed); }, cancel);
    beast::flat_buffer buffer;
    http::response_parser<http::string_body> parser;
    parser.body_limit(16 * 1024 * 1024);
    runTimed(io, timeout, [&](auto completed) { http::async_read(stream, buffer, parser, completed); }, cancel);
    auto response = parser.release();
    std::chrono::seconds retry{0};
    if (const auto it = response.find(http::field::retry_after); it != response.end()) {
      try { retry = std::chrono::seconds(std::stoul(std::string(it->value()))); }
      catch (const std::exception&) { retry = std::chrono::seconds(60); }
    }
    boost::system::error_code ignored;
    // A one-request connection does not wait for the peer's TLS close_notify. The response
    // body is already complete; closing here prevents shutdown from blocking recovery/stop.
    beast::get_lowest_layer(stream).socket().close(ignored);
    return {response.result_int(), std::move(response.body()), retry};
  }

  void stream(const std::string& value, const std::string& initial_message,
              const std::atomic<bool>& running,
              const std::function<void()>& opened,
              const std::function<void(const std::string&)>& received,
              std::chrono::milliseconds timeout) override {
    const auto url = parseUrl(value, "wss");
    asio::io_context io;
    asio::ssl::context tls(asio::ssl::context::tls_client);
    tls.set_default_verify_paths();
    ws::stream<beast::ssl_stream<beast::tcp_stream>> socket(io, tls);
    connectTls(socket.next_layer(), io, url, timeout);
    beast::get_lowest_layer(socket).expires_never();
    auto options = ws::stream_base::timeout::suggested(beast::role_type::client);
    options.handshake_timeout = timeout;
    options.idle_timeout = std::chrono::seconds(60);
    options.keep_alive_pings = true;
    socket.set_option(options);
    socket.read_message_max(16 * 1024 * 1024);
    const auto cancel_setup = [&] {
      boost::system::error_code ignored;
      beast::get_lowest_layer(socket).socket().close(ignored);
    };
    runTimed(io, timeout, [&](auto completed) {
      socket.async_handshake(url.authority, url.target, completed);
    }, cancel_setup);
    socket.text(true);
    if (!initial_message.empty()) {
      runTimed(io, timeout, [&](auto completed) {
        socket.async_write(asio::buffer(initial_message), completed);
      }, cancel_setup);
    }
    opened();
    beast::flat_buffer buffer;
    boost::system::error_code failure;
    asio::steady_timer timer(io);
    const auto subscribed_at = std::chrono::steady_clock::now();
    bool received_any = false;
    std::function<void()> read;
    std::function<void()> check;
    const auto close = [&] {
      boost::system::error_code ignored;
      beast::get_lowest_layer(socket).socket().cancel(ignored);
      beast::get_lowest_layer(socket).socket().close(ignored);
      timer.cancel();
      io.stop();
    };
    read = [&] {
      socket.async_read(buffer, [&](boost::system::error_code error, std::size_t) {
        if (error) { failure = error; close(); return; }
        received_any = true;
        received(beast::buffers_to_string(buffer.data()));
        buffer.consume(buffer.size());
        if (running.load()) { read(); } else { close(); }
      });
    };
    check = [&] {
      timer.expires_after(std::chrono::milliseconds(100));
      timer.async_wait([&](boost::system::error_code error) {
        if (error) { return; }
        if (!initial_message.empty() && !received_any &&
            std::chrono::steady_clock::now() - subscribed_at >= timeout) {
          failure = asio::error::timed_out;
          close();
          return;
        }
        if (!running.load()) { close(); } else { check(); }
      });
    };
    read();
    check();
    io.restart();
    io.run();
    if (running.load() && failure) {
      throw std::runtime_error("Binance websocket disconnected: " + failure.message());
    }
  }
};

std::string escape(const std::string& value) {
  constexpr char hex[] = "0123456789ABCDEF";
  std::string result;
  for (const unsigned char ch : value) {
    if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
        (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
      result.push_back(static_cast<char>(ch));
    } else {
      result += '%'; result += hex[ch >> 4]; result += hex[ch & 15];
    }
  }
  return result;
}
}  // namespace

std::shared_ptr<Transport> makeTlsTransport() { return std::make_shared<TlsTransport>(); }

std::string encodeQuery(const Parameters& parameters) {
  std::string result;
  for (const auto& [key, value] : parameters) {
    if (!result.empty()) { result += '&'; }
    result += escape(key) + '=' + escape(value);
  }
  return result;
}

std::string hmacSha256(const std::string& secret, const std::string& payload) {
  if (secret.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    throw std::invalid_argument("API secret is too long");
  }
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned length = 0;
  if (!HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
            reinterpret_cast<const unsigned char*>(payload.data()), payload.size(),
            digest.data(), &length)) {
    throw std::runtime_error("HMAC signing failed");
  }
  constexpr char hex[] = "0123456789abcdef";
  std::string result;
  for (unsigned i = 0; i < length; ++i) {
    result += hex[digest[i] >> 4]; result += hex[digest[i] & 15];
  }
  return result;
}

std::uint64_t nowNs() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
}
}  // namespace trading::binance
