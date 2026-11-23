#pragma once

#include <list>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include "backtest/backtest_clock.h"
#include "backtest/mbo_data.h"
#include "common/event_sink.h"
#include "execution/execution_client.h"
#include "model/instrument.h"

namespace trading {

struct SimulatedExchangeConfig {
  Venue venue{"SIM"};
  AccountId account_id{"SIM-001"};
  ExecutionClientId client_id{"SIM-EXEC"};
  std::uint64_t submit_latency_ns{0};
  std::uint64_t cancel_latency_ns{0};
  Decimal maker_fee_rate{};
  Decimal taker_fee_rate{};
};

class SimulatedExchange final : public ExecutionClient {
 public:
  SimulatedExchange(SimulatedExchangeConfig config, BacktestClock& clock,
                    EventSink& sink);
  SimulatedExchange(const SimulatedExchange&) = delete;
  SimulatedExchange& operator=(const SimulatedExchange&) = delete;
  const ExecutionClientId& clientId() const override {
    return config_.client_id;
  }
  const AccountId& accountId() const override { return config_.account_id; }
  const Venue& venue() const override { return config_.venue; }
  void addInstrument(const Instrument& instrument);
  void submit(const SubmitOrder& order) override;
  void cancel(const CancelOrder& order) override;
  void process(const OrderBookDeltas& data);
  // Returns the historical book change and informational trade for DataEngine.
  std::pair<OrderBookDeltas, TradeTick> process(const MboExecution& data);
  void matchResting(const InstrumentId& instrument_id);
  void cancelAll();
  std::size_t openOrderCount() const { return orders_.size(); }

 private:
  struct Entry {
    BookOrderId historical_id{0};
    ClientOrderId client_id;
    std::uint64_t historical_size{0};
    std::uint64_t consumed{0};
  };
  using Queue = std::list<Entry>;
  struct Level {
    Queue queue;
    std::uint64_t available{0};
    std::size_t own_count{0};
    std::optional<Queue::iterator> snapshot_tail;
  };
  using Levels = std::map<Price, Level>;
  struct Location {
    OrderSide side;
    Price price;
    Queue::iterator entry;
  };
  struct Book {
    Levels bids;
    Levels asks;
    std::unordered_map<BookOrderId, Location> historical;
    std::uint64_t sequence{0};
    bool initialized{false};
  };
  struct RestingOrder {
    SubmitOrder order;
    std::uint64_t leaves;
    Location location;
  };

  Levels& levels(Book& book, OrderSide side);
  void removeHistorical(Book& book, BookOrderId id);
  void apply(Book& book, const OrderBookDelta& delta, bool snapshot);
  void arrive(const SubmitOrder& order);
  void cancelNow(const ClientOrderId& id);
  void eraseOrder(const ClientOrderId& id);
  std::uint64_t match(Book& book, const SubmitOrder& order,
                      std::uint64_t leaves, bool execute, bool maker = false);
  void fill(const SubmitOrder& order, Price price, std::uint64_t quantity,
            bool maker);
  void emit(RuntimeMessage event);
  void validateSequence(const Book& book, std::uint64_t sequence,
                        bool snapshot) const;

  SimulatedExchangeConfig config_;
  BacktestClock& clock_;
  EventSink& sink_;
  std::unordered_map<InstrumentId, Instrument> instruments_;
  std::unordered_map<InstrumentId, Book> books_;
  std::unordered_map<ClientOrderId, RestingOrder> orders_;
  std::unordered_set<ClientOrderId> submitted_ids_;
  std::uint64_t fill_id_{0};
};
}  // namespace trading
