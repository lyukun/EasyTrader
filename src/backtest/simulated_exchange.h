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
    // 历史挂单 ID；0 表示策略的模拟挂单。
    BookOrderId historical_id{0};
    // 策略挂单 ID；历史挂单的此字段为空。
    ClientOrderId client_id;
    // 历史行情中该挂单的剩余量（Quantity::raw() 单位）；模拟挂单为 0，
    // 其剩余量保存在 RestingOrder::leaves。
    std::uint64_t historical_size{0};
    // 已被策略模拟成交消耗、但尚未被历史更新抵扣的量（同上单位）。
    // 此历史挂单可供模拟撮合的量为 historical_size - consumed。
    std::uint64_t consumed{0};
  };
  using Queue = std::list<Entry>;
  struct Level {
    // 同一买卖方向、同一价格的挂单优先级队列，混合历史与策略挂单。
    Queue queue;
    // 本档历史挂单可供模拟撮合的总量：sum(historical_size - consumed)。
    // 不包含策略挂单的剩余量，单位为 Quantity::raw()。
    std::uint64_t available{0};
    // 本档仍在排队的策略挂单数量，用于跳过无需撮合策略单的队列。
    std::size_t own_count{0};
    // 重建快照时，本档最后插入的历史挂单位置；后续快照挂单插在其后，
    // 保持快照顺序，并排在已有策略挂单之前。Clear 时重置。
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
