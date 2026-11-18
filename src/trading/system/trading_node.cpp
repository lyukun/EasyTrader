#include "trading/system/trading_node.h"

#include <spdlog/spdlog.h>

#include <exception>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace trading {
namespace {
std::size_t validateConfig(const TradingNodeConfig& config) {
  if (config.io_threads == 0 || config.run_duration.count() < 0) {
    throw std::invalid_argument("invalid node runtime configuration");
  }
  std::unordered_set<std::string> names;
  for (const auto& entry : config.client_factories) {
    if (entry.name.empty() || !entry.factory || !names.insert(entry.name).second) {
      throw std::invalid_argument("client factories need unique names and non-null factories");
    }
  }
  return config.io_threads;
}
}  // namespace

TradingNodeConfig& TradingNodeConfig::addClientFactory(
    std::string name, std::shared_ptr<const ClientFactory> factory) {
  if (name.empty() || !factory) { throw std::invalid_argument("invalid client factory registration"); }
  for (const auto& entry : client_factories) {
    if (entry.name == name) { throw std::invalid_argument("duplicate client factory name"); }
  }
  client_factories.push_back({std::move(name), std::move(factory)});
  return *this;
}

TradingNode::TradingNode(TradingNodeConfig config)
    : config_(std::move(config)), io_executor_(validateConfig(config_)),
      event_loop_(config_.prioritize_events), kernel_(config_.risk, &event_loop_) {
  const ClientContext context{event_loop_, io_executor_};
  for (const auto& entry : config_.client_factories) {
    // Factories construct clients and metadata; only Node starts their workers.
    components_.push_back(entry.factory->create(context));
  }
  registerComponents();
}

void TradingNode::registerComponents() {
  std::unordered_set<InstrumentId> instruments;
  std::unordered_set<AccountId> accounts;
  std::unordered_set<std::string> data_ids;
  std::unordered_set<ExecutionClientId> execution_ids;
  std::unordered_set<Venue> venue_routes;
  bool default_route = false;
  for (const auto& component : components_) {
    for (const auto& instrument : component.instruments) {
      if (!instruments.insert(instrument.id).second) {
        throw std::invalid_argument("duplicate instrument definition in node factories");
      }
      kernel_.addInstrument(instrument);
    }
    for (const auto& account : component.accounts) {
      if (!accounts.insert(account.id).second) {
        throw std::invalid_argument("duplicate account definition in node factories");
      }
      kernel_.addAccount(account);
    }
    for (const auto& client : component.data_clients) {
      if (!client || client->clientId().empty() || !data_ids.insert(client->clientId()).second) {
        throw std::invalid_argument("data clients need unique, non-empty IDs");
      }
    }
    for (const auto& entry : component.execution_clients) {
      if (!entry.client || entry.client->clientId().empty() ||
          !execution_ids.insert(entry.client->clientId()).second) {
        throw std::invalid_argument("execution clients need unique, non-empty IDs");
      }
      if (entry.route_for_venue && !venue_routes.insert(entry.client->venue()).second) {
        throw std::invalid_argument("multiple execution clients claim the same venue route");
      }
      if (entry.default_route && std::exchange(default_route, true)) {
        throw std::invalid_argument("multiple default execution routes");
      }
    }
  }
  // Register after collecting every factory's definitions, allowing metadata and
  // execution clients to be supplied by different factories.
  std::unordered_set<InstrumentId> books;
  std::unordered_set<InstrumentId> limits;
  for (const auto& component : components_) {
    for (const auto& entry : component.execution_clients) {
      const auto* account = kernel_.cache().account(entry.client->accountId());
      if (!account || account->venue != entry.client->venue()) {
        throw std::invalid_argument("execution client needs an account on its venue");
      }
      kernel_.addExecutionClient(*entry.client, entry.route_for_venue, entry.default_route);
    }
    for (const auto& book : component.books) {
      if (!books.insert(book.instrument_id).second) {
        throw std::invalid_argument("duplicate order-book definition");
      }
      kernel_.addOrderBook(book.instrument_id, book.book_type);
    }
    for (const auto& limit : component.notional_limits) {
      if (!kernel_.cache().instrument(limit.instrument_id) || limit.value.raw() <= 0 ||
          !limits.insert(limit.instrument_id).second) {
        throw std::invalid_argument("invalid or duplicate notional limit");
      }
      if (!config_.risk.max_notional_per_order.contains(limit.instrument_id)) {
        kernel_.setMaxNotionalPerOrder(limit.instrument_id, limit.value);
      }
    }
  }
}

TradingNode::~TradingNode() {
  if (state_ != State::Stopped) {
    try { finishRun(); }
    catch (const std::exception& error) { spdlog::error("Node cleanup: {}", error.what()); }
    catch (...) { spdlog::error("Node cleanup failed"); }
  }
}

void TradingNode::run() { run(config_.run_duration); }

void TradingNode::run(std::chrono::milliseconds duration) {
  if (state_ != State::Ready) { throw std::logic_error("trading node can only be run once"); }
  if (duration.count() < 0 || duration > Scheduler::kMaxDelay) {
    throw std::invalid_argument("invalid node run duration");
  }
  state_ = State::Running;
  event_loop_.bind([this](RuntimeMessage message) { kernel_.dispatch(std::move(message)); });
  try {
    if (!stop_requested_.load()) { kernel_.trader().start(); }
    for (auto& component : components_) {
      for (auto& entry : component.execution_clients) {
        if (stop_requested_.load()) { break; }
        entry.client->start();
      }
    }
    for (auto& component : components_) {
      for (auto& client : component.data_clients) {
        if (stop_requested_.load()) { break; }
        client->start();
      }
    }
    if (!stop_requested_.load()) {
      if (duration.count() > 0) { event_loop_.scheduleAfter(duration, [this] { stop(); }); }
      event_loop_.run();
    }
  } catch (...) {
    const auto error = std::current_exception();
    try { finishRun(); } catch (...) {}
    std::rethrow_exception(error);
  }
  finishRun();
}

void TradingNode::stop() {
  stop_requested_.store(true);
  event_loop_.stop();
}

void TradingNode::finishRun() {
  if (state_ == State::Stopped) { return; }
  stop_requested_.store(true);
  std::exception_ptr failure;
  const auto attempt = [&](auto action) {
    try { action(); } catch (...) { if (!failure) { failure = std::current_exception(); } }
  };
  // Freeze new orders while retaining strategy callbacks for final venue events.
  attempt([&] { kernel_.setTradingState(TradingState::Halted); });
  attempt([&] { kernel_.stopAlgorithms(); });
  for (auto& component : components_) {
    for (auto& client : component.data_clients) { attempt([&] { client->requestStop(); }); }
    for (auto& entry : component.execution_clients) { attempt([&] { entry.client->requestStop(); }); }
  }
  for (auto& component : components_) {
    if (component.cancel_io) { attempt([&] { component.cancel_io(); }); }
  }
  for (auto& component : components_) {
    for (auto& client : component.data_clients) { attempt([&] { client->stop(); }); }
    for (auto& entry : component.execution_clients) { attempt([&] { entry.client->stop(); }); }
  }
  attempt([&] { io_executor_.join(); });
  attempt([&] { event_loop_.flush(); });
  attempt([&] { kernel_.trader().stop(); });
  state_ = State::Stopped;
  if (failure) { std::rethrow_exception(failure); }
}

std::size_t TradingNode::dataClientCount() const {
  std::size_t count = 0;
  for (const auto& component : components_) { count += component.data_clients.size(); }
  return count;
}
std::size_t TradingNode::executionClientCount() const {
  std::size_t count = 0;
  for (const auto& component : components_) { count += component.execution_clients.size(); }
  return count;
}
}  // namespace trading
