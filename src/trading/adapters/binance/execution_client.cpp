#include "trading/adapters/binance/execution_client.h"

#include <folly/json.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <type_traits>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace trading::binance {
namespace {
struct Reconcile {};
using Work = std::variant<SubmitOrder, CancelOrder, protocol::UserStreamMessage, Reconcile>;

protocol::TimeInForce wireTimeInForce(TimeInForce value) {
  switch (value) {
    case TimeInForce::Gtc: return protocol::TimeInForce::Gtc;
    case TimeInForce::Ioc: return protocol::TimeInForce::Ioc;
    case TimeInForce::Fok: return protocol::TimeInForce::Fok;
  }
  throw std::invalid_argument("unsupported time in force");
}

bool validClientId(const std::string& id) {
  return !id.empty() && id.size() <= 36 &&
      id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_./:") ==
          std::string::npos;
}
std::string tif(TimeInForce value) {
  switch (value) {
    case TimeInForce::Gtc: return "GTC";
    case TimeInForce::Ioc: return "IOC";
    case TimeInForce::Fok: return "FOK";
  }
  throw std::invalid_argument("unsupported time in force");
}
}  // namespace

struct SpotExecutionClient::Impl {
  struct KnownOrder {
    SubmitOrder order;
    std::string venue_id{};
    std::uint64_t baseline_raw{0};
    std::uint64_t filled_raw{0};
    std::uint64_t last_ns{0};
    bool accepted{false};
    bool terminal{false};
    bool unknown{false};
    std::unordered_set<std::string> trades{};
  };

  EventSink& sink;
  std::shared_ptr<HttpClient> http;
  Venue venue{"BINANCE"};
  std::atomic<bool> running{false};
  std::atomic<bool> connected{false};
  std::atomic<bool> ready{false};
  std::mutex mutex;
  std::condition_variable condition;
  std::deque<Work> queue;
  // Only the command worker accesses order identity and deduplication state.
  std::unordered_map<ClientOrderId, KnownOrder> orders;
  std::thread websocket;
  std::thread worker;
  bool started{false};
  int journal_lock{-1};

  Impl(EventSink& sink, std::shared_ptr<HttpClient> http)
      : sink(sink), http(std::move(http)) {
    if (!this->http) { throw std::invalid_argument("Binance HTTP client is required"); }
    this->http->config().validate();
  }

  void emit(RuntimeMessage event) {
    if (!sink.send(std::move(event))) { throw std::runtime_error("Binance execution ingress rejected"); }
  }
  void persist() {
    const auto& path = http->config().order_journal_path;
    if (path.empty()) { return; }
    folly::dynamic records = folly::dynamic::array;
    for (const auto& [id, state] : orders) {
      const auto& order = state.order;
      records.push_back(folly::dynamic::object("id", id)("symbol", order.instrument_id.symbol)
          ("side", order.side == OrderSide::Buy ? "BUY" : "SELL")
          ("quantity", order.quantity.toString())("price", order.limit_price.toString())
          ("strategy", order.strategy_id)("tif", tif(order.time_in_force))
          ("type", order.order_type == OrderType::Market ? "MARKET" : "LIMIT")
          ("venue_id", state.venue_id)("filled", Quantity::fromRaw(state.filled_raw).toString())
          ("accepted", state.accepted)("terminal", state.terminal)("unknown", state.unknown)
          ("timestamp", static_cast<std::int64_t>(state.last_ns)));
    }
    const auto content = folly::toJson(folly::dynamic::object("version", 1)
        ("account", http->config().account_id)("testnet", http->config().testnet)("orders", std::move(records)));
    const auto temporary = path + ".tmp";
    const int file = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (file < 0) { throw std::runtime_error("cannot create Binance order journal"); }
    std::size_t offset = 0;
    while (offset < content.size()) {
      const auto written = ::write(file, content.data() + offset, content.size() - offset);
      if (written <= 0) { ::close(file); throw std::runtime_error("cannot write Binance order journal"); }
      offset += static_cast<std::size_t>(written);
    }
    const auto synced = ::fsync(file);
    const auto closed = ::close(file);
    if (synced != 0 || closed != 0 || ::rename(temporary.c_str(), path.c_str()) != 0) {
      throw std::runtime_error("cannot commit Binance order journal");
    }
    const auto parent = std::filesystem::path(path).parent_path();
    const int directory = ::open(parent.empty() ? "." : parent.c_str(), O_RDONLY);
    if (directory < 0) { throw std::runtime_error("cannot sync Binance journal directory"); }
    const auto result = ::fsync(directory);
    ::close(directory);
    if (result != 0) { throw std::runtime_error("cannot sync Binance journal directory"); }
  }

  void restore() {
    const auto& path = http->config().order_journal_path;
    if (path.empty()) { return; }
    journal_lock = ::open((path + ".lock").c_str(), O_WRONLY | O_CREAT, 0600);
    if (journal_lock < 0 || ::flock(journal_lock, LOCK_EX | LOCK_NB) != 0) {
      if (journal_lock >= 0) { ::close(journal_lock); journal_lock = -1; }
      throw std::runtime_error("Binance order journal is locked by another process");
    }
    if (!std::filesystem::exists(path)) { return; }
    std::ifstream file(path);
    const std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto data = folly::parseJson(content);
    if (data["version"].asInt() != 1 || data["account"].asString() != http->config().account_id ||
        data["testnet"].asBool() != http->config().testnet) {
      throw std::runtime_error("Binance journal account or environment does not match");
    }
    for (const auto& record : data["orders"]) {
      const auto symbol = record["symbol"].asString();
      if (std::find(http->config().symbols.begin(), http->config().symbols.end(), symbol) ==
          http->config().symbols.end() && !record["terminal"].asBool()) {
        throw std::runtime_error("active Binance journal order uses an unconfigured symbol");
      }
      SubmitOrder command{record["id"].asString(), {symbol, "BINANCE"},
          record["side"].asString() == "BUY" ? OrderSide::Buy : OrderSide::Sell,
          Quantity::fromString(record["quantity"].asString()), Price::fromString(record["price"].asString()),
          record["strategy"].asString(), http->config().client_id,
          record.count("type") && record["type"].asString() == "MARKET" ? OrderType::Market : OrderType::Limit,
          record["tif"].asString() == "IOC" ? TimeInForce::Ioc :
          record["tif"].asString() == "FOK" ? TimeInForce::Fok : TimeInForce::Gtc};
      KnownOrder state{command};
      state.venue_id = record["venue_id"].asString();
      state.baseline_raw = Quantity::fromString(record["filled"].asString()).raw();
      state.filled_raw = state.baseline_raw;
      state.accepted = record["accepted"].asBool();
      state.terminal = record["terminal"].asBool();
      state.unknown = record["unknown"].asBool() || !state.accepted;
      state.last_ns = static_cast<std::uint64_t>(record["timestamp"].asInt());
      if (state.filled_raw > command.quantity.raw()) { throw std::runtime_error("invalid Binance journal quantity"); }
      if (!state.terminal) {
        emit(OrderRecovered{command, http->config().account_id, http->config().client_id,
            state.accepted ? symbol + ":" + state.venue_id : "", Quantity::fromRaw(state.filled_raw),
            state.last_ns, state.accepted ? OrderStatus::Accepted : OrderStatus::Submitted});
      }
      orders.emplace(command.client_order_id, std::move(state));
    }
  }
  void setReady(bool value) {
    const std::lock_guard lock(mutex);
    const bool allowed = value && connected.load() && running.load();
    ready.store(allowed);
    emit(ExecutionConnectivity{http->config().client_id, allowed, nowNs()});
  }
  void connection(bool value) {
    const std::lock_guard lock(mutex);
    connected.store(value);
    if (!value) {
      ready.store(false);
      emit(ExecutionConnectivity{http->config().client_id, false, nowNs()});
    }
  }
  void enqueue(Work work) {
    const std::lock_guard lock(mutex);
    if (queue.size() >= 4096) { throw std::runtime_error("Binance command buffer is full"); }
    queue.push_back(std::move(work));
    condition.notify_all();
  }
  std::uint64_t time(KnownOrder& order, std::uint64_t timestamp) {
    order.last_ns = std::max({order.last_ns, timestamp, order.order.ts_init});
    return order.last_ns;
  }
  void accept(KnownOrder& order, const std::string& id, std::uint64_t timestamp) {
    if (order.accepted || order.terminal) { return; }
    order.venue_id = id;
    order.accepted = true;
    order.unknown = false;
    emit(OrderAccepted{order.order.client_order_id, order.order.instrument_id.symbol + ":" + id,
                        time(order, timestamp)});
  }
  void fill(KnownOrder& order, const std::string& trade_id, const std::string& quantity,
            const std::string& price, const std::optional<Money>& fee, std::uint64_t timestamp) {
    if (order.trades.contains(trade_id)) { return; }
    const auto size = Quantity::fromString(quantity);
    if (size.isZero() || size.raw() > order.order.quantity.raw() - order.filled_raw) {
      throw std::runtime_error("Binance fill quantity does not match tracked order");
    }
    if (!order.accepted) { throw std::runtime_error("Binance fill has no venue order identity"); }
    emit(OrderFilled{order.order.client_order_id,
        order.order.instrument_id.symbol + ":" + order.venue_id, order.order.instrument_id,
        order.order.side, size, Price::fromString(price),
        "BINANCE-SPOT-" + http->config().account_id + "-" + order.order.instrument_id.symbol + "-" + trade_id,
        fee, time(order, timestamp)});
    order.trades.insert(trade_id);
    order.filled_raw += size.raw();
    if (order.filled_raw == order.order.quantity.raw()) { order.terminal = true; }
  }
  void terminal(KnownOrder& order, const std::string& status, std::uint64_t timestamp) {
    if (order.terminal) { return; }
    if (status == "CANCELED") {
      emit(OrderCanceled{order.order.client_order_id, "Binance canceled order", time(order, timestamp)});
    } else if (status == "EXPIRED" || status == "EXPIRED_IN_MATCH") {
      emit(OrderExpired{order.order.client_order_id, time(order, timestamp)});
    } else if (status == "REJECTED") {
      emit(OrderRejected{order.order.client_order_id, "Binance rejected order", time(order, timestamp)});
    } else { return; }
    order.terminal = true;
    order.unknown = false;
  }

  void import(const protocol::OrderStatusResponse& data) {
    const auto id = data.client_order_id;
    if (orders.contains(id)) { return; }
    const auto type = data.order_type;
    if (type != "LIMIT" && type != "MARKET") {
      throw std::runtime_error("account has an open order type outside the core model");
    }
    const auto force = data.time_in_force;
    SubmitOrder command{id, {data.symbol, "BINANCE"},
        data.side == "BUY" ? OrderSide::Buy : OrderSide::Sell,
        Quantity::fromString(data.original_quantity), Price::fromString(data.price),
        "external", http->config().client_id, type == "MARKET" ? OrderType::Market : OrderType::Limit,
        force == "IOC" ? TimeInForce::Ioc : force == "FOK" ? TimeInForce::Fok : TimeInForce::Gtc};
    KnownOrder order{command};
    order.venue_id = std::to_string(data.order_id);
    order.baseline_raw = Quantity::fromString(data.executed_quantity).raw();
    order.filled_raw = order.baseline_raw;
    order.accepted = true;
    order.last_ns = millisecondsToNs(data.creation_time_ms);
    emit(OrderRecovered{command, http->config().account_id, http->config().client_id,
                         command.instrument_id.symbol + ":" + order.venue_id,
                         Quantity::fromRaw(order.baseline_raw), order.last_ns});
    orders.emplace(id, std::move(order));
  }

  bool reconcileOrder(KnownOrder& order) {
    protocol::OrderStatusResponse status;
    try {
      status = http->queryOrder({order.order.instrument_id.symbol, order.order.client_order_id});
    } catch (const ApiError& error) {
      if (error.code == -2013 && order.unknown) { return false; }
      throw;
    }
    const auto timestamp = millisecondsToNs(status.update_time_ms);
    const auto expected_raw = Quantity::fromString(status.executed_quantity).raw();
    accept(order, std::to_string(status.order_id), millisecondsToNs(status.creation_time_ms));
    if (expected_raw > order.filled_raw) {
      protocol::AccountTradesRequest request{order.order.instrument_id.symbol, status.order_id};
      std::uint64_t historical_raw = 0;
      while (running.load()) {
        const auto trades = http->accountTrades(request);
        for (const auto& trade : trades) {
          const auto size = Quantity::fromString(trade.quantity);
          if (historical_raw < order.baseline_raw) {
            historical_raw += size.raw();
            if (historical_raw > order.baseline_raw) {
              throw std::runtime_error("recovered fill baseline does not match Binance history");
            }
            continue;
          }
          const auto commission = Money::fromString(trade.commission,
                                                    trade.commission_asset);
          fill(order, std::to_string(trade.trade_id), trade.quantity, trade.price,
               commission.isZero() ? std::nullopt : std::optional<Money>(commission),
               millisecondsToNs(trade.time_ms));
        }
        if (trades.size() < 1000) { break; }
        request.from_id = trades.back().trade_id + 1;
      }
    }
    if (order.filled_raw < expected_raw) { return false; }
    terminal(order, status.status, timestamp);
    order.unknown = false;
    return true;
  }

  void reconcile() {
    if (!connected.load()) { return; }
    bool resolved = true;
    // Discover venue orders before processing buffered user events. Existing fills form a
    // baseline; they are not replayed into a fresh session's strategy positions.
    for (const auto& symbol : http->config().symbols) {
      const auto open = http->openOrders({symbol});
      for (const auto& order : open) { import(order); }
    }
    for (auto& [id, order] : orders) {
      static_cast<void>(id);
      if (!order.terminal && !reconcileOrder(order)) { resolved = false; }
    }
    emit(http->account());
    setReady(resolved && connected.load() && running.load());
  }

  void submit(const SubmitOrder& command) {
    if (!ready.load() || !connected.load()) {
      emit(OrderRejected{command.client_order_id, "Binance adapter is not ready", nowNs()});
      return;
    }
    if (orders.contains(command.client_order_id)) {
      emit(OrderRejected{command.client_order_id, "Binance client order ID was already used", nowNs()});
      return;
    }
    auto [it, inserted] = orders.emplace(command.client_order_id, KnownOrder{command});
    static_cast<void>(inserted);
    auto& order = it->second;
    order.unknown = true;
    try { persist(); }
    catch (const std::exception&) {
      orders.erase(it);
      emit(OrderRejected{command.client_order_id, "order journal failed before network submission", nowNs()});
      setReady(false);
      return;
    }
    try {
      protocol::NewOrderRequest request{command.instrument_id.symbol,
          command.side == OrderSide::Buy ? protocol::Side::Buy : protocol::Side::Sell,
          command.order_type == OrderType::Market ? protocol::OrderType::Market : protocol::OrderType::Limit,
          command.quantity.toString(), command.client_order_id};
      if (command.order_type == OrderType::Limit) {
        request.time_in_force = wireTimeInForce(command.time_in_force);
        request.price = command.limit_price.toString();
      }
      const auto response = http->submitOrder(request);
      accept(order, std::to_string(response.order_id), millisecondsToNs(response.transaction_time_ms));
      // REST RESULT is acknowledgement only. UDS or myTrades supplies individual fills and fees.
    } catch (const ApiError& error) {
      if (!error.ambiguous) {
        emit(OrderRejected{command.client_order_id, error.what(), time(order, nowNs())});
        order.terminal = true;
        return;
      }
      order.unknown = true;
      setReady(false);
      emit(OrderSubmissionUnknown{command.client_order_id, error.what(), nowNs()});
      static_cast<void>(reconcileOrder(order));
    } catch (const std::exception&) {
      order.unknown = true;
      setReady(false);
      emit(OrderSubmissionUnknown{command.client_order_id, "Binance submission needs reconciliation", nowNs()});
    }
  }

  void cancel(const CancelOrder& command) {
    const auto found = orders.find(command.client_order_id);
    if (found == orders.end() || found->second.terminal) {
      emit(OrderCancelRejected{command.client_order_id, "Binance order is not tracked or already terminal", nowNs()});
      return;
    }
    auto& order = found->second;
    try {
      static_cast<void>(http->cancelOrder({order.order.instrument_id.symbol, command.client_order_id}));
      static_cast<void>(reconcileOrder(order));
    } catch (const ApiError& error) {
      emit(OrderCancelRejected{command.client_order_id, error.what(), nowNs()});
      if (error.ambiguous) { order.unknown = true; setReady(false); }
      try { static_cast<void>(reconcileOrder(order)); } catch (const std::exception&) { setReady(false); }
    }
  }

  void receive(const protocol::UserStreamMessage& message) {
    std::visit([&](const auto& report) {
      using T = std::decay_t<decltype(report)>;
      if constexpr (std::is_same_v<T, protocol::AccountPositionUpdate>) {
        AccountState state{http->config().account_id, {}, false, millisecondsToNs(report.update_time_ms)};
        for (const auto& item : report.balances) {
          state.balances.emplace(item.asset, balance(item.asset, item.free, item.locked));
        }
        emit(std::move(state));
      } else if constexpr (std::is_same_v<T, protocol::BalanceUpdate>) {
        // Absolute balances avoid double-applying a delta followed by an account event.
        emit(http->account());
      } else if constexpr (std::is_same_v<T, protocol::ExecutionReport>) {
        const auto found = orders.find(report.orderClientOrderId());
        if (found == orders.end()) { reconcile(); return; }
        auto& order = found->second;
        if (order.terminal) { return; }
        const auto timestamp = millisecondsToNs(report.transaction_time_ms);
        if (report.execution_type == "REJECTED") { terminal(order, "REJECTED", timestamp); return; }
        accept(order, std::to_string(report.order_id), millisecondsToNs(report.order_creation_time_ms));
        if (report.execution_type == "TRADE") {
          std::optional<Money> fee;
          if (report.commission_asset) {
            const auto commission = Money::fromString(report.commission, *report.commission_asset);
            if (!commission.isZero()) { fee = commission; }
          }
          const auto cumulative = Quantity::fromString(report.cumulative_filled_quantity).raw();
          const auto size = Quantity::fromString(report.last_filled_quantity).raw();
          const auto trade = std::to_string(report.trade_id);
          if (!order.trades.contains(trade) && cumulative > order.filled_raw + size) {
            setReady(false);
            static_cast<void>(reconcileOrder(order));
          }
          if (cumulative > order.baseline_raw) {
            fill(order, trade, report.last_filled_quantity, report.last_filled_price, fee, timestamp);
          }
        }
        const auto cumulative = Quantity::fromString(report.cumulative_filled_quantity).raw();
        if (cumulative > order.filled_raw) {
          setReady(false);
          static_cast<void>(reconcileOrder(order));
        } else { terminal(order, report.order_status, timestamp); }
      }
    }, message);
  }

  void runWorker() {
    auto next_reconcile = std::chrono::steady_clock::now();
    while (running.load()) {
      std::optional<Work> work;
      {
        std::unique_lock lock(mutex);
        condition.wait_until(lock, next_reconcile, [&] { return !running.load() || !queue.empty(); });
        if (!running.load()) { break; }
        if (!queue.empty()) { work = std::move(queue.front()); queue.pop_front(); }
      }
      try {
        if (work) {
          std::visit([&](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, SubmitOrder>) { submit(item); }
            else if constexpr (std::is_same_v<T, CancelOrder>) { cancel(item); }
            else if constexpr (std::is_same_v<T, protocol::UserStreamMessage>) { receive(item); }
            else { reconcile(); }
          }, *work);
        }
        if (std::chrono::steady_clock::now() >= next_reconcile) {
          reconcile();
          next_reconcile = std::chrono::steady_clock::now() + http->config().reconciliation_interval;
        }
        persist();
      } catch (const std::exception&) {
        if (running.load()) {
          setReady(false);
          spdlog::warn("Binance execution reconciliation failed; trading remains disabled");
        }
        next_reconcile = std::chrono::steady_clock::now() + http->config().reconciliation_interval;
      }
    }
    // Requests still in the local queue never reached the venue.
    const std::lock_guard lock(mutex);
    for (const auto& item : queue) {
      if (const auto* order = std::get_if<SubmitOrder>(&item)) {
        emit(OrderRejected{order->client_order_id, "Binance client stopped before sending", nowNs()});
      }
    }
    queue.clear();
  }

  void runWebsocket() {
    auto delay = http->config().reconnect_delay;
    while (running.load()) {
      try {
        http->synchronizeClock();
        http->transport()->stream(http->config().userUrl(), http->userSubscription(), running, [] {},
            [&](const std::string& frame) {
              auto message = protocol::parseUserStreamMessage(frame);
              if (const auto* response = std::get_if<protocol::SubscriptionResponse>(&message)) {
                if (response->status != 200) { throw std::runtime_error("Binance user-data subscription rejected"); }
                connection(true);
                delay = http->config().reconnect_delay;
                enqueue(Reconcile{});
              } else if (std::holds_alternative<protocol::StreamTerminated>(message)) {
                throw std::runtime_error("Binance user-data subscription terminated");
              } else if (!std::holds_alternative<protocol::IgnoredMessage>(message)) {
                enqueue(std::move(message));
              }
            }, http->config().request_timeout);
      } catch (const std::exception&) {
        if (running.load()) { spdlog::warn("Binance user-data connection lost; reconciling before trading"); }
      }
      connection(false);
      std::unique_lock lock(mutex);
      condition.wait_for(lock, delay, [&] { return !running.load(); });
      delay = std::min(delay * 2, std::chrono::milliseconds(30000));
    }
  }
};

SpotExecutionClient::SpotExecutionClient(EventSink& sink, std::shared_ptr<HttpClient> http)
    : impl_(std::make_unique<Impl>(sink, std::move(http))) {}
SpotExecutionClient::~SpotExecutionClient() { stop(); }
const ExecutionClientId& SpotExecutionClient::clientId() const { return impl_->http->config().client_id; }
const AccountId& SpotExecutionClient::accountId() const { return impl_->http->config().account_id; }
const Venue& SpotExecutionClient::venue() const { return impl_->venue; }
bool SpotExecutionClient::ready() const { return impl_->ready.load(); }
void SpotExecutionClient::start() {
  impl_->http->config().validate(true);
  if (impl_->started) { throw std::logic_error("Binance execution client can only start once"); }
  impl_->started = true;
  impl_->restore();
  impl_->running.store(true);
  impl_->setReady(false);
  impl_->worker = std::thread([this] { impl_->runWorker(); });
  impl_->websocket = std::thread([this] { impl_->runWebsocket(); });
}
void SpotExecutionClient::requestStop() {
  impl_->running.store(false);
  impl_->ready.store(false);
  impl_->condition.notify_all();
}
void SpotExecutionClient::stop() {
  requestStop();
  if (impl_->websocket.joinable()) { impl_->websocket.join(); }
  if (impl_->worker.joinable()) { impl_->worker.join(); }
  if (impl_->journal_lock >= 0) {
    ::flock(impl_->journal_lock, LOCK_UN);
    ::close(impl_->journal_lock);
    impl_->journal_lock = -1;
  }
}
void SpotExecutionClient::submit(const SubmitOrder& order) {
  if (!impl_->running.load() || !impl_->ready.load() || !validClientId(order.client_order_id) ||
      order.instrument_id.venue != "BINANCE" || order.reduce_only ||
      std::find(impl_->http->config().symbols.begin(), impl_->http->config().symbols.end(),
                order.instrument_id.symbol) == impl_->http->config().symbols.end()) {
    impl_->emit(OrderRejected{order.client_order_id, "Binance order is unsupported or client is not ready", nowNs()});
    return;
  }
  try { impl_->enqueue(order); }
  catch (const std::exception&) {
    impl_->emit(OrderRejected{order.client_order_id, "Binance local command queue is full", nowNs()});
  }
}
void SpotExecutionClient::cancel(const CancelOrder& order) {
  if (!impl_->running.load()) {
    impl_->emit(OrderCancelRejected{order.client_order_id, "Binance client is stopped", nowNs()}); return;
  }
  try { impl_->enqueue(order); }
  catch (const std::exception&) {
    impl_->emit(OrderCancelRejected{order.client_order_id, "Binance local command queue is full", nowNs()});
  }
}
}  // namespace trading::binance
