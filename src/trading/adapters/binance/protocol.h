#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "trading/adapters/binance/transport.h"

namespace trading::binance::protocol {

// Venue decimals stay as strings until normalization into core fixed-point types.
// Timestamps are milliseconds. These models cover the fields consumed by this adapter;
// additional response fields and unsupported event/filter types are ignored.
enum class Side { Buy, Sell };
enum class OrderType { Limit, Market };
enum class TimeInForce { Gtc, Ioc, Fok };

struct ExchangeInfoRequest { std::vector<std::string> symbols; };
struct DepthRequest { std::string symbol; unsigned limit; };
struct NewOrderRequest {
  std::string symbol;
  Side side;
  OrderType order_type;
  std::string quantity;
  std::string client_order_id;
  std::optional<std::string> price{};
  std::optional<TimeInForce> time_in_force{};
};
struct OrderQueryRequest { std::string symbol; std::string client_order_id; };
struct CancelOrderRequest { std::string symbol; std::string client_order_id; };
struct OpenOrdersRequest { std::string symbol; };
struct AccountTradesRequest {
  std::string symbol;
  std::int64_t order_id;
  unsigned limit{1000};
  std::optional<std::int64_t> from_id{};
};
struct SignedRequestFields { unsigned recv_window_ms; std::int64_t timestamp_ms; };
struct UserSubscriptionRequest {
  std::string request_id;
  std::string api_key;
  unsigned recv_window_ms;
  std::int64_t timestamp_ms;
  std::string signature{};
};

Parameters toParameters(const ExchangeInfoRequest& request);
Parameters toParameters(const DepthRequest& request);
Parameters toParameters(const NewOrderRequest& request);
Parameters toParameters(const OrderQueryRequest& request);
Parameters toParameters(const CancelOrderRequest& request);
Parameters toParameters(const OpenOrdersRequest& request);
Parameters toParameters(const AccountTradesRequest& request);
Parameters toParameters(const SignedRequestFields& request);
std::string signaturePayload(const UserSubscriptionRequest& request);
std::string toJson(const UserSubscriptionRequest& request);
UserSubscriptionRequest parseUserSubscriptionRequest(std::string_view json);

struct ErrorResponse { int code; std::string message; };
struct ServerTimeResponse { std::int64_t server_time_ms; };
struct PriceLevel { std::string price; std::string quantity; };
struct DepthSnapshot {
  std::uint64_t last_update_id;
  std::vector<PriceLevel> bids;
  std::vector<PriceLevel> asks;
};

struct PriceFilter { std::string tick_size; };
struct LotSizeFilter { std::string min_quantity; std::string max_quantity; std::string step_size; };
struct MarketLotSizeFilter { std::string min_quantity; std::string max_quantity; std::string step_size; };
struct MinNotionalFilter { std::string min_notional; };
struct NotionalFilter { std::string min_notional; std::string max_notional; };
struct UnknownFilter { std::string filter_type; };
using SymbolFilter = std::variant<PriceFilter, LotSizeFilter, MarketLotSizeFilter,
                                  MinNotionalFilter, NotionalFilter, UnknownFilter>;
struct SymbolInfo {
  std::string symbol;
  std::string base_asset;
  std::string quote_asset;
  std::string status;
  bool spot_trading_allowed;
  std::vector<SymbolFilter> filters;
};
struct ExchangeInfoResponse { std::vector<SymbolInfo> symbols; };
struct Balance { std::string asset; std::string free; std::string locked; };
struct AccountResponse {
  bool can_trade;
  std::int64_t update_time_ms;
  std::vector<Balance> balances;
};
struct NewOrderResponse { std::int64_t order_id; std::int64_t transaction_time_ms; };
struct CancelOrderResponse {
  std::int64_t order_id;
  std::string status;
};
struct OrderStatusResponse {
  std::int64_t order_id;
  std::string client_order_id;
  std::string symbol;
  std::string side;
  std::string order_type;
  std::string time_in_force;
  std::string price;
  std::string original_quantity;
  std::string executed_quantity;
  std::string status;
  std::int64_t creation_time_ms;
  std::int64_t update_time_ms;
};
struct AccountTrade {
  std::int64_t trade_id;
  std::string quantity;
  std::string price;
  std::string commission;
  std::string commission_asset;
  std::int64_t time_ms;
};
using OpenOrdersResponse = std::vector<OrderStatusResponse>;
using AccountTradesResponse = std::vector<AccountTrade>;

std::optional<ErrorResponse> parseErrorResponse(std::string_view json);
ServerTimeResponse parseServerTimeResponse(std::string_view json);
DepthSnapshot parseDepthSnapshot(std::string_view json);
ExchangeInfoResponse parseExchangeInfoResponse(std::string_view json);
AccountResponse parseAccountResponse(std::string_view json);
NewOrderResponse parseNewOrderResponse(std::string_view json);
CancelOrderResponse parseCancelOrderResponse(std::string_view json);
OrderStatusResponse parseOrderStatusResponse(std::string_view json);
OpenOrdersResponse parseOpenOrdersResponse(std::string_view json);
AccountTradesResponse parseAccountTradesResponse(std::string_view json);

std::string toJson(const ErrorResponse& response);
std::string toJson(const ServerTimeResponse& response);
std::string toJson(const DepthSnapshot& response);
std::string toJson(const ExchangeInfoResponse& response);
std::string toJson(const AccountResponse& response);
std::string toJson(const NewOrderResponse& response);
std::string toJson(const CancelOrderResponse& response);
std::string toJson(const OrderStatusResponse& response);
std::string toJson(const OpenOrdersResponse& response);
std::string toJson(const AccountTradesResponse& response);

struct DepthUpdate {
  std::string symbol;
  std::int64_t event_time_ms;
  std::uint64_t first_update_id;
  std::uint64_t final_update_id;
  std::vector<PriceLevel> bids;
  std::vector<PriceLevel> asks;
};
struct BookTicker {
  std::string symbol;
  std::uint64_t update_id;
  std::string bid_price;
  std::string bid_quantity;
  std::string ask_price;
  std::string ask_quantity;
  std::optional<std::int64_t> event_time_ms{};
  std::optional<std::int64_t> transaction_time_ms{};
};
struct Trade {
  std::string symbol;
  std::int64_t trade_id;
  std::string price;
  std::string quantity;
  bool buyer_is_maker;
  std::int64_t event_time_ms;
  std::int64_t trade_time_ms;
};
struct Kline {
  std::int64_t close_time_ms;
  std::string open;
  std::string high;
  std::string low;
  std::string close;
  std::string volume;
  bool closed;
};
struct KlineUpdate { std::string symbol; std::int64_t event_time_ms; Kline kline; };
struct IgnoredMessage { std::string event_type{}; };
using MarketMessage = std::variant<DepthUpdate, BookTicker, Trade, KlineUpdate, IgnoredMessage>;

struct ExecutionReport {
  std::string symbol;
  std::string client_order_id;
  std::string original_client_order_id;
  std::int64_t order_id;
  std::string execution_type;              // x: NEW, TRADE, CANCELED, ...
  std::string order_status;                // X: NEW, PARTIALLY_FILLED, FILLED, ...
  std::string last_filled_quantity;        // l
  std::string cumulative_filled_quantity;  // z
  std::string last_filled_price;           // L
  std::string commission;                  // n
  std::optional<std::string> commission_asset;
  std::int64_t trade_id;                   // t: -1 for a non-trade execution
  std::int64_t event_time_ms;
  std::int64_t transaction_time_ms;
  std::int64_t order_creation_time_ms;

  const std::string& orderClientOrderId() const {
    return original_client_order_id.empty() ? client_order_id : original_client_order_id;
  }
};
struct AccountPositionUpdate {
  std::int64_t event_time_ms;
  std::int64_t update_time_ms;
  std::vector<Balance> balances;
};
struct BalanceUpdate {
  std::string asset;
  std::string delta;
  std::int64_t event_time_ms;
  std::int64_t clear_time_ms;
};
struct SubscriptionResponse {
  std::string request_id;
  unsigned status;
  std::optional<std::int64_t> subscription_id{};
  std::optional<ErrorResponse> error{};
};
struct StreamTerminated {};
using UserStreamMessage = std::variant<ExecutionReport, AccountPositionUpdate,
    BalanceUpdate, SubscriptionResponse, StreamTerminated, IgnoredMessage>;

// Accept direct market frames and combined envelopes; user events use WS API envelopes.
MarketMessage parseMarketMessage(std::string_view json);
UserStreamMessage parseUserStreamMessage(std::string_view json);
std::string toJson(const MarketMessage& message);
std::string toJson(const UserStreamMessage& message);

}  // namespace trading::binance::protocol
