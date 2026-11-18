#pragma once

#include <folly/executors/CPUThreadPoolExecutor.h>

#include <atomic>
#include <chrono>
#include <utility>

#include "trading/common/event_sink.h"
#include "trading/execution/execution_client.h"
#include "trading/system/client_factory.h"

namespace trading {

class FakeMarketDataClient : public DataClient {
 public:
  FakeMarketDataClient(EventSink& event_sink,
                       folly::CPUThreadPoolExecutor& executor,
                       std::size_t ticks = 5,
                       std::chrono::milliseconds interval = std::chrono::milliseconds(50))
      : event_sink_(event_sink), executor_(executor), ticks_(ticks), interval_(interval) {}

  const std::string& clientId() const override { return client_id_; }
  void start() override { start(ticks_, interval_); }

  void start(std::size_t ticks, std::chrono::milliseconds interval =
                                    std::chrono::milliseconds(50));
  void requestStop() override { running_.store(false); }
  void stop() override { requestStop(); }

 private:
  EventSink& event_sink_;
  folly::CPUThreadPoolExecutor& executor_;
  std::atomic<bool> running_{false};
  std::size_t ticks_;
  std::chrono::milliseconds interval_;
  std::string client_id_{"SIM-DATA"};
};

struct FakeClientConfig {
  std::size_t market_data_ticks{5};
  std::chrono::milliseconds market_data_interval{50};
  Decimal max_notional{Decimal::fromString("10000")};
};

class FakeClientFactory final : public ClientFactory {
 public:
  explicit FakeClientFactory(FakeClientConfig config = {}) : config_(std::move(config)) {}
  ClientComponents create(const ClientContext& context) const override;
 private:
  FakeClientConfig config_;
};

struct TradingNodeConfig;
TradingNodeConfig makeFakeNodeConfig(FakeClientConfig clients = {},
                                     std::chrono::milliseconds duration = std::chrono::milliseconds(500));

class FakeExecutionClient : public ExecutionClient {
 public:
  FakeExecutionClient(EventSink& event_sink,
                      folly::CPUThreadPoolExecutor& executor,
                      ExecutionClientId client_id = "SIM-EXEC",
                      AccountId account_id = "SIM-001", Venue venue = "SIM")
      : event_sink_(event_sink),
        executor_(executor),
        client_id_(std::move(client_id)),
        account_id_(std::move(account_id)),
        venue_(std::move(venue)) {}

  const ExecutionClientId& clientId() const override { return client_id_; }
  const AccountId& accountId() const override { return account_id_; }
  const Venue& venue() const override { return venue_; }
  void submit(const SubmitOrder& order) override;

 private:
  EventSink& event_sink_;
  folly::CPUThreadPoolExecutor& executor_;
  ExecutionClientId client_id_;
  AccountId account_id_;
  Venue venue_;
};

}  // namespace trading
