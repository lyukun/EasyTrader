#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <stdexcept>

#include "trading/adapters/binance/config.h"
#include "trading/adapters/binance/transport.h"
#include "trading/adapters/binance/protocol.h"
#include "trading/model/events.h"
#include "trading/model/instrument.h"

namespace trading::binance {

class ApiError : public std::runtime_error {
 public:
  ApiError(unsigned status, int code, std::string message, bool ambiguous)
      : std::runtime_error(std::move(message)), status(status), code(code), ambiguous(ambiguous) {}
  unsigned status;
  int code;
  bool ambiguous;
};

class HttpClient {
 public:
  HttpClient(Config config, std::shared_ptr<Transport> transport);
  protocol::NewOrderResponse submitOrder(const protocol::NewOrderRequest& request);
  protocol::CancelOrderResponse cancelOrder(const protocol::CancelOrderRequest& request);
  protocol::OrderStatusResponse queryOrder(const protocol::OrderQueryRequest& request);
  protocol::OpenOrdersResponse openOrders(const protocol::OpenOrdersRequest& request);
  protocol::AccountTradesResponse accountTrades(const protocol::AccountTradesRequest& request);
  void synchronizeClock();
  std::int64_t timestampMs() const;
  std::vector<Instrument> instruments();
  AccountState account();
  OrderBookDepth depth(const Symbol& symbol);
  std::string userSubscription() const;
  void cancel();
  const Config& config() const { return config_; }
  const std::shared_ptr<Transport>& transport() const { return transport_; }

 private:
  std::string call(const std::string& method, const std::string& path,
                   Parameters parameters = {}, bool signed_request = false,
                   unsigned weight = 1, std::int64_t* sent_ms = nullptr);
  Config config_;
  std::shared_ptr<Transport> transport_;
  std::atomic<std::int64_t> clock_offset_ms_{0};
  std::mutex rate_mutex_;
  std::condition_variable rate_condition_;
  bool stopped_{false};
  std::chrono::steady_clock::time_point next_request_{};
};

// Wire conversion functions are shared by REST and websocket adapters.
std::uint64_t millisecondsToNs(std::int64_t value);
AccountBalance balance(const Currency& currency, const std::string& free,
                       const std::string& locked);

}  // namespace trading::binance
