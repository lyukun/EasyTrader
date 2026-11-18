#include <folly/json.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <vector>

#include "trading/adapters/binance/data_client.h"
#include "trading/adapters/binance/execution_client.h"
#include "trading/adapters/binance/client_factory.h"
#include "trading/common/live_event_loop.h"
#include "trading/system/trading_kernel.h"
#include "trading/system/trading_node.h"

namespace {
using namespace trading;
using namespace trading::binance;
using namespace std::chrono_literals;

void require(bool condition, const std::string& message) {
  if (!condition) { throw std::runtime_error(message); }
}

struct Sink final : EventSink {
  std::mutex mutex;
  std::condition_variable condition;
  std::vector<RuntimeMessage> messages;
  bool send(RuntimeMessage message) override {
    const std::lock_guard lock(mutex);
    messages.push_back(std::move(message));
    condition.notify_all();
    return true;
  }
  template <typename Predicate>
  void wait(Predicate predicate, const std::string& label = "adapter") {
    std::unique_lock lock(mutex);
    require(condition.wait_for(lock, 5s, [&] { return predicate(messages); }), "timed out waiting for " + label);
  }
  template <typename T>
  void waitEvent(std::size_t count = 1, const std::string& label = "event") {
    wait([&](const auto& events) {
      std::size_t actual = 0;
      for (const auto& event : events) { if (std::holds_alternative<T>(event)) { ++actual; } }
      return actual >= count;
    }, label);
  }
  void waitReady() {
    wait([](const auto& events) {
      bool ready = false;
      for (const auto& event : events) {
        if (const auto* status = std::get_if<ExecutionConnectivity>(&event)) { ready = status->ready; }
      }
      return ready;
    }, "execution readiness");
  }
  std::vector<RuntimeMessage> take() {
    const std::lock_guard lock(mutex);
    return std::exchange(messages, {});
  }
  void drain(TradingKernel& kernel) {
    for (auto& message : take()) { kernel.dispatch(std::move(message)); }
  }
};

// This venue simulator drives real adapter threads, signing, recovery and core accounting.
// It does not replace adapter parsing or manufacture domain events.
struct VenueTransport final : Transport {
  struct VenueOrder {
    std::string id;
    std::string status{"NEW"};
    std::string executed{"0"};
    std::string quantity{"0.2"};
    bool partial{false};
  };
  std::mutex mutex;
  std::condition_variable condition;
  std::deque<std::string> market_frames;
  std::deque<std::string> user_frames;
  std::unordered_map<std::string, VenueOrder> orders;
  std::vector<std::string> methods;
  unsigned posts{0};
  unsigned market_processed{0};
  unsigned user_connections{0};
  std::deque<unsigned> snapshots{100, 103};
  bool lose_submit_response{true};
  std::string secret{"secret"};

  static std::string parameter(const std::string& url, const std::string& key) {
    const auto start = url.find(key + "=");
    if (start == std::string::npos) { return ""; }
    const auto first = start + key.size() + 1;
    return url.substr(first, url.find('&', first) - first);
  }
  static HttpResponse json(folly::dynamic value, unsigned status = 200) {
    return {status, folly::toJson(value), 0s};
  }
  HttpResponse request(const std::string& method, const std::string& url,
                       const std::string& api_key, std::chrono::milliseconds) override {
    std::unique_lock lock(mutex);
    methods.push_back(method + " " + url.substr(0, url.find('?')));
    if (!api_key.empty()) {
      const auto begin = url.find('?') + 1;
      const auto end = url.rfind("&signature=");
      require(end != std::string::npos && api_key == "key", "missing API authentication");
      require(url.substr(end + 11) == hmacSha256(secret, url.substr(begin, end - begin)),
              "incorrect REST signature");
    }
    if (url.find("/time") != std::string::npos) {
      return json(folly::dynamic::object("serverTime", static_cast<std::int64_t>(nowNs() / 1'000'000)));
    }
    if (url.find("/account") != std::string::npos) {
      return json(folly::dynamic::object("canTrade", true)("updateTime", 2000)
          ("balances", folly::dynamic::array(
              folly::dynamic::object("asset", "USDT")("free", "1000")("locked", "0"),
              folly::dynamic::object("asset", "BTC")("free", "1")("locked", "0"))));
    }
    if (url.find("/exchangeInfo") != std::string::npos) {
      return json(folly::dynamic::object("symbols", folly::dynamic::array(
          folly::dynamic::object("symbol", "BTCUSDT")("baseAsset", "BTC")("quoteAsset", "USDT")
          ("status", "TRADING")("isSpotTradingAllowed", true)
          ("filters", folly::dynamic::array(
              folly::dynamic::object("filterType", "PRICE_FILTER")("tickSize", "0.01"),
              folly::dynamic::object("filterType", "LOT_SIZE")("stepSize", "0.01")
                  ("minQty", "0.01")("maxQty", "1000"))))));
    }
    if (url.find("/openOrders") != std::string::npos) { return json(folly::dynamic::array); }
    if (url.find("/myTrades") != std::string::npos) {
      const auto order_id = parameter(url, "orderId");
      for (const auto& [id, order] : orders) {
        static_cast<void>(id);
        if (order.id == order_id && order.partial) {
          auto trades = folly::dynamic::array(folly::dynamic::object("id", 40)("qty", "0.1")
              ("price", "100")("commission", "0.0005")("commissionAsset", "BTC")("time", 1101));
          if (order.executed == "0.2") {
            trades.push_back(folly::dynamic::object("id", 41)("qty", "0.1")("price", "100")
                ("commission", "0.0005")("commissionAsset", "BTC")("time", 1102));
          }
          return json(trades);
        }
      }
      return json(folly::dynamic::array(folly::dynamic::object("id", std::stoll(order_id) + 4)("orderId", std::stoll(order_id))
          ("qty", "0.2")("price", "100")("commission", "0.001")("commissionAsset", "BTC")("time", 1100)));
    }
    if (url.find("/depth") != std::string::npos) {
      require(condition.wait_for(lock, 5s, [&] { return market_processed >= 1; }), "no diff before snapshot");
      const auto sequence = snapshots.empty() ? 103U : snapshots.front();
      if (!snapshots.empty()) { snapshots.pop_front(); }
      return json(folly::dynamic::object("lastUpdateId", sequence)
          ("bids", folly::dynamic::array(folly::dynamic::array("99", "10")))
          ("asks", folly::dynamic::array(folly::dynamic::array("101", "2"))));
    }
    if (url.find("/order") != std::string::npos) {
      const auto id = parameter(url, method == "POST" ? "newClientOrderId" : "origClientOrderId");
      if (method == "POST") {
        if (parameter(url, "type") == "MARKET") {
          require(parameter(url, "price").empty() && parameter(url, "timeInForce").empty(),
                  "market order leaked limit-only parameters");
        }
        ++posts;
        orders[id] = VenueOrder{std::to_string(posts), lose_submit_response ? "FILLED" : "NEW",
                               lose_submit_response ? "0.2" : "0", parameter(url, "quantity")};
        if (lose_submit_response) {
          return json(folly::dynamic::object("code", -1007)("msg", "execution status unknown"), 504);
        }
        return json(folly::dynamic::object("orderId", posts)("transactTime", 1000));
      }
      const auto found = orders.find(id);
      if (found == orders.end()) { return json(folly::dynamic::object("code", -2013)("msg", "not found"), 400); }
      if (method == "DELETE") { found->second.status = "CANCELED"; }
      const auto& order = found->second;
      return json(folly::dynamic::object("orderId", std::stoll(order.id))("clientOrderId", id)
          ("symbol", "BTCUSDT")("side", "BUY")("type", "LIMIT")("timeInForce", "GTC")
          ("price", "100")("origQty", order.quantity)("status", order.status)
          ("executedQty", order.executed)("time", 1000)("updateTime", 1200));
    }
    throw std::runtime_error("unexpected simulated HTTP endpoint");
  }

  void stream(const std::string& url, const std::string& initial,
              const std::atomic<bool>& running, const std::function<void()>& opened,
              const std::function<void(const std::string&)>& received,
              std::chrono::milliseconds) override {
    const bool user = url.find("ws-api") != std::string::npos;
    opened();
    if (user) {
      const auto request = folly::parseJson(initial);
      require(request["method"].asString() == "userDataStream.subscribe.signature", "wrong UDS method");
      const auto& params = request["params"];
      const auto payload = "apiKey=key&recvWindow=" + std::to_string(params["recvWindow"].asInt()) +
                           "&timestamp=" + std::to_string(params["timestamp"].asInt());
      require(params["signature"].asString() == hmacSha256(secret, payload), "incorrect WS API signature");
      { const std::lock_guard lock(mutex); ++user_connections; condition.notify_all(); }
      received(R"({"id":"easytrader-user-data","status":200,"result":{"subscriptionId":0}})");
    }
    while (running.load()) {
      std::string frame;
      {
        std::unique_lock lock(mutex);
        auto& frames = user ? user_frames : market_frames;
        condition.wait_for(lock, 10ms, [&] { return !frames.empty() || !running.load(); });
        if (frames.empty()) { continue; }
        frame = std::move(frames.front()); frames.pop_front();
      }
      received(frame);
      if (!user) { const std::lock_guard lock(mutex); ++market_processed; condition.notify_all(); }
    }
  }
  void market(const std::string& frame) {
    const std::lock_guard lock(mutex); market_frames.push_back(frame); condition.notify_all();
  }
  void user(const std::string& frame) {
    const std::lock_guard lock(mutex); user_frames.push_back(frame); condition.notify_all();
  }
};

Config config() {
  Config result;
  result.api_key = "key"; result.api_secret = "secret";
  result.request_weight_per_minute = 100'000'000;
  result.reconciliation_interval = 100ms;
  result.reconnect_delay = 10ms;
  result.order_journal_path.clear();
  return result;
}

void setup(TradingKernel& kernel, const Config& config) {
  kernel.addInstrument({{"BTCUSDT", "BINANCE"}, "BTC", "USDT", 2, 2,
                         Price::fromString("0.01"), Quantity::fromString("0.01"),
                         Quantity::fromString("0.01"), Quantity::fromString("1000")});
  Account account{config.account_id, "BINANCE", "USDT", Money::zero("USDT"),
                  AccountBalance::cash(Money::zero("USDT")), Money::zero("USDT"), Money::zero("USDT")};
  account.external_balances = true;
  kernel.addAccount(account);
  kernel.addOrderBook({"BTCUSDT", "BINANCE"}, BookType::L2Mbp);
}

SubmitOrder command(const std::string& id) {
  return {id, {"BTCUSDT", "BINANCE"}, OrderSide::Buy, Quantity::fromString("0.2"),
           Price::fromString("100"), "test"};
}

void signingAndErrors() {
  require(hmacSha256("key", "The quick brown fox jumps over the lazy dog") ==
              "f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8", "HMAC regression");
  require(encodeQuery({{"id", "x&y=1 +/"}}) == "id=x%26y%3D1%20%2B%2F", "query injection regression");
  Config defaults;
  require(defaults.testnet && !defaults.execution_enabled, "unsafe defaults");
  defaults.symbols = {"BTCUSDT&x=y"};
  bool rejected = false;
  try { defaults.validate(); } catch (const std::invalid_argument&) { rejected = true; }
  require(rejected, "invalid symbol accepted");
}

void dataRecovery() {
  Sink sink;
  auto transport = std::make_shared<VenueTransport>();
  auto http = std::make_shared<HttpClient>(config(), transport);
  binance::DataClient client(sink, http);
  transport->market(R"({"e":"depthUpdate","E":1000,"s":"BTCUSDT","U":101,"u":101,"b":[],"a":[["101","3"]]})");
  client.start();
  sink.waitEvent<OrderBookDeltas>(2);
  transport->market(R"({"u":102,"s":"BTCUSDT","b":"99","B":"10","a":"101","A":"3"})");
  transport->market(R"({"e":"depthUpdate","E":1001,"s":"BTCUSDT","U":102,"u":102,"b":[],"a":[["101","4"]]})");
  transport->market(R"({"e":"depthUpdate","E":1002,"s":"BTCUSDT","U":104,"u":104,"b":[],"a":[["101","5"]]})");
  sink.waitEvent<OrderBookDeltas>(5);
  client.stop();
  bool ready = false;
  std::vector<std::uint64_t> sequences;
  std::size_t quotes = 0, recoveries = 0;
  for (const auto& event : sink.take()) {
    if (const auto* state = std::get_if<BookSyncStatus>(&event)) {
      ready = state->ready;
      if (ready) { ++recoveries; }
    } else if (const auto* batch = std::get_if<OrderBookDeltas>(&event)) {
      if (batch->sequence == 100 || batch->sequence == 101 || batch->sequence == 103 || batch->sequence == 104) {
        require(!ready, "recovery marker preceded replay completion");
      }
      sequences.push_back(batch->sequence);
    } else if (std::holds_alternative<QuoteTick>(event)) { ++quotes; }
  }
  require(sequences == std::vector<std::uint64_t>({100, 101, 102, 103, 104}), "snapshot replay order changed");
  require(recoveries == 2 && quotes == 1, "recovery or bookTicker parsing failed");
}

void executionAndAccounting() {
  Sink sink;
  const auto options = config();
  auto transport = std::make_shared<VenueTransport>();
  auto http = std::make_shared<HttpClient>(options, transport);
  SpotExecutionClient client(sink, http);
  TradingKernel kernel(client);
  setup(kernel, options);
  client.start();
  sink.wait([&](const auto& events) {
    for (const auto& event : events) {
      if (const auto* state = std::get_if<ExecutionConnectivity>(&event); state && state->ready) { return true; }
    }
    return false;
  });
  sink.drain(kernel);
  // Status notifications are observable events, not a core trading gate.
  // A connected execution client must accept orders while the book is recovering.
  kernel.dispatch(BookSyncStatus{{"BTCUSDT", "BINANCE"}, false, 1});
  kernel.dispatch(ExecutionConnectivity{options.client_id, false, 1});
  kernel.submitOrder(command("UNKNOWN"));
  sink.waitEvent<OrderFilled>();
  sink.wait([&](const auto& events) {
    bool unknown = false;
    for (const auto& event : events) {
      if (std::holds_alternative<OrderSubmissionUnknown>(event)) { unknown = true; }
      if (const auto* state = std::get_if<ExecutionConnectivity>(&event); state && state->ready && unknown) { return true; }
    }
    return false;
  });
  sink.drain(kernel);
  const auto* order = kernel.cache().order("UNKNOWN");
  require(order->status == OrderStatus::Filled && transport->posts == 1,
          "recovery status blocked submission, or ambiguous submit was retried or lost");
  require(order->fees_by_currency.at("BTC") == Money::fromString("0.001", "BTC"), "base-asset fee was lost");
  require(kernel.cache().account(options.account_id)->balance.total == Money::fromString("1000", "USDT"),
          "fill double-debited authoritative account balance");
  require(kernel.portfolio().position(options.account_id, {"BTCUSDT", "BINANCE"}) == Decimal::fromString("0.2"),
          "fill was not applied to position");
  transport->user(R"({"subscriptionId":0,"event":{"e":"executionReport","E":1100,"T":1100,"O":1000,"s":"BTCUSDT","c":"UNKNOWN","C":"","i":1,"x":"TRADE","X":"FILLED","l":"0.2","z":"0.2","L":"100","n":"0.001","N":"BTC","t":5}})");
  { const std::lock_guard lock(transport->mutex); transport->lose_submit_response = false; }
  kernel.submitOrder(command("CANCEL"));
  sink.waitEvent<OrderAccepted>();
  sink.drain(kernel);
  kernel.cancelOrder({"CANCEL"});
  sink.waitEvent<OrderCanceled>();
  sink.drain(kernel);
  require(kernel.cache().order("CANCEL")->status == OrderStatus::Canceled, "cancel not reconciled");
  require(kernel.cache().order("UNKNOWN")->filled_quantity == Quantity::fromString("0.2"), "duplicate UDS fill applied");

  // Disconnect after another accepted order fills remotely, without a UDS fill event.
  kernel.submitOrder(command("RECONNECT"));
  sink.waitEvent<OrderAccepted>();
  sink.drain(kernel);
  {
    const std::lock_guard lock(transport->mutex);
    transport->orders.at("RECONNECT").status = "FILLED";
    transport->orders.at("RECONNECT").executed = "0.2";
  }
  transport->user(R"({"subscriptionId":0,"event":{"e":"eventStreamTerminated"}})");
  sink.waitEvent<OrderFilled>();
  sink.waitReady();
  sink.drain(kernel);
  require(kernel.cache().order("RECONNECT")->status == OrderStatus::Filled, "missed fill not recovered");
  require(kernel.portfolio().position(options.account_id, {"BTCUSDT", "BINANCE"}) == Decimal::fromString("0.4"),
          "reconnection fill not accounted once");

  kernel.submitOrder(command("PARTIAL"));
  sink.waitEvent<OrderAccepted>(1, "partial acknowledgement");
  sink.drain(kernel);
  {
    const std::lock_guard lock(transport->mutex);
    auto& order = transport->orders.at("PARTIAL");
    order.partial = true; order.status = "PARTIALLY_FILLED"; order.executed = "0.1";
  }
  const std::string partial = R"({"subscriptionId":0,"event":{"e":"executionReport","E":1101,"T":1101,"O":1000,"s":"BTCUSDT","c":"PARTIAL","C":"","i":4,"x":"TRADE","X":"PARTIALLY_FILLED","l":"0.1","z":"0.1","L":"100","n":"0.0005","N":"BTC","t":40}})";
  transport->user(partial);
  transport->user(partial);
  sink.waitEvent<OrderFilled>();
  sink.drain(kernel);
  require(kernel.cache().order("PARTIAL")->status == OrderStatus::PartiallyFilled,
          "partial fill lost or duplicate applied");
  {
    const std::lock_guard lock(transport->mutex);
    transport->orders.at("PARTIAL").status = "FILLED";
    transport->orders.at("PARTIAL").executed = "0.2";
  }
  transport->user(R"({"subscriptionId":0,"event":{"e":"executionReport","E":1102,"T":1102,"O":1000,"s":"BTCUSDT","c":"PARTIAL","C":"","i":4,"x":"TRADE","X":"FILLED","l":"0.1","z":"0.2","L":"100","n":"0.0005","N":"BTC","t":41}})");
  sink.waitEvent<OrderFilled>();
  sink.drain(kernel);
  require(kernel.cache().order("PARTIAL")->filled_quantity == Quantity::fromString("0.2"), "partial fills did not complete");
  require(kernel.cache().order("PARTIAL")->fees_by_currency.at("BTC") == Money::fromString("0.001", "BTC"),
          "partial-fill fees were duplicated");

  kernel.dispatch(QuoteTick{{"BTCUSDT", "BINANCE"}, Price::fromString("99"), Price::fromString("100"),
                            Quantity::fromString("1"), Quantity::fromString("1"), 1, nowNs()});
  auto market = command("MARKET");
  market.order_type = OrderType::Market;
  market.limit_price = Price{};
  { const std::lock_guard lock(transport->mutex); transport->lose_submit_response = true; }
  kernel.submitOrder(market);
  sink.waitEvent<OrderFilled>(1, "market fill");
  sink.drain(kernel);
  require(kernel.cache().order("MARKET")->status == OrderStatus::Filled, "market order was not submitted");
  require(!kernel.portfolio().equity(options.account_id), "live multi-asset equity was fabricated");
  client.stop();
  sink.drain(kernel);
}

void journalRestart() {
  auto options = config();
  options.order_journal_path = (std::filesystem::temp_directory_path() /
      ("easytrader-binance-test-" + std::to_string(nowNs()) + ".json")).string();
  auto transport = std::make_shared<VenueTransport>();
  transport->lose_submit_response = false;
  {
    Sink sink;
    auto http = std::make_shared<HttpClient>(options, transport);
    SpotExecutionClient client(sink, http);
    client.start();
    sink.wait([&](const auto&) { return client.ready(); });
    client.submit(command("PERSISTED"));
    sink.waitEvent<OrderAccepted>();
    client.stop();
  }
  require(std::filesystem::exists(options.order_journal_path), "order journal not written");
  {
    Sink sink;
    auto http = std::make_shared<HttpClient>(options, transport);
    SpotExecutionClient client(sink, http);
    TradingKernel kernel(client);
    setup(kernel, options);
    client.start();
    sink.waitEvent<OrderRecovered>();
    sink.drain(kernel);
    require(kernel.cache().order("PERSISTED")->status == OrderStatus::Accepted, "active order not restored");
    client.cancel({"PERSISTED"});
    sink.waitEvent<OrderCanceled>();
    client.stop();
    sink.drain(kernel);
    require(kernel.cache().order("PERSISTED")->status == OrderStatus::Canceled, "restored order cannot be canceled");
    require(transport->posts == 1, "restart re-submitted order");
  }
  std::filesystem::remove(options.order_journal_path);
  std::filesystem::remove(options.order_journal_path + ".lock");
}

void fifoIngress() {
  LiveEventLoop loop(false);
  std::vector<int> order;
  loop.bind([&](RuntimeMessage event) {
    if (std::holds_alternative<BookSyncStatus>(event)) { order.push_back(1); }
    if (std::holds_alternative<OrderAccepted>(event)) { order.push_back(2); }
    if (std::holds_alternative<ExecutionConnectivity>(event)) { order.push_back(3); }
    if (std::holds_alternative<OrderFilled>(event)) { order.push_back(4); }
    if (order.size() == 4) { loop.stop(); }
  });
  loop.send(BookSyncStatus{{"BTCUSDT", "BINANCE"}, false, 0});
  loop.send(OrderAccepted{"x", "1", 0});
  loop.send(ExecutionConnectivity{"BINANCE", true, 0});
  loop.send(OrderFilled{});
  loop.run();
  require(order == std::vector<int>({1, 2, 3, 4}), "live ingress reordered recovery events");
}

void genericNodeFactory() {
  auto transport = std::make_shared<VenueTransport>();
  auto factory = std::make_shared<SpotClientFactory>(config(), transport);
  // Public-only nodes own no execution client or account. Reusing a factory
  // creates a fresh HttpClient even after the previous Node canceled its I/O.
  for (const auto sequence : {101U, 104U}) {
    const auto frame = folly::toJson(folly::dynamic::object("e", "depthUpdate")("E", 1000)
        ("s", "BTCUSDT")("U", sequence)("u", sequence)("b", folly::dynamic::array)
        ("a", folly::dynamic::array(folly::dynamic::array("101", "3"))));
    transport->market(frame);
    TradingNodeConfig options;
    options.addClientFactory("BINANCE", factory);
    TradingNode node(options);
    require(node.dataClientCount() == 1 && node.executionClientCount() == 0,
            "public node installed an execution client");
    node.subscribe<OrderBookDeltas>([&](const auto& deltas) {
      if (deltas.sequence == sequence) { node.stop(); }
    });
    node.run(2s);
    const auto* book = node.cache().orderBook({"BTCUSDT", "BINANCE"});
    require(book && book->sequence() == sequence && book->bestAskSize() == Quantity::fromString("3"),
            "generic Node did not dispatch Binance snapshot and replay");
  }
}
}  // namespace

int main() {
  try {
    signingAndErrors();
    dataRecovery();
    executionAndAccounting();
    journalRestart();
    fifoIngress();
    genericNodeFactory();
    std::cout << "BINANCE_ADAPTER_TESTS_PASSED\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
