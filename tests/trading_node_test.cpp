#include <algorithm>
#include <chrono>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "trading/system/trading_node.h"

namespace {
using namespace trading;
using namespace std::chrono_literals;

void require(bool value, const std::string& message) {
  if (!value) { throw std::runtime_error(message); }
}
template <typename F>
void expectFailure(F action, const std::string& text) {
  try { action(); }
  catch (const std::exception& error) {
    require(std::string(error.what()).find(text) != std::string::npos, error.what());
    return;
  }
  throw std::runtime_error("expected failure: " + text);
}

struct Trace {
  std::vector<std::string> events;
  unsigned requested{0};
  unsigned clients{0};
  unsigned creations{0};
};

class TestData final : public DataClient {
 public:
  TestData(EventSink& sink, std::shared_ptr<Trace> trace, std::string name,
            InstrumentId instrument, bool fail_start, bool fail_stop)
      : sink_(sink), trace_(std::move(trace)), name_(std::move(name)), id_(std::move(instrument)),
        fail_start_(fail_start), fail_stop_(fail_stop) { ++trace_->clients; }
  const std::string& clientId() const override { return name_; }
  void start() override {
    trace_->events.push_back(name_ + ":start");
    if (fail_start_) { throw std::runtime_error("data start failed"); }
    sink_.send(QuoteTick{id_, Price::fromString("99"), Price::fromString("101"),
                         Quantity::fromString("10"), Quantity::fromString("10"), 1, 1});
  }
  void requestStop() override {
    if (!requested_) { requested_ = true; ++trace_->requested; trace_->events.push_back(name_ + ":request"); }
  }
  void stop() override {
    require(trace_->requested == trace_->clients, "joined a client before requesting all stops");
    trace_->events.push_back(name_ + ":stop");
    if (fail_stop_) { throw std::runtime_error("data stop failed"); }
  }
 private:
  EventSink& sink_;
  std::shared_ptr<Trace> trace_;
  std::string name_;
  InstrumentId id_;
  bool fail_start_, fail_stop_, requested_{false};
};

class TestExecution final : public ExecutionClient {
 public:
  TestExecution(EventSink& sink, std::shared_ptr<Trace> trace, std::string name, std::string venue)
      : sink_(sink), trace_(std::move(trace)), name_(std::move(name)), venue_(std::move(venue)),
        account_(venue_ + "-ACCOUNT") { ++trace_->clients; }
  const ExecutionClientId& clientId() const override { return name_; }
  const AccountId& accountId() const override { return account_; }
  const Venue& venue() const override { return venue_; }
  void start() override { trace_->events.push_back(name_ + ":start"); }
  void requestStop() override {
    if (!requested_) { requested_ = true; ++trace_->requested; trace_->events.push_back(name_ + ":request"); }
  }
  void stop() override {
    require(trace_->requested == trace_->clients, "execution stop preceded other stop requests");
    trace_->events.push_back(name_ + ":stop");
    for (const auto& order : orders_) {
      sink_.send(OrderFilled{order.client_order_id, "V-" + order.client_order_id, order.instrument_id,
          order.side, order.quantity, order.limit_price, "T-" + order.client_order_id, std::nullopt, 2});
    }
    orders_.clear();
  }
  void submit(const SubmitOrder& order) override {
    trace_->events.push_back(name_ + ":submit");
    orders_.push_back(order);
    sink_.send(OrderAccepted{order.client_order_id, "V-" + order.client_order_id, 1});
  }
 private:
  EventSink& sink_;
  std::shared_ptr<Trace> trace_;
  std::string name_, venue_, account_;
  bool requested_{false};
  std::vector<SubmitOrder> orders_;
};

class TestFactory final : public ClientFactory {
 public:
  TestFactory(std::shared_ptr<Trace> trace, std::string name)
      : trace(std::move(trace)), name(std::move(name)), venue(this->name) {}
  ClientComponents create(const ClientContext& context) const override {
    ++trace->creations;
    ClientComponents result;
    const InstrumentId id{name + "USD", venue};
    if (metadata) {
      result.instruments.push_back({id, name, "USD", 2, 2, Price::fromString("0.01"),
          Quantity::fromString("0.01"), Quantity::fromString("0.01"), Quantity::fromString("100")});
      result.notional_limits.push_back({id, Decimal::fromString("1000")});
      if (execution) {
        const auto cash = Money::fromString("1000", "USD");
        result.accounts.push_back({venue + "-ACCOUNT", venue, "USD", cash,
            AccountBalance::cash(cash), Money::zero("USD"), Money::zero("USD")});
      }
    }
    if (data) {
      result.data_clients.push_back(std::make_unique<TestData>(
          context.event_sink, trace, name + "-DATA", id, fail_start, fail_stop));
    }
    if (execution) {
      result.execution_clients.push_back({std::make_unique<TestExecution>(
          context.event_sink, trace, name + "-EXEC", venue), route, default_route});
    }
    result.cancel_io = [trace = trace, name = name] {
      require(trace->requested == trace->clients, "canceled I/O before stop requests");
      trace->events.push_back(name + ":cancel");
    };
    return result;
  }
  std::shared_ptr<Trace> trace;
  std::string name, venue;
  bool data{true}, execution{true}, metadata{true}, route{true}, default_route{false};
  bool fail_start{false}, fail_stop{false};
};

class SubmitStrategy final : public Strategy {
 public:
  explicit SubmitStrategy(std::shared_ptr<Trace> trace,
                          std::optional<ExecutionClientId> route = std::nullopt)
      : trace_(std::move(trace)), route_(std::move(route)) {}
  std::string_view id() const override { return "node-test"; }
  void start() override {
    trace_->events.push_back("strategy:start");
    subscribe<QuoteTick>([this](const auto& quote) {
      context().submitOrder({"ORDER-" + quote.instrument_id.venue, quote.instrument_id,
          OrderSide::Buy, Quantity::fromString("1"), quote.ask, StrategyId(id()), route_});
    });
    subscribe<OrderFilled>([this](const auto&) {
      require(!stopped_, "strategy stopped before final fills were drained");
      trace_->events.push_back("strategy:fill");
    });
  }
  void stop() override { stopped_ = true; trace_->events.push_back("strategy:stop"); }
 private:
  std::shared_ptr<Trace> trace_;
  std::optional<ExecutionClientId> route_;
  bool stopped_{false};
};

TradingNodeConfig twoFactories(const std::shared_ptr<Trace>& trace,
                                std::shared_ptr<TestFactory> second = {}) {
  TradingNodeConfig config;
  config.run_duration = 20ms;
  config.addClientFactory("A", std::make_shared<TestFactory>(trace, "A"));
  config.addClientFactory("B", second ? second : std::make_shared<TestFactory>(trace, "B"));
  return config;
}

void multiVenueLifecycle() {
  auto trace = std::make_shared<Trace>();
  TradingNode node(twoFactories(trace));
  require(node.dataClientCount() == 2 && node.executionClientCount() == 2, "factories not composed");
  node.addStrategy(std::make_unique<SubmitStrategy>(trace));
  node.run();
  for (const auto* venue : {"A", "B"}) {
    const auto* order = node.cache().order(std::string("ORDER-") + venue);
    require(order && order->status == OrderStatus::Filled &&
                order->execution_client_id == std::string(venue) + "-EXEC", "venue routing or final fill lost");
  }
  require(trace->events.back() == "strategy:stop", "strategy stopped before clients and ingress");
  require(std::count(trace->events.begin(), trace->events.end(), "strategy:fill") == 2, "shutdown did not drain fills");
  expectFailure([&] { node.run(); }, "only be run once");
}

void failureCleanup() {
  for (const bool fail_start : {true, false}) {
    auto trace = std::make_shared<Trace>();
    auto second = std::make_shared<TestFactory>(trace, "B");
    second->fail_start = fail_start;
    second->fail_stop = !fail_start;
    TradingNode node(twoFactories(trace, second));
    node.addStrategy(std::make_unique<SubmitStrategy>(trace));
    expectFailure([&] { node.run(); }, fail_start ? "data start failed" : "data stop failed");
    require(trace->requested == 4, "failure cleanup skipped a client");
    for (const auto* name : {"A-DATA:stop", "B-DATA:stop", "A-EXEC:stop", "B-EXEC:stop", "strategy:stop"}) {
      require(std::find(trace->events.begin(), trace->events.end(), name) != trace->events.end(), "cleanup incomplete");
    }
  }
}

void configurationValidation() {
  TradingNodeConfig config;
  expectFailure([&] { config.addClientFactory("", nullptr); }, "invalid client factory");
  auto trace = std::make_shared<Trace>();
  auto factory = std::make_shared<TestFactory>(trace, "A");
  config.addClientFactory("A", factory);
  expectFailure([&] { config.addClientFactory("A", factory); }, "duplicate client factory name");
  for (const bool conflict_venue : {true, false}) {
    auto state = std::make_shared<Trace>();
    auto first = std::make_shared<TestFactory>(state, "A");
    auto second = std::make_shared<TestFactory>(state, "B");
    if (conflict_venue) {
      second->venue = "A"; second->metadata = false; second->data = false;
    } else { first->default_route = true; second->default_route = true; }
    TradingNodeConfig invalid;
    invalid.addClientFactory("A", first).addClientFactory("B", second);
    expectFailure([&] { TradingNode node(invalid); }, conflict_venue ? "same venue route" : "default execution routes");
    require(state->events.empty(), "invalid configuration started I/O");
  }
}

void dataOnlyAndEarlyStop() {
  auto trace = std::make_shared<Trace>();
  auto factory = std::make_shared<TestFactory>(trace, "PUBLIC");
  factory->execution = false;
  TradingNodeConfig config;
  config.addClientFactory("PUBLIC", factory);
  config.run_duration = 20ms;
  {
    TradingNode node(config);
    unsigned quotes = 0;
    node.subscribe<QuoteTick>([&](const auto&) { ++quotes; });
    node.run();
    require(quotes == 1 && node.executionClientCount() == 0, "data-only node required an execution client");
  }
  // Reuse immutable configuration: factories must create fresh clients on each build.
  trace->clients = 0; trace->requested = 0; trace->events.clear();
  {
    TradingNode node(config);
    node.stop();
    node.run();
    require(std::find(trace->events.begin(), trace->events.end(), "PUBLIC-DATA:start") == trace->events.end(),
            "early stop still started producers");
  }
  require(trace->creations == 2, "factory instances were reused instead of rebuilt");
}

void centralRiskConfiguration() {
  auto trace = std::make_shared<Trace>();
  TradingNodeConfig config;
  config.run_duration = 20ms;
  config.addClientFactory("A", std::make_shared<TestFactory>(trace, "A"));
  config.risk.max_notional_per_order.emplace(InstrumentId{"AUSD", "A"}, Decimal::fromString("50"));
  TradingNode node(config);
  node.addStrategy(std::make_unique<SubmitStrategy>(trace));
  node.run();
  require(node.cache().order("ORDER-A")->status == OrderStatus::Denied,
          "factory limit overwrote central risk configuration");
}

void explicitExecutionRoute() {
  auto trace = std::make_shared<Trace>();
  auto secondary = std::make_shared<TestFactory>(trace, "B");
  secondary->venue = "A";
  secondary->data = false;
  secondary->metadata = false;
  secondary->route = false;
  TradingNode node(twoFactories(trace, secondary));
  require(node.dataClientCount() == 1 && node.executionClientCount() == 2, "secondary client was not registered");
  node.addStrategy(std::make_unique<SubmitStrategy>(trace, ExecutionClientId{"B-EXEC"}));
  node.run();
  const auto* order = node.cache().order("ORDER-A");
  require(order && order->status == OrderStatus::Filled && order->execution_client_id == "B-EXEC",
          "explicit execution client did not override the venue route");
}
}  // namespace

int main() {
  try {
    multiVenueLifecycle();
    failureCleanup();
    configurationValidation();
    dataOnlyAndEarlyStop();
    centralRiskConfiguration();
    explicitExecutionRoute();
    std::cout << "TRADING_NODE_TESTS_PASSED\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
