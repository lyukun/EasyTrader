#include "trading/adapters/binance/protocol.h"

#include <folly/json.h>

#include <charconv>
#include <limits>
#include <stdexcept>
#include <type_traits>

namespace trading::binance::protocol {
namespace {
using Json = folly::dynamic;

template <typename Decode>
auto read(std::string_view text, const char* model, Decode decode) {
  try { return decode(folly::parseJson(std::string(text))); }
  catch (const std::exception&) {
    // JSON can include credentials. Protocol errors never echo payloads or values.
    throw std::invalid_argument(std::string("invalid Binance ") + model + " JSON");
  }
}

std::int64_t integer(const Json& value) {
  if (value.isInt()) { return value.asInt(); }
  const auto& text = value.asString();
  std::int64_t result = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), result);
  if (error != std::errc{} || end != text.data() + text.size()) {
    throw std::invalid_argument("invalid protocol integer");
  }
  return result;
}
std::int64_t nonnegative(const Json& value) {
  const auto result = integer(value);
  if (result < 0) { throw std::invalid_argument("negative protocol ID or timestamp"); }
  return result;
}
unsigned unsignedValue(const Json& value) {
  const auto result = nonnegative(value);
  if (static_cast<std::uint64_t>(result) > std::numeric_limits<unsigned>::max()) {
    throw std::invalid_argument("protocol integer is too large");
  }
  return static_cast<unsigned>(result);
}
std::int64_t signedId(std::uint64_t value) {
  if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    throw std::invalid_argument("protocol ID exceeds JSON integer range");
  }
  return static_cast<std::int64_t>(value);
}
bool boolean(const Json& value) {
  if (!value.isBool()) { throw std::invalid_argument("invalid protocol boolean"); }
  return value.asBool();
}
std::optional<std::int64_t> optionalTime(const Json& object, const char* key) {
  if (!object.count(key) || object[key].isNull()) { return std::nullopt; }
  return nonnegative(object[key]);
}
std::string requestId(const Json& value) {
  return value.isString() ? value.asString() : std::to_string(integer(value));
}
std::vector<PriceLevel> levels(const Json& value) {
  if (!value.isArray()) { throw std::invalid_argument("levels must be an array"); }
  std::vector<PriceLevel> result;
  for (const auto& level : value) {
    if (!level.isArray() || level.size() < 2) { throw std::invalid_argument("invalid depth level"); }
    result.push_back({level[0].asString(), level[1].asString()});
  }
  return result;
}
Json levelsJson(const std::vector<PriceLevel>& values) {
  Json result = Json::array;
  for (const auto& level : values) { result.push_back(Json::array(level.price, level.quantity)); }
  return result;
}
std::vector<Balance> balances(const Json& value, bool user_event) {
  if (!value.isArray()) { throw std::invalid_argument("balances must be an array"); }
  std::vector<Balance> result;
  for (const auto& item : value) {
    result.push_back({item[user_event ? "a" : "asset"].asString(),
        item[user_event ? "f" : "free"].asString(), item[user_event ? "l" : "locked"].asString()});
  }
  return result;
}
Json balancesJson(const std::vector<Balance>& values, bool user_event) {
  Json result = Json::array;
  for (const auto& item : values) {
    result.push_back(Json::object(user_event ? "a" : "asset", item.asset)
        (user_event ? "f" : "free", item.free)(user_event ? "l" : "locked", item.locked));
  }
  return result;
}
ErrorResponse errorResponse(const Json& value) {
  const auto code = integer(value["code"]);
  if (code < std::numeric_limits<int>::min() || code > std::numeric_limits<int>::max()) {
    throw std::invalid_argument("invalid API error code");
  }
  return {static_cast<int>(code), value.count("msg") ? value["msg"].asString() : ""};
}
OrderStatusResponse orderStatus(const Json& value) {
  return {nonnegative(value["orderId"]), value["clientOrderId"].asString(), value["symbol"].asString(),
      value["side"].asString(), value["type"].asString(), value["timeInForce"].asString(),
      value["price"].asString(), value["origQty"].asString(), value["executedQty"].asString(),
      value["status"].asString(), nonnegative(value["time"]), nonnegative(value["updateTime"])};
}
Json orderJson(const OrderStatusResponse& value) {
  return Json::object("orderId", value.order_id)("clientOrderId", value.client_order_id)
      ("symbol", value.symbol)("side", value.side)("type", value.order_type)
      ("timeInForce", value.time_in_force)("price", value.price)("origQty", value.original_quantity)
      ("executedQty", value.executed_quantity)("status", value.status)
      ("time", value.creation_time_ms)("updateTime", value.update_time_ms);
}
const char* sideString(Side side) {
  switch (side) { case Side::Buy: return "BUY"; case Side::Sell: return "SELL"; }
  throw std::invalid_argument("invalid order side");
}
const char* typeString(OrderType type) {
  switch (type) { case OrderType::Limit: return "LIMIT"; case OrderType::Market: return "MARKET"; }
  throw std::invalid_argument("invalid order type");
}
const char* tifString(TimeInForce force) {
  switch (force) {
    case TimeInForce::Gtc: return "GTC";
    case TimeInForce::Ioc: return "IOC";
    case TimeInForce::Fok: return "FOK";
  }
  throw std::invalid_argument("invalid time in force");
}
SymbolFilter symbolFilter(const Json& value) {
  const auto type = value["filterType"].asString();
  if (type == "PRICE_FILTER") { return PriceFilter{value["tickSize"].asString()}; }
  if (type == "LOT_SIZE") {
    return LotSizeFilter{value["minQty"].asString(), value["maxQty"].asString(), value["stepSize"].asString()};
  }
  if (type == "MARKET_LOT_SIZE") {
    return MarketLotSizeFilter{value["minQty"].asString(), value["maxQty"].asString(), value["stepSize"].asString()};
  }
  if (type == "MIN_NOTIONAL") { return MinNotionalFilter{value["minNotional"].asString()}; }
  if (type == "NOTIONAL") {
    return NotionalFilter{value["minNotional"].asString(), value["maxNotional"].asString()};
  }
  return UnknownFilter{type};
}
Json filterJson(const SymbolFilter& filter) {
  return std::visit([](const auto& value) -> Json {
    using T = std::decay_t<decltype(value)>;
    if constexpr (std::is_same_v<T, PriceFilter>) {
      return Json::object("filterType", "PRICE_FILTER")("tickSize", value.tick_size);
    } else if constexpr (std::is_same_v<T, LotSizeFilter> || std::is_same_v<T, MarketLotSizeFilter>) {
      return Json::object("filterType", std::is_same_v<T, LotSizeFilter> ? "LOT_SIZE" : "MARKET_LOT_SIZE")
          ("minQty", value.min_quantity)("maxQty", value.max_quantity)("stepSize", value.step_size);
    } else if constexpr (std::is_same_v<T, MinNotionalFilter>) {
      return Json::object("filterType", "MIN_NOTIONAL")("minNotional", value.min_notional);
    } else if constexpr (std::is_same_v<T, NotionalFilter>) {
      return Json::object("filterType", "NOTIONAL")("minNotional", value.min_notional)("maxNotional", value.max_notional);
    } else { return Json::object("filterType", value.filter_type); }
  }, filter);
}
}  // namespace

Parameters toParameters(const ExchangeInfoRequest& value) {
  Json symbols = Json::array;
  for (const auto& symbol : value.symbols) { symbols.push_back(symbol); }
  return {{"symbols", folly::toJson(symbols)}};
}
Parameters toParameters(const DepthRequest& value) {
  return {{"symbol", value.symbol}, {"limit", std::to_string(value.limit)}};
}
Parameters toParameters(const NewOrderRequest& value) {
  Parameters result{{"symbol", value.symbol}, {"side", sideString(value.side)},
      {"type", typeString(value.order_type)}, {"quantity", value.quantity},
      {"newClientOrderId", value.client_order_id}, {"newOrderRespType", "RESULT"}};
  if (value.order_type == OrderType::Limit) {
    if (!value.price || !value.time_in_force) { throw std::invalid_argument("limit order needs price and time in force"); }
    result.emplace_back("timeInForce", tifString(*value.time_in_force));
    result.emplace_back("price", *value.price);
  } else if (value.price || value.time_in_force) {
    throw std::invalid_argument("market order cannot carry limit parameters");
  }
  return result;
}
Parameters toParameters(const OrderQueryRequest& value) {
  return {{"symbol", value.symbol}, {"origClientOrderId", value.client_order_id}};
}
Parameters toParameters(const CancelOrderRequest& value) {
  return {{"symbol", value.symbol}, {"origClientOrderId", value.client_order_id}};
}
Parameters toParameters(const OpenOrdersRequest& value) { return {{"symbol", value.symbol}}; }
Parameters toParameters(const AccountTradesRequest& value) {
  Parameters result{{"symbol", value.symbol}, {"orderId", std::to_string(value.order_id)},
                    {"limit", std::to_string(value.limit)}};
  if (value.from_id) { result.emplace_back("fromId", std::to_string(*value.from_id)); }
  return result;
}
Parameters toParameters(const SignedRequestFields& value) {
  return {{"recvWindow", std::to_string(value.recv_window_ms)}, {"timestamp", std::to_string(value.timestamp_ms)}};
}
std::string signaturePayload(const UserSubscriptionRequest& value) {
  // WS signatures use sorted, unescaped parameter values; REST uses encoded query text.
  return "apiKey=" + value.api_key + "&recvWindow=" + std::to_string(value.recv_window_ms) +
         "&timestamp=" + std::to_string(value.timestamp_ms);
}
std::string toJson(const UserSubscriptionRequest& value) {
  return folly::toJson(Json::object("id", value.request_id)("method", "userDataStream.subscribe.signature")
      ("params", Json::object("apiKey", value.api_key)("recvWindow", value.recv_window_ms)
          ("timestamp", value.timestamp_ms)("signature", value.signature)));
}
UserSubscriptionRequest parseUserSubscriptionRequest(std::string_view json) {
  return read(json, "user subscription request", [](const Json& value) {
    if (value["method"].asString() != "userDataStream.subscribe.signature") {
      throw std::invalid_argument("unexpected subscription method");
    }
    const auto& params = value["params"];
    return UserSubscriptionRequest{requestId(value["id"]), params["apiKey"].asString(),
        unsignedValue(params["recvWindow"]), nonnegative(params["timestamp"]), params["signature"].asString()};
  });
}

std::optional<ErrorResponse> parseErrorResponse(std::string_view json) {
  return read(json, "response", [](const Json& value) -> std::optional<ErrorResponse> {
    if (value.isObject() && value.count("code")) { return errorResponse(value); }
    return std::nullopt;
  });
}
ServerTimeResponse parseServerTimeResponse(std::string_view json) {
  return read(json, "server time", [](const Json& value) { return ServerTimeResponse{nonnegative(value["serverTime"])}; });
}
DepthSnapshot parseDepthSnapshot(std::string_view json) {
  return read(json, "depth snapshot", [](const Json& value) {
    return DepthSnapshot{static_cast<std::uint64_t>(nonnegative(value["lastUpdateId"])),
                          levels(value["bids"]), levels(value["asks"])};
  });
}
ExchangeInfoResponse parseExchangeInfoResponse(std::string_view json) {
  return read(json, "exchange info", [](const Json& value) {
    ExchangeInfoResponse result;
    if (!value["symbols"].isArray()) { throw std::invalid_argument("symbols must be an array"); }
    for (const auto& item : value["symbols"]) {
      SymbolInfo symbol{item["symbol"].asString(), item["baseAsset"].asString(), item["quoteAsset"].asString(),
          item["status"].asString(), boolean(item["isSpotTradingAllowed"]), {}};
      if (!item["filters"].isArray()) { throw std::invalid_argument("filters must be an array"); }
      for (const auto& filter : item["filters"]) { symbol.filters.push_back(symbolFilter(filter)); }
      result.symbols.push_back(std::move(symbol));
    }
    return result;
  });
}
AccountResponse parseAccountResponse(std::string_view json) {
  return read(json, "account", [](const Json& value) {
    return AccountResponse{boolean(value["canTrade"]), nonnegative(value["updateTime"]), balances(value["balances"], false)};
  });
}
NewOrderResponse parseNewOrderResponse(std::string_view json) {
  return read(json, "new order", [](const Json& value) {
    return NewOrderResponse{nonnegative(value["orderId"]), nonnegative(value["transactTime"])};
  });
}
CancelOrderResponse parseCancelOrderResponse(std::string_view json) {
  return read(json, "cancel order", [](const Json& value) {
    return CancelOrderResponse{nonnegative(value["orderId"]), value["status"].asString()};
  });
}
OrderStatusResponse parseOrderStatusResponse(std::string_view json) {
  return read(json, "order status", [](const Json& value) { return orderStatus(value); });
}
OpenOrdersResponse parseOpenOrdersResponse(std::string_view json) {
  return read(json, "open orders", [](const Json& value) {
    if (!value.isArray()) { throw std::invalid_argument("orders must be an array"); }
    OpenOrdersResponse result;
    for (const auto& item : value) { result.push_back(orderStatus(item)); }
    return result;
  });
}
AccountTradesResponse parseAccountTradesResponse(std::string_view json) {
  return read(json, "account trades", [](const Json& value) {
    if (!value.isArray()) { throw std::invalid_argument("trades must be an array"); }
    AccountTradesResponse result;
    for (const auto& item : value) {
      result.push_back({nonnegative(item["id"]), item["qty"].asString(), item["price"].asString(),
          item["commission"].asString(), item["commissionAsset"].asString(), nonnegative(item["time"])});
    }
    return result;
  });
}

std::string toJson(const ErrorResponse& value) { return folly::toJson(Json::object("code", value.code)("msg", value.message)); }
std::string toJson(const ServerTimeResponse& value) { return folly::toJson(Json::object("serverTime", value.server_time_ms)); }
std::string toJson(const DepthSnapshot& value) {
  return folly::toJson(Json::object("lastUpdateId", signedId(value.last_update_id))
      ("bids", levelsJson(value.bids))("asks", levelsJson(value.asks)));
}
std::string toJson(const ExchangeInfoResponse& value) {
  Json symbols = Json::array;
  for (const auto& symbol : value.symbols) {
    Json filters = Json::array;
    for (const auto& filter : symbol.filters) { filters.push_back(filterJson(filter)); }
    symbols.push_back(Json::object("symbol", symbol.symbol)("baseAsset", symbol.base_asset)
        ("quoteAsset", symbol.quote_asset)("status", symbol.status)("isSpotTradingAllowed", symbol.spot_trading_allowed)
        ("filters", std::move(filters)));
  }
  return folly::toJson(Json::object("symbols", std::move(symbols)));
}
std::string toJson(const AccountResponse& value) {
  return folly::toJson(Json::object("canTrade", value.can_trade)("updateTime", value.update_time_ms)
      ("balances", balancesJson(value.balances, false)));
}
std::string toJson(const NewOrderResponse& value) {
  return folly::toJson(Json::object("orderId", value.order_id)("transactTime", value.transaction_time_ms));
}
std::string toJson(const CancelOrderResponse& value) {
  return folly::toJson(Json::object("orderId", value.order_id)("status", value.status));
}
std::string toJson(const OrderStatusResponse& value) { return folly::toJson(orderJson(value)); }
std::string toJson(const OpenOrdersResponse& value) {
  Json result = Json::array;
  for (const auto& item : value) { result.push_back(orderJson(item)); }
  return folly::toJson(result);
}
std::string toJson(const AccountTradesResponse& value) {
  Json result = Json::array;
  for (const auto& item : value) {
    result.push_back(Json::object("id", item.trade_id)("qty", item.quantity)("price", item.price)
        ("commission", item.commission)("commissionAsset", item.commission_asset)("time", item.time_ms));
  }
  return folly::toJson(result);
}

MarketMessage parseMarketMessage(std::string_view json) {
  return read(json, "market message", [](const Json& envelope) -> MarketMessage {
    const auto& value = envelope.count("data") ? envelope["data"] : envelope;
    const auto type = value.count("e") ? value["e"].asString() : value.count("u") ? "bookTicker" : "";
    if (type == "depthUpdate") {
      const auto first = nonnegative(value["U"]), last = nonnegative(value["u"]);
      if (first == 0 || last < first) { throw std::invalid_argument("invalid depth update range"); }
      return DepthUpdate{value["s"].asString(), nonnegative(value["E"]), static_cast<std::uint64_t>(first),
                          static_cast<std::uint64_t>(last), levels(value["b"]), levels(value["a"])};
    }
    if (type == "bookTicker") {
      return BookTicker{value["s"].asString(), static_cast<std::uint64_t>(nonnegative(value["u"])),
          value["b"].asString(), value["B"].asString(), value["a"].asString(), value["A"].asString(),
          optionalTime(value, "E"), optionalTime(value, "T")};
    }
    if (type == "trade") {
      return Trade{value["s"].asString(), nonnegative(value["t"]), value["p"].asString(),
          value["q"].asString(), boolean(value["m"]), nonnegative(value["E"]), nonnegative(value["T"])};
    }
    if (type == "kline") {
      const auto& k = value["k"];
      return KlineUpdate{value["s"].asString(), nonnegative(value["E"]),
          {nonnegative(k["T"]), k["o"].asString(), k["h"].asString(), k["l"].asString(),
           k["c"].asString(), k["v"].asString(), boolean(k["x"])}};
    }
    return IgnoredMessage{type};
  });
}

UserStreamMessage parseUserStreamMessage(std::string_view json) {
  return read(json, "user-stream message", [](const Json& envelope) -> UserStreamMessage {
    if (envelope.count("status")) {
      SubscriptionResponse result{requestId(envelope["id"]), unsignedValue(envelope["status"])};
      if (envelope.count("result") && envelope["result"].isObject() && envelope["result"].count("subscriptionId")) {
        result.subscription_id = nonnegative(envelope["result"]["subscriptionId"]);
      }
      if (envelope.count("error")) { result.error = errorResponse(envelope["error"]); }
      return result;
    }
    if (!envelope.count("event")) { return IgnoredMessage{}; }
    const auto& value = envelope["event"];
    const auto type = value["e"].asString();
    if (type == "executionReport") {
      std::optional<std::string> asset;
      if (value.count("N") && !value["N"].isNull()) { asset = value["N"].asString(); }
      return ExecutionReport{value["s"].asString(), value["c"].asString(),
          value.count("C") && !value["C"].isNull() ? value["C"].asString() : "",
          nonnegative(value["i"]), value["x"].asString(), value["X"].asString(),
          value["l"].asString(), value["z"].asString(), value["L"].asString(), value["n"].asString(),
          std::move(asset), integer(value["t"]), nonnegative(value["E"]),
          nonnegative(value["T"]), nonnegative(value["O"])};
    }
    if (type == "outboundAccountPosition") {
      return AccountPositionUpdate{nonnegative(value["E"]), nonnegative(value["u"]), balances(value["B"], true)};
    }
    if (type == "balanceUpdate") {
      return BalanceUpdate{value["a"].asString(), value["d"].asString(), nonnegative(value["E"]), nonnegative(value["T"])};
    }
    if (type == "eventStreamTerminated") { return StreamTerminated{}; }
    return IgnoredMessage{type};
  });
}

std::string toJson(const MarketMessage& message) {
  return folly::toJson(std::visit([](const auto& value) -> Json {
    using T = std::decay_t<decltype(value)>;
    if constexpr (std::is_same_v<T, DepthUpdate>) {
      return Json::object("e", "depthUpdate")("s", value.symbol)("E", value.event_time_ms)
          ("U", signedId(value.first_update_id))("u", signedId(value.final_update_id))
          ("b", levelsJson(value.bids))("a", levelsJson(value.asks));
    } else if constexpr (std::is_same_v<T, BookTicker>) {
      Json result = Json::object("s", value.symbol)("u", signedId(value.update_id))
          ("b", value.bid_price)("B", value.bid_quantity)("a", value.ask_price)("A", value.ask_quantity);
      if (value.event_time_ms) { result["E"] = *value.event_time_ms; }
      if (value.transaction_time_ms) { result["T"] = *value.transaction_time_ms; }
      return result;
    } else if constexpr (std::is_same_v<T, Trade>) {
      return Json::object("e", "trade")("s", value.symbol)("t", value.trade_id)("p", value.price)
          ("q", value.quantity)("m", value.buyer_is_maker)("E", value.event_time_ms)("T", value.trade_time_ms);
    } else if constexpr (std::is_same_v<T, KlineUpdate>) {
      const auto& k = value.kline;
      return Json::object("e", "kline")("s", value.symbol)("E", value.event_time_ms)
          ("k", Json::object("T", k.close_time_ms)("o", k.open)("h", k.high)("l", k.low)
              ("c", k.close)("v", k.volume)("x", k.closed));
    } else { return Json::object("e", value.event_type); }
  }, message));
}
std::string toJson(const UserStreamMessage& message) {
  return folly::toJson(std::visit([](const auto& value) -> Json {
    using T = std::decay_t<decltype(value)>;
    if constexpr (std::is_same_v<T, SubscriptionResponse>) {
      Json result = Json::object("id", value.request_id)("status", value.status);
      if (value.subscription_id) { result["result"] = Json::object("subscriptionId", *value.subscription_id); }
      if (value.error) { result["error"] = Json::object("code", value.error->code)("msg", value.error->message); }
      return result;
    } else {
      Json event;
      if constexpr (std::is_same_v<T, ExecutionReport>) {
        event = Json::object("e", "executionReport")("s", value.symbol)("c", value.client_order_id)
            ("C", value.original_client_order_id)("i", value.order_id)("x", value.execution_type)("X", value.order_status)
            ("l", value.last_filled_quantity)("z", value.cumulative_filled_quantity)("L", value.last_filled_price)
            ("n", value.commission)("t", value.trade_id)("E", value.event_time_ms)
            ("T", value.transaction_time_ms)("O", value.order_creation_time_ms);
        event["N"] = value.commission_asset ? Json(*value.commission_asset) : Json(nullptr);
      } else if constexpr (std::is_same_v<T, AccountPositionUpdate>) {
        event = Json::object("e", "outboundAccountPosition")("E", value.event_time_ms)
            ("u", value.update_time_ms)("B", balancesJson(value.balances, true));
      } else if constexpr (std::is_same_v<T, BalanceUpdate>) {
        event = Json::object("e", "balanceUpdate")("a", value.asset)("d", value.delta)
            ("E", value.event_time_ms)("T", value.clear_time_ms);
      } else if constexpr (std::is_same_v<T, StreamTerminated>) {
        event = Json::object("e", "eventStreamTerminated");
      } else { event = Json::object("e", value.event_type); }
      return Json::object("event", std::move(event));
    }
  }, message));
}
}  // namespace trading::binance::protocol
