#pragma once

#include <deque>

#include "backtest/data_source.h"
#include "backtest/simulated_exchange.h"
#include "system/trading_kernel.h"

namespace trading {

struct BacktestResult {
  std::uint64_t start_ns{0};
  std::uint64_t end_ns{0};
  std::uint64_t data_events{0};
  std::uint64_t fills{0};
};

// One engine owns one deterministic run. process() supports incremental
// streams.
class BacktestEngine final : public EventSink {
 public:
  explicit BacktestEngine(SimulatedExchangeConfig config = {},
                          RiskEngineConfig risk = {});
  ~BacktestEngine();
  BacktestEngine(const BacktestEngine&) = delete;
  BacktestEngine& operator=(const BacktestEngine&) = delete;
  TradingKernel& kernel() { return kernel_; }
  const TradingKernel& kernel() const { return kernel_; }
  BacktestClock& clock() { return clock_; }
  void addInstrument(Instrument instrument);
  void addAccount(Account account);
  Strategy& addStrategy(std::unique_ptr<Strategy> strategy);
  void start(std::uint64_t start_ns);
  void process(const BacktestData& data);
  BacktestResult finish(std::optional<std::uint64_t> end_ns = std::nullopt);
  BacktestResult run(BacktestDataSource& source,
                     std::optional<std::uint64_t> end_ns = std::nullopt);
  bool send(RuntimeMessage event) override;

 private:
  enum class State { Ready, Running, Finished, Failed };
  void requireReady() const;
  void drain();
  void publishBook(const OrderBookDeltas& data);
  void shutdown();
  void abort() noexcept;

  BacktestClock clock_;
  TradingKernel kernel_;
  SimulatedExchange exchange_;
  std::deque<RuntimeMessage> events_;
  State state_{State::Ready};
  BacktestResult result_;
  bool account_added_{false};
};
}  // namespace trading
