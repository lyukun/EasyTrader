#include "trading/adapters/binance/http_client.h"

#include <algorithm>
#include <limits>
#include <type_traits>
#include <unordered_set>

namespace trading::binance {

std::uint64_t millisecondsToNs(std::int64_t value) {
  if (value < 0 || static_cast<std::uint64_t>(value) >
                       std::numeric_limits<std::uint64_t>::max() / 1'000'000) {
    throw std::invalid_argument("invalid Binance timestamp");
  }
  return static_cast<std::uint64_t>(value) * 1'000'000;
}

AccountBalance balance(const Currency& currency, const std::string& free,
                       const std::string& locked) {
  const auto available = Money::fromString(free, currency);
  const auto reserved = Money::fromString(locked, currency);
  AccountBalance result{available.checkedAdd(reserved), available, reserved};
  if (!result.isValid()) { throw std::invalid_argument("invalid Binance balance"); }
  return result;
}

HttpClient::HttpClient(Config config, std::shared_ptr<Transport> transport)
    : config_(std::move(config)), transport_(std::move(transport)) {
  config_.validate();
  if (!transport_) { throw std::invalid_argument("Binance transport is required"); }
}

std::int64_t HttpClient::timestampMs() const {
  return static_cast<std::int64_t>(nowNs() / 1'000'000) + clock_offset_ms_.load();
}

std::string HttpClient::call(const std::string& method, const std::string& path,
                               Parameters parameters, bool signed_request, unsigned weight,
                               std::int64_t* sent_ms) {
  // Reserve evenly spaced request slots according to endpoint weight. Errors with Retry-After
  // postpone all subsequent calls. Mutating requests are deliberately never retried here.
  std::chrono::steady_clock::time_point slot;
  {
    const std::lock_guard lock(rate_mutex_);
    slot = std::max(next_request_, std::chrono::steady_clock::now());
    next_request_ = slot + std::chrono::milliseconds(
        (60'000ULL * weight + config_.request_weight_per_minute - 1) /
        config_.request_weight_per_minute);
  }
  {
    std::unique_lock lock(rate_mutex_);
    rate_condition_.wait_until(lock, slot, [&] { return stopped_; });
    if (stopped_) { throw ApiError(0, 0, "Binance request canceled before sending", false); }
  }
  if (signed_request) {
    config_.validate(true);
    const auto fields = protocol::toParameters(protocol::SignedRequestFields{config_.recv_window_ms, timestampMs()});
    parameters.insert(parameters.end(), fields.begin(), fields.end());
  }
  auto query = encodeQuery(parameters);
  if (signed_request) { query += "&signature=" + hmacSha256(config_.api_secret, query); }
  const auto url = config_.httpUrl() + path + (query.empty() ? "" : "?" + query);
  HttpResponse response;
  if (sent_ms) { *sent_ms = static_cast<std::int64_t>(nowNs() / 1'000'000); }
  try {
    response = transport_->request(method, url, signed_request ? config_.api_key : "",
                                    config_.request_timeout);
  } catch (const std::exception&) {
    // Do not propagate transport exception text: it can contain a signed URL.
    throw ApiError(0, 0, "Binance HTTPS request failed", method != "GET");
  }
  if (response.status == 429 || response.status == 418) {
    const std::lock_guard lock(rate_mutex_);
    next_request_ = std::max(next_request_, std::chrono::steady_clock::now() +
                             std::max(response.retry_after, std::chrono::seconds(60)));
  }
  std::optional<protocol::ErrorResponse> error;
  try { error = protocol::parseErrorResponse(response.body); }
  catch (const std::exception&) {
    throw ApiError(response.status, 0, "Binance returned an invalid JSON response", method != "GET");
  }
  if (response.status < 200 || response.status >= 300 || (error && error->code < 0)) {
    const auto code = error ? error->code : 0;
    // Venue messages can echo request parameters, so errors expose status and code only.
    throw ApiError(response.status, code,
        "Binance API error: status=" + std::to_string(response.status) + " code=" + std::to_string(code),
        method != "GET" && (response.status >= 500 || code == -1006 || code == -1007));
  }
  return response.body;
}

void HttpClient::synchronizeClock() {
  std::int64_t before = 0;
  const auto server = protocol::parseServerTimeResponse(
      call("GET", "/api/v3/time", {}, false, 1, &before)).server_time_ms;
  const auto after = static_cast<std::int64_t>(nowNs() / 1'000'000);
  clock_offset_ms_.store(server - (before + (after - before) / 2));
}

void HttpClient::cancel() {
  const std::lock_guard lock(rate_mutex_);
  stopped_ = true;
  rate_condition_.notify_all();
}

std::vector<Instrument> HttpClient::instruments() {
  const auto response = protocol::parseExchangeInfoResponse(call("GET", "/api/v3/exchangeInfo",
      protocol::toParameters(protocol::ExchangeInfoRequest{config_.symbols}), false, 20));
  std::vector<Instrument> result;
  std::unordered_set<Symbol> found;
  for (const auto& symbol : response.symbols) {
    if (symbol.status != "TRADING" || !symbol.spot_trading_allowed) {
      throw std::runtime_error("Binance symbol is not available for spot trading: " + symbol.symbol);
    }
    Price tick;
    Quantity lot, minimum, maximum, market_lot, market_min, market_max;
    Decimal min_notional, max_notional;
    for (const auto& filter : symbol.filters) {
      std::visit([&](const auto& rule) {
        using T = std::decay_t<decltype(rule)>;
        if constexpr (std::is_same_v<T, protocol::PriceFilter>) {
          tick = Price::fromString(rule.tick_size);
        } else if constexpr (std::is_same_v<T, protocol::LotSizeFilter>) {
          lot = Quantity::fromString(rule.step_size);
          minimum = Quantity::fromString(rule.min_quantity);
          maximum = Quantity::fromString(rule.max_quantity);
        } else if constexpr (std::is_same_v<T, protocol::MarketLotSizeFilter>) {
          market_lot = Quantity::fromString(rule.step_size);
          market_min = Quantity::fromString(rule.min_quantity);
          market_max = Quantity::fromString(rule.max_quantity);
        } else if constexpr (std::is_same_v<T, protocol::MinNotionalFilter>) {
          min_notional = Decimal::fromString(rule.min_notional);
        } else if constexpr (std::is_same_v<T, protocol::NotionalFilter>) {
          min_notional = Decimal::fromString(rule.min_notional);
          max_notional = Decimal::fromString(rule.max_notional);
        }
      }, filter);
    }
    if (tick.raw() <= 0 || lot.isZero() || maximum.isZero()) {
      throw std::runtime_error("unsupported Binance instrument filters: " + symbol.symbol);
    }
    auto instrument = Instrument{{symbol.symbol, "BINANCE"}, symbol.base_asset, symbol.quote_asset,
                                  tick.precision(), lot.precision(), tick, lot, minimum, maximum};
    instrument.min_notional = min_notional;
    instrument.max_notional = max_notional;
    instrument.market_lot_size = market_lot;
    instrument.market_min_quantity = market_min;
    instrument.market_max_quantity = market_max;
    result.push_back(std::move(instrument));
    found.insert(symbol.symbol);
  }
  for (const auto& symbol : config_.symbols) {
    if (!found.contains(symbol)) { throw std::runtime_error("Binance symbol not found: " + symbol); }
  }
  return result;
}

AccountState HttpClient::account() {
  const auto response = protocol::parseAccountResponse(call("GET", "/api/v3/account", {}, true, 20));
  if (!response.can_trade) { throw std::runtime_error("Binance account cannot trade"); }
  AccountState result{config_.account_id, {}, true, millisecondsToNs(response.update_time_ms)};
  for (const auto& item : response.balances) {
    result.balances.emplace(item.asset, balance(item.asset, item.free, item.locked));
  }
  return result;
}

OrderBookDepth HttpClient::depth(const Symbol& symbol) {
  const auto limit = config_.depth_limit;
  const unsigned weight = limit <= 100 ? 5 : limit <= 500 ? 25 : limit <= 1000 ? 50 : 250;
  const auto snapshot = protocol::parseDepthSnapshot(call("GET", "/api/v3/depth",
      protocol::toParameters(protocol::DepthRequest{symbol, limit}), false, weight));
  const auto now = nowNs();
  OrderBookDepth result{{symbol, "BINANCE"}, {}, {}, snapshot.last_update_id, now, now};
  const auto side = [&](const auto& levels, OrderSide direction, auto& orders) {
    for (const auto& level : levels) {
      orders.push_back(BookOrder{direction, Price::fromString(level.price), Quantity::fromString(level.quantity), 0});
    }
  };
  side(snapshot.bids, OrderSide::Buy, result.bids);
  side(snapshot.asks, OrderSide::Sell, result.asks);
  return result;
}

protocol::NewOrderResponse HttpClient::submitOrder(const protocol::NewOrderRequest& request) {
  return protocol::parseNewOrderResponse(call("POST", "/api/v3/order", protocol::toParameters(request), true));
}
protocol::CancelOrderResponse HttpClient::cancelOrder(const protocol::CancelOrderRequest& request) {
  return protocol::parseCancelOrderResponse(call("DELETE", "/api/v3/order", protocol::toParameters(request), true));
}
protocol::OrderStatusResponse HttpClient::queryOrder(const protocol::OrderQueryRequest& request) {
  return protocol::parseOrderStatusResponse(call("GET", "/api/v3/order", protocol::toParameters(request), true, 4));
}
protocol::OpenOrdersResponse HttpClient::openOrders(const protocol::OpenOrdersRequest& request) {
  return protocol::parseOpenOrdersResponse(call("GET", "/api/v3/openOrders", protocol::toParameters(request), true, 6));
}
protocol::AccountTradesResponse HttpClient::accountTrades(const protocol::AccountTradesRequest& request) {
  return protocol::parseAccountTradesResponse(call("GET", "/api/v3/myTrades", protocol::toParameters(request), true, 20));
}

std::string HttpClient::userSubscription() const {
  config_.validate(true);
  protocol::UserSubscriptionRequest request{"easytrader-user-data", config_.api_key,
      config_.recv_window_ms, timestampMs()};
  request.signature = hmacSha256(config_.api_secret, protocol::signaturePayload(request));
  return protocol::toJson(request);
}
}  // namespace trading::binance
