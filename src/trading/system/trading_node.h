#pragma once

#include <folly/executors/CPUThreadPoolExecutor.h>

#include <chrono>
#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <utility>
#include <vector>
#include <string>
#include <stdexcept>

#include "trading/common/live_event_loop.h"
#include "trading/system/client_factory.h"
#include "trading/system/trading_kernel.h"

namespace trading {

struct TradingNodeConfig {
  std::size_t io_threads{3};
  // Zero runs until stop(). FIFO preserves event order across all live clients.
  std::chrono::milliseconds run_duration{0};
  bool prioritize_events{false};
  RiskEngineConfig risk{};
  struct FactoryRegistration {
    std::string name;
    std::shared_ptr<const ClientFactory> factory;
  };
  std::vector<FactoryRegistration> client_factories{};

  TradingNodeConfig& addClientFactory(std::string name,
                                      std::shared_ptr<const ClientFactory> factory);
};

class TradingNode {
 public:
  explicit TradingNode(TradingNodeConfig config = {});
  ~TradingNode();

  Strategy& addStrategy(std::unique_ptr<Strategy> strategy) {
    if (state_ != State::Ready) { throw std::logic_error("node has already started"); }
    return kernel_.trader().addStrategy(std::move(strategy));
  }

  template <typename T>
  void subscribe(std::function<void(const T&)> handler) {
    kernel_.messageBus().subscribe<T>(std::move(handler));
  }

  const Cache& cache() const { return kernel_.cache(); }
  const Portfolio& portfolio() const { return kernel_.portfolio(); }
  const Trader& trader() const { return kernel_.trader(); }
  const TwapExecutionState* twapExecution(const ClientOrderId& id) const {
    return kernel_.twapExecution(id);
  }
  const VwapExecutionState* vwapExecution(const ClientOrderId& id) const {
    return kernel_.vwapExecution(id);
  }

  void run();
  void run(std::chrono::milliseconds duration);
  void stop();
  std::size_t dataClientCount() const;
  std::size_t executionClientCount() const;

 private:
  enum class State { Ready, Running, Stopped };

  void finishRun();
  void registerComponents();

  TradingNodeConfig config_;
  folly::CPUThreadPoolExecutor io_executor_;
  LiveEventLoop event_loop_;
  // Kernel holds non-owning execution routes; destroy it before client components.
  std::vector<ClientComponents> components_;
  TradingKernel kernel_;
  State state_{State::Ready};
  std::atomic<bool> stop_requested_{false};
};

}  // namespace trading
