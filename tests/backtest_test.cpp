#include <chrono>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string_view>

#include "backtest/backtest_engine.h"

namespace {
using namespace trading;
const InstrumentId kId{"BTC-USD", "SIM"};
Price p(std::string_view value) { return Price::fromString(value); }
Quantity q(std::string_view value) { return Quantity::fromString(value); }
void require(bool value, std::string_view message) {
  if (!value) {
    throw std::runtime_error(std::string(message));
  }
}
template <typename F>
void throws(F&& function, std::string_view message) {
  bool caught = false;
  try {
    function();
  } catch (const std::exception&) {
    caught = true;
  }
  require(caught, message);
}
Instrument instrument(InstrumentId id = kId) {
  return Instrument{id,        "BTC",  "USD",  2,           0,
                    p("0.01"), q("1"), q("1"), q("1000000")};
}
Account account() {
  const auto cash = Money::fromString("1000000", "USD");
  return Account{"SIM-001",
                 "SIM",
                 "USD",
                 cash,
                 AccountBalance::cash(cash),
                 Money::zero("USD"),
                 Money::zero("USD")};
}
OrderBookDelta delta(BookAction action, OrderSide side, std::string_view price,
                     std::string_view size, BookOrderId id,
                     std::uint64_t sequence, std::uint64_t time,
                     std::uint8_t flags = kBookFlagLast) {
  return {kId,  action, BookOrder{side, p(price), q(size), id}, flags, sequence,
          time, time};
}
OrderBookDeltas snapshot(std::uint64_t time = 1000,
                         std::uint64_t sequence = 1) {
  return {kId,
          {delta(BookAction::Clear, OrderSide::Buy, "0", "0", 0, sequence, time,
                 kBookFlagSnapshot),
           delta(BookAction::Add, OrderSide::Buy, "100", "5", 1, sequence, time,
                 kBookFlagSnapshot),
           delta(BookAction::Add, OrderSide::Sell, "102", "5", 2, sequence,
                 time, kBookFlagSnapshot | kBookFlagLast)},
          sequence,
          time,
          time};
}
struct Fixture {
  BacktestEngine engine;
  explicit Fixture(SimulatedExchangeConfig config = {})
      : engine(std::move(config)) {
    engine.addInstrument(instrument());
    engine.addAccount(account());
    engine.start(1000);
    engine.process(snapshot());
  }
  void change(BookAction action, OrderSide side, std::string_view price,
              std::string_view size, BookOrderId id, std::uint64_t sequence,
              std::uint64_t time) {
    engine.process(
        OrderBookDeltas{kId,
                        {delta(action, side, price, size, id, sequence, time)},
                        sequence,
                        time,
                        time});
  }
  void execute(BookOrderId id, std::string_view size, std::uint64_t sequence,
               std::uint64_t time) {
    engine.process(MboExecution{kId, id, q(size),
                                "H-" + std::to_string(sequence), sequence, time,
                                time});
  }
  void submit(std::string id, std::string_view size, std::string_view price,
              TimeInForce tif = TimeInForce::Gtc,
              OrderType type = OrderType::Limit,
              OrderSide side = OrderSide::Buy) {
    SubmitOrder order{id, kId, side, q(size), p(price)};
    order.time_in_force = tif;
    order.order_type = type;
    order.ts_init = engine.clock().nowNs();
    engine.kernel().submitOrder(order);
    engine.clock().advanceTo(engine.clock().nowNs());
  }
  const OrderState& order(const std::string& id) const {
    const auto* state = engine.kernel().cache().order(id);
    require(state != nullptr, "missing order");
    return *state;
  }
};

void testClock() {
  BacktestClock clock;
  std::vector<int> calls;
  clock.scheduleAfterNs(10, [&] {
    calls.push_back(1);
    clock.scheduleAfterNs(0, [&] { calls.push_back(3); });
  });
  clock.scheduleAfterNs(10, [&] { calls.push_back(2); });
  const auto cancel = clock.scheduleAfterNs(5, [&] { calls.push_back(0); });
  clock.cancel(cancel);
  clock.advanceTo(10);
  require(calls == std::vector<int>({1, 2, 3}),
          "equal-time callbacks are not stable");
  throws([&] { clock.advanceTo(9); }, "clock accepted time reversal");
  throws([&] { clock.scheduleAfter(std::chrono::milliseconds(-1), [] {}); },
         "negative delay accepted");
  throws([&] { clock.scheduleAfterNs(UINT64_MAX, [] {}); },
         "timer overflow accepted");
}

void testFifoAndPartialFills() {
  SimulatedExchangeConfig config;
  config.maker_fee_rate = Decimal::fromString("0.001");
  Fixture f(config);
  f.submit("FIRST", "2", "100");
  f.submit("SECOND", "2", "100");
  f.change(BookAction::Add, OrderSide::Buy, "100", "4", 3, 2, 1100);
  f.execute(1, "5", 3, 1200);
  require(f.order("FIRST").filled_quantity.isZero(),
          "order filled while queue-ahead executed");
  f.execute(3, "3", 4, 1300);
  require(f.order("FIRST").status == OrderStatus::Filled &&
              f.order("SECOND").filled_quantity == q("1"),
          "FIFO or shared execution budget failed");
  f.execute(3, "1", 5, 1400);
  require(f.order("SECOND").status == OrderStatus::Filled,
          "partial maker remainder did not fill");
  require(f.engine.kernel().portfolio().position("SIM-001", kId) ==
              Decimal::fromString("4"),
          "maker fills did not update position");
  require(f.engine.kernel().cache().account("SIM-001")->fees ==
              Money::fromString("0.4", "USD"),
          "maker fees were not accounted");
  require(
      f.engine.kernel().cache().orderBook(kId)->bestBidPrice() == std::nullopt,
      "execution did not update historical book");
  require(f.engine.finish().fills == 3, "result fill count is wrong");
}

void testCancelIsNotExecution() {
  Fixture f;
  f.submit("BID", "2", "100");
  f.change(BookAction::Add, OrderSide::Buy, "100", "4", 3, 2, 1100);
  f.change(BookAction::Delete, OrderSide::Buy, "0", "0", 1, 3, 1200);
  f.change(BookAction::Update, OrderSide::Buy, "100", "2", 3, 4, 1300);
  require(f.order("BID").filled_quantity.isZero(),
          "cancel or size reduction generated a fill");
  f.execute(3, "2", 5, 1400);
  require(f.order("BID").status == OrderStatus::Filled,
          "cancel did not advance queue position");
  f.engine.finish();
}

void testSweepAndFok() {
  SimulatedExchangeConfig config;
  config.taker_fee_rate = Decimal::fromString("0.001");
  Fixture f(config);
  f.change(BookAction::Add, OrderSide::Sell, "103", "3", 3, 2, 1100);
  f.submit("FOK", "9", "103", TimeInForce::Fok);
  require(f.order("FOK").status == OrderStatus::Canceled &&
              f.order("FOK").filled_quantity.isZero(),
          "FOK consumed partial liquidity");
  f.submit("SWEEP", "7", "103", TimeInForce::Ioc);
  require(
      f.order("SWEEP").status == OrderStatus::Filled &&
          f.order("SWEEP").average_price ==
              Price::fromRaw((5LL * p("102").raw() + 2LL * p("103").raw()) / 7),
      "taker did not sweep in price order");
  f.submit("REMAINDER", "3", "103", TimeInForce::Ioc);
  require(f.order("REMAINDER").filled_quantity == q("1") &&
              f.order("REMAINDER").status == OrderStatus::Canceled,
          "taker reused consumed liquidity or IOC rested");
  f.submit("EMPTY", "1", "103", TimeInForce::Fok);
  require(f.order("EMPTY").status == OrderStatus::Canceled,
          "FOK ignored shadow consumption");
  require(f.engine.kernel().cache().orderBook(kId)->quantityAtPrice(
              OrderSide::Sell, p("102")) == q("5"),
          "simulated fills changed historical public book");
  require(f.engine.kernel().cache().account("SIM-001")->fees ==
              Money::fromString("0.819", "USD"),
          "taker fees are wrong");
  f.engine.finish();
}

void testResizeConsumptionAndPriority() {
  Fixture f;
  f.submit("TAKE", "3", "102", TimeInForce::Ioc);
  f.change(BookAction::Update, OrderSide::Sell, "102", "6", 2, 2, 1100);
  f.submit("TAKE2", "4", "102", TimeInForce::Ioc);
  require(f.order("TAKE2").filled_quantity == q("3"),
          "size increase restored consumed liquidity");
  f.submit("BID", "2", "100");
  f.change(BookAction::Update, OrderSide::Buy, "100", "6", 1, 3, 1200);
  f.execute(1, "1", 4, 1300);
  require(f.order("BID").filled_quantity == q("1"),
          "size increase did not lose exchange priority");
  f.engine.finish();
}

void testMarketAndSellSweep() {
  Fixture f;
  f.change(BookAction::Add, OrderSide::Sell, "103", "3", 3, 2, 1100);
  f.submit("MARKET", "10", "0", TimeInForce::Gtc, OrderType::Market);
  require(f.order("MARKET").filled_quantity == q("8") &&
              f.order("MARKET").status == OrderStatus::Canceled,
          "market did not sweep or its remainder rested");
  f.change(BookAction::Add, OrderSide::Buy, "99", "3", 4, 3, 1200);
  f.submit("SELL", "8", "99", TimeInForce::Ioc, OrderType::Limit,
           OrderSide::Sell);
  require(f.order("SELL").status == OrderStatus::Filled &&
              f.order("SELL").average_price == p("99.625"),
          "sell sweep did not use descending price order");
  require(f.engine.kernel().portfolio().position("SIM-001", kId).raw() == 0,
          "sell sweep did not close position");
  f.engine.finish();
}

void testLatencyAndCancelRace() {
  SimulatedExchangeConfig config;
  config.submit_latency_ns = 100;
  config.cancel_latency_ns = 50;
  Fixture f(config);
  f.submit("BID", "2", "100");
  require(f.order("BID").status == OrderStatus::Submitted,
          "submission bypassed latency");
  f.change(BookAction::Add, OrderSide::Buy, "100", "4", 3, 2, 1050);
  f.execute(1, "5", 3, 1100);
  require(f.order("BID").status == OrderStatus::Accepted &&
              f.order("BID").ts_accepted == 1100,
          "latency did not use virtual nanoseconds");
  f.execute(3, "1", 4, 1120);
  require(f.order("BID").filled_quantity.isZero(),
          "order jumped ahead of earlier liquidity during latency");
  f.change(BookAction::Add, OrderSide::Buy, "100", "3", 4, 5, 1130);
  f.change(BookAction::Delete, OrderSide::Buy, "0", "0", 3, 6, 1140);
  f.engine.kernel().cancelOrder(CancelOrder{"BID"});
  f.execute(4, "1", 7, 1160);
  require(f.order("BID").filled_quantity == q("1"),
          "pending cancellation blocked a valid fill");
  f.execute(4, "1", 8, 1190);
  require(f.order("BID").status == OrderStatus::Canceled &&
              f.order("BID").filled_quantity == q("1"),
          "equal-time cancel did not precede later market event");
  f.engine.finish();
}

void testSnapshotRebaseAndInformationalTrade() {
  Fixture f;
  f.submit("BID", "1", "100");
  f.engine.process(TradeTick{kId, p("100"), q("100"), AggressorSide::Seller,
                             "T", 2, 1100, 1100});
  require(f.order("BID").filled_quantity.isZero(),
          "informational trade matched a second time");
  f.engine.process(snapshot(1200, 1));
  f.execute(1, "5", 2, 1300);
  require(f.order("BID").filled_quantity.isZero(),
          "snapshot did not rebase own order behind liquidity");
  f.change(BookAction::Add, OrderSide::Buy, "100", "1", 3, 3, 1400);
  f.execute(3, "1", 4, 1500);
  require(f.order("BID").status == OrderStatus::Filled,
          "snapshot lost own resting order");
  f.engine.finish();
}

void testCrossingRestingAndNoSelfMatch() {
  SimulatedExchangeConfig config;
  config.maker_fee_rate = Decimal::fromString("0.001");
  config.taker_fee_rate = Decimal::fromString("0.002");
  Fixture f(config);
  f.submit("BID", "2", "101");
  f.change(BookAction::Add, OrderSide::Sell, "101", "1", 3, 2, 1100);
  require(f.order("BID").filled_quantity == q("1") &&
              f.order("BID").fees == Money::fromString("0.101", "USD"),
          "resting crossing order did not receive maker fill");
  f.submit("ASK", "1", "101", TimeInForce::Gtc, OrderType::Limit,
           OrderSide::Sell);
  require(f.order("ASK").filled_quantity.isZero(),
          "simulated orders matched each other");
  f.change(BookAction::Delete, OrderSide::Buy, "0", "0", 1, 3, 1200);
  f.engine.process(TradeTick{kId, p("98"), q("1"), AggressorSide::Seller,
                             "MARK", 4, 1300, 1300});
  require(f.engine.kernel().portfolio().unrealizedPnl("SIM-001", kId) ==
              Money::fromString("-3", "USD"),
          "one-sided book kept a stale bid valuation");
  f.engine.finish();
}

void testFinishCutoff() {
  SimulatedExchangeConfig config;
  config.submit_latency_ns = 1000;
  Fixture f(config);
  f.submit("LATE", "2", "102");
  const auto result = f.engine.finish(1100);
  require(f.order("LATE").status == OrderStatus::Expired && result.fills == 0,
          "end cutoff left submitted order inflight or advanced past horizon");
  require(f.engine.kernel().cache().ordersOpen().empty() &&
              f.engine.kernel().cache().ordersInflight().empty(),
          "finish leaked open orders");
  throws([&] { f.engine.process(snapshot(2000)); },
         "finished engine accepted data");
  throws([&] { f.engine.start(2000); }, "one-shot engine restarted");
}

void testValidation() {
  {
    Fixture f;
    f.change(BookAction::Update, OrderSide::Buy, "100", "4", 1, 2, 1100);
    throws([&] { f.engine.process(snapshot(1200, 1)); },
           "replacement snapshot decreased sequence");
  }
  {
    Fixture f;
    throws([&] { f.execute(999, "1", 2, 1100); },
           "unknown execution ID accepted");
    throws([&] { f.engine.process(snapshot(1200)); },
           "failed engine accepted more data");
  }
  {
    Fixture f;
    throws(
        [&] {
          f.change(BookAction::Add, OrderSide::Buy, "100", "1", 1, 2, 1100);
        },
        "duplicate historical Add accepted");
  }
  {
    Fixture f;
    throws(
        [&] {
          f.change(BookAction::Update, OrderSide::Buy, "100", "1", 1, 1, 1100);
        },
        "duplicate sequence accepted");
  }
  {
    Fixture f;
    throws([&] { f.engine.process(snapshot(900)); },
           "replay accepted decreasing receive timestamps");
  }
  {
    BacktestEngine engine;
    engine.addInstrument(instrument());
    engine.addAccount(account());
    engine.start(0);
    throws(
        [&] {
          engine.process(OrderBookDeltas{
              kId,
              {delta(BookAction::Add, OrderSide::Buy, "100", "1", 1, 1, 1000)},
              1,
              1000,
              1000});
        },
        "incremental replay started without snapshot");
  }
  {
    Fixture f;
    auto data = snapshot(1100, 2);
    data.deltas.back().order.price = p("99");
    throws([&] { f.engine.process(data); },
           "crossed historical snapshot accepted");
  }
}

void testBookCopyAndAggregation() {
  OrderBook original(kId, BookType::L3Mbo);
  original.applyDeltas(snapshot());
  OrderBook copied = original;
  copied.applyDelta(
      delta(BookAction::Update, OrderSide::Buy, "100", "2", 1, 2, 1100));
  require(copied.quantityAtPrice(OrderSide::Buy, p("100")) == q("2") &&
              original.quantityAtPrice(OrderSide::Buy, p("100")) == q("5"),
          "copied MBO index points into source book");
  OrderBook assigned(kId, BookType::L3Mbo);
  assigned = copied;
  assigned.applyDelta(
      delta(BookAction::Delete, OrderSide::Buy, "0", "0", 1, 3, 1200));
  require(!assigned.bestBidPrice() && copied.bestBidPrice() == p("100"),
          "copy assignment index is invalid");
}

class CsvStrategy final : public Strategy {
 public:
  explicit CsvStrategy(BacktestClock& clock) : clock_(clock) {}
  std::string_view id() const override { return "csv-strategy"; }
  void start() override {
    subscribe<QuoteTick>([this](const auto& quote) {
      if (submitted_) {
        return;
      }
      submitted_ = true;
      SubmitOrder order{"CSV-BID", kId,       OrderSide::Buy,
                        q("2"),    quote.bid, std::string(id())};
      order.ts_init = clock_.nowNs();
      context().submitOrder(order);
    });
    subscribe<OrderFilled>([this](const auto& fill) {
      require(context().cache().order(fill.client_order_id)->filled_quantity >=
                  fill.quantity,
              "strategy saw fill before cache update");
      // A cancellation triggered by a fill must not reenter the matching queue.
      if (fill.quantity == q("1") &&
          context().cache().order(fill.client_order_id)->status !=
              OrderStatus::Filled) {
        context().cancelOrder({fill.client_order_id});
      }
    });
  }
  void stop() override { stopped = true; }
  bool stopped{false};

 private:
  BacktestClock& clock_;
  bool submitted_{false};
};

void testCsvAndStrategyReentrancy() {
  std::ifstream input("examples/data/mbo.csv");
  MboCsvDataSource source(input);
  BacktestEngine engine;
  engine.addInstrument(instrument());
  engine.addAccount(account());
  auto strategy = std::make_unique<CsvStrategy>(engine.clock());
  auto* saved = strategy.get();
  engine.addStrategy(std::move(strategy));
  const auto result = engine.run(source);
  require(result.data_events == 5 && result.fills == 1 && saved->stopped,
          "streamed CSV strategy lifecycle or reentrant cancellation failed");
  const auto* state = engine.kernel().cache().order("CSV-BID");
  require(state->filled_quantity == q("1") &&
              state->status == OrderStatus::Canceled,
          "fill-triggered cancellation failed");
  std::istringstream bad_header("wrong\n");
  throws([&] { MboCsvDataSource bad(bad_header); },
         "invalid CSV header accepted");
  std::ifstream sample("examples/data/mbo.csv");
  std::string header;
  std::getline(sample, header);
  std::istringstream incomplete(header +
                                "\n1000,1000,1,BTC-USD,SIM,A,B,100,1,1,0,\n");
  MboCsvDataSource bad(incomplete);
  throws([&] { bad.next(); }, "unterminated CSV group accepted");
  std::istringstream empty(header + "\n");
  MboCsvDataSource empty_source(empty);
  BacktestEngine empty_engine;
  empty_engine.addAccount(account());
  require(empty_engine.run(empty_source).data_events == 0,
          "empty stream failed");
}

void testAlgorithmsUseVirtualTime() {
  Fixture f;
  SubmitOrder order{"TWAP", kId, OrderSide::Buy, q("3"), p("102")};
  order.ts_init = 1000;
  order.time_in_force = TimeInForce::Ioc;
  order.exec_algorithm_id = "TWAP";
  order.twap =
      TwapConfig{std::chrono::milliseconds(3), std::chrono::milliseconds(1)};
  f.engine.kernel().submitOrder(order);
  const auto result = f.engine.finish(3'001'000);
  require(
      result.fills == 3 && f.engine.kernel().portfolio().position(
                               "SIM-001", kId) == Decimal::fromString("3"),
      "TWAP used wall-clock time or failed to settle timer-generated orders");
}

void benchmark(std::uint64_t count) {
  Fixture f;
  auto initial = snapshot(1100, 2);
  initial.deltas.back().flags = kBookFlagSnapshot;
  for (std::uint64_t i = 0; i < 10000; ++i) {
    initial.deltas.push_back(delta(BookAction::Add, OrderSide::Buy, "100", "1",
                                   i + 100, 2, 1100, kBookFlagSnapshot));
  }
  initial.deltas.back().flags |= kBookFlagLast;
  f.engine.process(initial);
  auto data = OrderBookDeltas{
      kId,
      {delta(BookAction::Update, OrderSide::Buy, "100", "1", 100, 3, 1200)},
      3,
      1200,
      1200};
  const auto start = std::chrono::steady_clock::now();
  for (std::uint64_t i = 0; i < count; ++i) {
    data.sequence = 3 + i;
    data.ts_event = data.ts_init = 1200 + i;
    auto& event = data.deltas.front();
    event.sequence = data.sequence;
    event.ts_event = event.ts_init = data.ts_init;
    event.order.order_id = 100 + i % 10000;
    event.order.size = q(i % 2 == 0 ? "1" : "2");
    f.engine.process(data);
  }
  const auto seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
          .count();
  f.engine.finish();
  std::cout << "MBO replay: " << count << " groups, 10000 same-price orders, "
            << seconds << " seconds, "
            << static_cast<std::uint64_t>(count / seconds) << " groups/s\n";
}
}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc > 1 && std::string_view(argv[1]) == "--benchmark") {
      benchmark(argc > 2 ? std::stoull(argv[2]) : 1000000);
      return 0;
    }
    testClock();
    testFifoAndPartialFills();
    testCancelIsNotExecution();
    testSweepAndFok();
    testResizeConsumptionAndPriority();
    testMarketAndSellSweep();
    testLatencyAndCancelRace();
    testSnapshotRebaseAndInformationalTrade();
    testCrossingRestingAndNoSelfMatch();
    testFinishCutoff();
    testValidation();
    testBookCopyAndAggregation();
    testCsvAndStrategyReentrancy();
    testAlgorithmsUseVirtualTime();
    std::cout << "backtest_test passed (14 scenarios)\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "backtest_test: " << error.what() << '\n';
    return 1;
  }
}
