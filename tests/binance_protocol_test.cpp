#include <folly/json.h>

#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

#include "trading/adapters/binance/protocol.h"

namespace {
using namespace trading::binance;
namespace wire = trading::binance::protocol;

void require(bool value, const std::string& message) {
  if (!value) { throw std::runtime_error(message); }
}
template <typename F>
void invalid(F action) {
  try { action(); } catch (const std::invalid_argument&) { return; }
  throw std::runtime_error("invalid protocol input was accepted");
}
std::string parameter(const Parameters& values, const std::string& name) {
  for (const auto& [key, value] : values) { if (key == name) { return value; } }
  return "";
}

void requests() {
  wire::NewOrderRequest request{"BTCUSDT", wire::Side::Buy, wire::OrderType::Limit,
      "0.01000000", "client-1", "100.01000000", wire::TimeInForce::Fok};
  auto parameters = wire::toParameters(request);
  require(parameter(parameters, "type") == "LIMIT" && parameter(parameters, "side") == "BUY" &&
      parameter(parameters, "timeInForce") == "FOK" && parameter(parameters, "newOrderRespType") == "RESULT",
      "limit order fields do not match Binance protocol");
  require(parameter(parameters, "quantity") == "0.01000000" && parameter(parameters, "price") == "100.01000000",
          "request formatting lost precision");
  request.order_type = wire::OrderType::Market;
  request.price.reset(); request.time_in_force.reset();
  parameters = wire::toParameters(request);
  require(parameter(parameters, "type") == "MARKET" && parameter(parameters, "price").empty() &&
              parameter(parameters, "timeInForce").empty(), "market order includes limit-only fields");
  request.price = "100";
  invalid([&] { wire::toParameters(request); });
  require(encodeQuery(wire::toParameters(wire::OrderQueryRequest{"BTCUSDT", "a&other=1"})) ==
              "symbol=BTCUSDT&origClientOrderId=a%26other%3D1", "query identifier was not escaped");
  auto trades = wire::AccountTradesRequest{"BTCUSDT", 123};
  require(parameter(wire::toParameters(trades), "fromId").empty(), "absent pagination cursor was serialized");
  trades.from_id = 9007199254740993LL;
  require(parameter(wire::toParameters(trades), "fromId") == "9007199254740993", "cursor lost integer precision");
  wire::UserSubscriptionRequest subscription{"subscribe-1", "key", 5000, 1700000000000LL, "signature"};
  require(wire::signaturePayload(subscription) == "apiKey=key&recvWindow=5000&timestamp=1700000000000",
          "WS signing payload has incorrect field order");
  const auto json = folly::parseJson(wire::toJson(subscription));
  require(json["method"].asString() == "userDataStream.subscribe.signature" &&
              json["params"]["timestamp"].isInt(), "subscription method or timestamp type changed");
  const auto decoded = wire::parseUserSubscriptionRequest(wire::toJson(subscription));
  require(decoded.request_id == "subscribe-1" && decoded.signature == "signature" && decoded.api_key == "key",
          "subscription round trip lost fields");
}

void responses() {
  const auto snapshot = wire::parseDepthSnapshot(
      R"({"lastUpdateId":9007199254740993,"bids":[["100.000000001","0.000000001"]],"asks":[]})");
  require(snapshot.last_update_id == 9007199254740993ULL && snapshot.bids.front().price == "100.000000001" &&
              snapshot.bids.front().quantity == "0.000000001", "snapshot IDs or decimals were rounded");
  require(wire::parseDepthSnapshot(wire::toJson(snapshot)).last_update_id == snapshot.last_update_id,
          "snapshot round trip lost precision");
  const auto ack = wire::parseNewOrderResponse(R"({"orderId":"9007199254740993","transactTime":1234})");
  require(ack.order_id == 9007199254740993LL && ack.transaction_time_ms == 1234, "acknowledgement ID conversion failed");
  const auto account = wire::parseAccountResponse(
      R"({"canTrade":true,"updateTime":4321,"balances":[{"asset":"BNB","free":"1.20000000","locked":"0.3"}]})");
  require(account.balances.front().asset == "BNB" && account.balances.front().free == "1.20000000" &&
              account.update_time_ms == 4321, "account fields were mapped incorrectly");
  const auto account_json = folly::parseJson(wire::toJson(account));
  require(account_json["balances"][0]["locked"].asString() == "0.3", "balance serializer used user-stream keys");
  const auto order = wire::parseOrderStatusResponse(
      R"({"orderId":42,"clientOrderId":"client-1","symbol":"BTCUSDT","side":"SELL","type":"LIMIT","timeInForce":"IOC","price":"100.01","origQty":"2","executedQty":"0.4","status":"PARTIALLY_FILLED","time":1000,"updateTime":1100})");
  require(order.executed_quantity == "0.4" && order.original_quantity == "2" && order.update_time_ms == 1100,
          "order status quantities or times were swapped");
  const auto decoded = wire::parseOrderStatusResponse(wire::toJson(order));
  require(decoded.client_order_id == "client-1" && decoded.side == "SELL", "order status round trip failed");
  const auto trades = wire::parseAccountTradesResponse(
      R"([{"id":5,"qty":"0.2","price":"100","commission":"0.001","commissionAsset":"BTC","time":1100}])");
  require(trades.front().commission_asset == "BTC" && trades.front().quantity == "0.2", "fill fee asset was lost");
  require(wire::parseAccountTradesResponse(wire::toJson(trades)).front().trade_id == 5, "trade history round trip failed");
  require(wire::parseErrorResponse(R"({"code":-1007,"msg":"timeout"})")->code == -1007, "API error code was lost");
  require(!wire::parseErrorResponse("[]"), "success response was treated as an API error");
  invalid([] { wire::parseDepthSnapshot(R"({"lastUpdateId":-1,"bids":[],"asks":[]})"); });
  invalid([] { wire::parseDepthSnapshot(R"({"lastUpdateId":1,"bids":[["100"]],"asks":[]})"); });
  invalid([] { wire::parseServerTimeResponse(R"({"serverTime":1.5})"); });
  invalid([] { wire::toJson(wire::DepthSnapshot{std::numeric_limits<std::uint64_t>::max(), {}, {}}); });
  try { wire::parseAccountResponse(R"({"apiKey":"SECRET_SENTINEL"})"); }
  catch (const std::exception& error) {
    require(std::string(error.what()).find("SECRET_SENTINEL") == std::string::npos, "parser error exposed payload contents");
    return;
  }
  throw std::runtime_error("missing account fields were accepted");
}

void marketMessages() {
  const auto message = wire::parseMarketMessage(
      R"({"stream":"btcusdt@depth","data":{"e":"depthUpdate","s":"BTCUSDT","E":1000,"U":101,"u":103,"b":[],"a":[["101","0"]]}})");
  const auto& depth = std::get<wire::DepthUpdate>(message);
  require(depth.first_update_id == 101 && depth.final_update_id == 103 && depth.asks.front().quantity == "0",
          "depth range or delete size was mapped incorrectly");
  require(std::get<wire::DepthUpdate>(wire::parseMarketMessage(wire::toJson(message))).final_update_id == 103,
          "depth update round trip failed");
  const auto ticker = wire::parseMarketMessage(R"({"u":1,"s":"BTCUSDT","b":"99","B":"10","a":"101","A":"2"})");
  require(!std::get<wire::BookTicker>(ticker).event_time_ms && !std::get<wire::BookTicker>(ticker).transaction_time_ms,
          "ticker without event time invented a venue timestamp");
  const auto ticker_json = folly::parseJson(wire::toJson(ticker));
  require(!ticker_json.count("E") && ticker_json["B"].asString() == "10", "ticker optional fields were not omitted");
  const auto trade = wire::parseMarketMessage(
      R"({"e":"trade","s":"BTCUSDT","t":123,"p":"100","q":"0.2","m":true,"E":1001,"T":1000})");
  require(std::get<wire::Trade>(trade).buyer_is_maker && std::get<wire::Trade>(trade).trade_time_ms == 1000,
          "trade maker or transaction time mapping failed");
  const auto kline = wire::parseMarketMessage(
      R"({"e":"kline","s":"BTCUSDT","E":2000,"k":{"T":1999,"o":"99","h":"102","l":"98","c":"101","v":"20","x":false}})");
  require(!std::get<wire::KlineUpdate>(kline).kline.closed &&
              std::get<wire::KlineUpdate>(kline).kline.close_time_ms == 1999, "kline closure fields were swapped");
  require(std::holds_alternative<wire::IgnoredMessage>(wire::parseMarketMessage(R"({"e":"futureEvent"})")),
          "unknown event type was not ignored");
  invalid([] { wire::parseMarketMessage(R"({"e":"depthUpdate","s":"BTCUSDT","E":1,"U":3,"u":2,"b":[],"a":[]})"); });
}

void userMessagesAndFilters() {
  const auto message = wire::parseUserStreamMessage(
      R"({"subscriptionId":7,"event":{"e":"executionReport","s":"BTCUSDT","c":"cancel-request","C":"original-order","i":42,"x":"CANCELED","X":"CANCELED","l":"0","z":"0.4","L":"0","n":"0","N":null,"t":-1,"E":1200,"T":1199,"O":1000}})");
  const auto& report = std::get<wire::ExecutionReport>(message);
  require(report.orderClientOrderId() == "original-order" && !report.commission_asset && report.trade_id == -1,
          "cancel identity, nullable fee asset, or non-trade ID was changed");
  const auto report_json = folly::parseJson(wire::toJson(message))["event"];
  require(report_json["N"].isNull() && report_json["C"].asString() == "original-order", "execution serializer lost cancellation fields");
  const auto account = wire::parseUserStreamMessage(
      R"({"event":{"e":"outboundAccountPosition","E":1100,"u":1099,"B":[{"a":"BTC","f":"1","l":"0.1"}]}})");
  require(std::get<wire::AccountPositionUpdate>(account).balances.front().locked == "0.1", "user balance keys were confused");
  const auto balance = wire::parseUserStreamMessage(
      R"({"event":{"e":"balanceUpdate","a":"USDT","d":"-10.00","E":1200,"T":1199}})");
  require(std::get<wire::BalanceUpdate>(balance).delta == "-10.00", "balance delta sign was lost");
  const auto ack = wire::parseUserStreamMessage(R"({"id":"subscribe-1","status":200,"result":{"subscriptionId":7}})");
  require(std::get<wire::SubscriptionResponse>(ack).subscription_id == 7, "subscription acknowledgement was not decoded");
  const auto rejection = wire::parseUserStreamMessage(R"({"id":42,"status":400,"error":{"code":-2015,"msg":"bad key"}})");
  require(std::get<wire::SubscriptionResponse>(rejection).request_id == "42" &&
              std::get<wire::SubscriptionResponse>(rejection).error->code == -2015, "subscription rejection was lost");
  require(std::holds_alternative<wire::StreamTerminated>(
      wire::parseUserStreamMessage(R"({"event":{"e":"eventStreamTerminated"}})")), "stream termination was ignored");
  const auto exchange = wire::parseExchangeInfoResponse(
      R"({"symbols":[{"symbol":"BTCUSDT","baseAsset":"BTC","quoteAsset":"USDT","status":"TRADING","isSpotTradingAllowed":true,"filters":[{"filterType":"PRICE_FILTER","tickSize":"0.01"},{"filterType":"LOT_SIZE","minQty":"0.01","maxQty":"1000","stepSize":"0.01"},{"filterType":"MARKET_LOT_SIZE","minQty":"0.1","maxQty":"500","stepSize":"0"},{"filterType":"NOTIONAL","minNotional":"5","maxNotional":"10000"},{"filterType":"FUTURE_FILTER","extra":1}]}]})");
  const auto& filters = exchange.symbols.front().filters;
  require(std::get<wire::PriceFilter>(filters[0]).tick_size == "0.01" &&
              std::get<wire::MarketLotSizeFilter>(filters[2]).max_quantity == "500" &&
              std::get<wire::NotionalFilter>(filters[3]).min_notional == "5" &&
              std::get<wire::UnknownFilter>(filters[4]).filter_type == "FUTURE_FILTER", "filter schemas were confused");
  require(wire::parseExchangeInfoResponse(wire::toJson(exchange)).symbols.front().filters.size() == 5,
          "filter serialization changed the supported projection");
}
}  // namespace

int main() {
  try {
    requests(); responses(); marketMessages(); userMessagesAndFilters();
    std::cout << "BINANCE_PROTOCOL_TESTS_PASSED\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
