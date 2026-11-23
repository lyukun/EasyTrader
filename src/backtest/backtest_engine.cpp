#include "backtest/backtest_engine.h"

#include <stdexcept>
#include <type_traits>

namespace trading {
namespace {
RiskEngineConfig simulatedRisk(RiskEngineConfig config) {
  config.allow_simulated_market_orders = true;
  return config;
}
}  // namespace
BacktestEngine::BacktestEngine(SimulatedExchangeConfig config,
                               RiskEngineConfig risk)
    : kernel_(simulatedRisk(std::move(risk)), &clock_),
      exchange_(std::move(config), clock_, *this) {
  kernel_.addExecutionClient(exchange_, true, true);
  clock_.setAfterCallback([this] { drain(); });
}

BacktestEngine::~BacktestEngine() {
  if (state_ == State::Running) {
    try {
      shutdown();
    } catch (...) {
    }
  }
  clock_.clear();
}

void BacktestEngine::requireReady() const {
  if (state_ != State::Ready) {
    throw std::logic_error("backtest configuration is frozen");
  }
}

void BacktestEngine::addInstrument(Instrument instrument) {
  requireReady();
  exchange_.addInstrument(instrument);
  kernel_.addInstrument(instrument);
  kernel_.addOrderBook(instrument.id, BookType::L3Mbo);
}

void BacktestEngine::addAccount(Account account) {
  requireReady();
  if (account_added_ || account.id != exchange_.accountId() ||
      account.venue != exchange_.venue() || account.external_balances) {
    throw std::invalid_argument(
        "backtest requires one internally accounted simulated account");
  }
  kernel_.addAccount(std::move(account));
  account_added_ = true;
}

Strategy& BacktestEngine::addStrategy(std::unique_ptr<Strategy> strategy) {
  requireReady();
  return kernel_.trader().addStrategy(std::move(strategy));
}

bool BacktestEngine::send(RuntimeMessage event) {
  events_.push_back(std::move(event));
  return true;
}

void BacktestEngine::drain() {
  std::size_t count = 0;
  while (!events_.empty()) {
    if (++count > 1'000'000) {
      throw std::runtime_error("simulation events did not settle");
    }
    auto event = std::move(events_.front());
    events_.pop_front();
    if (std::holds_alternative<OrderFilled>(event)) {
      ++result_.fills;
    }
    kernel_.dispatch(std::move(event));
  }
}

void BacktestEngine::start(std::uint64_t start_ns) {
  requireReady();
  if (!account_added_) {
    throw std::logic_error("backtest account is missing");
  }
  clock_.advanceTo(start_ns);
  result_.start_ns = start_ns;
  state_ = State::Running;
  try {
    kernel_.trader().start();
  } catch (...) {
    abort();
    throw;
  }
}

void BacktestEngine::publishBook(const OrderBookDeltas& data) {
  kernel_.dispatch(data);
  if (kernel_.lastBookError()) {
    throw std::invalid_argument("backtest DataEngine rejected MBO group");
  }
  const auto* book = kernel_.cache().orderBook(data.instrument_id);
  const auto bid = book->bestBidPrice();
  const auto ask = book->bestAskPrice();
  if (bid && ask) {
    // Quotes update the shared portfolio's mark prices. L3 remains
    // authoritative.
    kernel_.dispatch(QuoteTick{data.instrument_id, *bid, *ask,
                               *book->quantityAtPrice(OrderSide::Buy, *bid),
                               *book->quantityAtPrice(OrderSide::Sell, *ask),
                               data.sequence, data.ts_event});
  }
}

void BacktestEngine::process(const BacktestData& data) {
  if (state_ != State::Running) {
    throw std::logic_error("backtest is not running");
  }
  try {
    const auto timestamp = replayTimestamp(data);
    if (timestamp < clock_.nowNs()) {
      throw std::invalid_argument("MBO replay timestamp went backwards");
    }
    // Pending commands and timers at this time precede the next market group.
    clock_.advanceTo(timestamp);
    std::visit(
        [this](const auto& event) {
          using T = std::decay_t<decltype(event)>;
          if (event.ts_event > event.ts_init) {
            throw std::invalid_argument(
                "MBO event timestamp exceeds receive timestamp");
          }
          if constexpr (std::is_same_v<T, OrderBookDeltas>) {
            exchange_.process(event);
            publishBook(event);
            exchange_.matchResting(event.instrument_id);
          } else if constexpr (std::is_same_v<T, MboExecution>) {
            auto [deltas, trade] = exchange_.process(event);
            publishBook(deltas);
            kernel_.dispatch(trade);
          } else {
            kernel_.dispatch(event);
          }
        },
        data);
    drain();
    clock_.advanceTo(
        timestamp);  // Settle zero-latency submissions from callbacks.
    ++result_.data_events;
    result_.end_ns = timestamp;
  } catch (...) {
    abort();
    throw;
  }
}

void BacktestEngine::abort() noexcept {
  state_ = State::Failed;
  clock_.clear();
  try {
    kernel_.stopAlgorithms();
  } catch (...) {
  }
  try {
    kernel_.trader().stop();
  } catch (...) {
  }
  events_.clear();
  clock_.clear();
}

void BacktestEngine::shutdown() {
  kernel_.stopAlgorithms();
  kernel_.trader().stop();
  // End-of-run cutoff cancels timers and pending commands, without reading
  // future data.
  clock_.clear();
  drain();
  exchange_.cancelAll();
  drain();
  for (const auto* order : kernel_.cache().ordersInflight()) {
    if (order->status == OrderStatus::Submitted) {
      kernel_.dispatch(
          OrderExpired{order->order.client_order_id, clock_.nowNs()});
    }
  }
  clock_.clear();
}

BacktestResult BacktestEngine::finish(std::optional<std::uint64_t> end_ns) {
  if (state_ != State::Running) {
    throw std::logic_error("backtest is not running");
  }
  try {
    if (end_ns) {
      clock_.advanceTo(*end_ns);
    }
    shutdown();
    result_.end_ns = clock_.nowNs();
    state_ = State::Finished;
    return result_;
  } catch (...) {
    abort();
    throw;
  }
}

BacktestResult BacktestEngine::run(BacktestDataSource& source,
                                   std::optional<std::uint64_t> end_ns) {
  requireReady();
  try {
    auto data = source.next();
    if (!data || (end_ns && replayTimestamp(*data) > *end_ns)) {
      start(end_ns.value_or(0));
      return finish();
    }
    start(replayTimestamp(*data));
    do {
      if (end_ns && replayTimestamp(*data) > *end_ns) {
        break;
      }
      process(*data);
      data = source.next();
    } while (data);
    return finish(end_ns);
  } catch (...) {
    if (state_ == State::Running) {
      try {
        shutdown();
      } catch (...) {
      }
    }
    abort();
    throw;
  }
}
}  // namespace trading
