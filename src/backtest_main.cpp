#include <fstream>
#include <iostream>
#include <memory>

#include "backtest/backtest_engine.h"

namespace {
class PassiveStrategy final : public trading::Strategy {
 public:
  explicit PassiveStrategy(trading::InstrumentId id)
      : instrument_id_(std::move(id)) {}
  std::string_view id() const override { return "mbo-passive-demo"; }
  void start() override {
    subscribe<trading::QuoteTick>([this](const auto& quote) {
      if (submitted_ || quote.instrument_id != instrument_id_) {
        return;
      }
      submitted_ = true;
      trading::SubmitOrder order{"DEMO-BID",
                                 instrument_id_,
                                 trading::OrderSide::Buy,
                                 trading::Quantity::fromString("2"),
                                 quote.bid,
                                 std::string(id())};
      order.ts_init = quote.ts_event;
      context().submitOrder(order);
    });
  }
  void stop() override {}

 private:
  trading::InstrumentId instrument_id_;
  bool submitted_{false};
};
}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc > 4) {
      std::cerr << "Usage: backtest_demo [csv_path] [symbol] [venue]\n";
      return 2;
    }
    const auto path = argc > 1 ? argv[1] : "examples/data/mbo.csv";
    const trading::InstrumentId id{argc > 2 ? argv[2] : "BTC-USD",
                                   argc > 3 ? argv[3] : "SIM"};
    std::ifstream file(path);
    if (!file) {
      throw std::runtime_error("cannot open MBO CSV: " + std::string(path));
    }
    trading::SimulatedExchangeConfig config;
    config.venue = id.venue;
    config.maker_fee_rate = trading::Decimal::fromString("0.0001");
    config.taker_fee_rate = trading::Decimal::fromString("0.0002");
    trading::BacktestEngine engine(config);
    engine.addInstrument(trading::Instrument{
        id, "BTC", "USD", 2, 8, trading::Price::fromString("0.01"),
        trading::Quantity::fromString("0.00000001"),
        trading::Quantity::fromString("0.00000001"),
        trading::Quantity::fromString("1000")});
    const auto cash = trading::Money::fromString("1000000", "USD");
    engine.addAccount(trading::Account{config.account_id, id.venue, "USD", cash,
                                       trading::AccountBalance::cash(cash),
                                       trading::Money::zero("USD"),
                                       trading::Money::zero("USD")});
    engine.addStrategy(std::make_unique<PassiveStrategy>(id));
    trading::MboCsvDataSource source(file);
    const auto result = engine.run(source);
    const auto* account = engine.kernel().cache().account(config.account_id);
    const auto equity = engine.kernel().portfolio().equity(config.account_id);
    std::cout << "events=" << result.data_events << " fills=" << result.fills
              << " start_ns=" << result.start_ns << " end_ns=" << result.end_ns
              << '\n'
              << "position="
              << engine.kernel().portfolio().position(config.account_id, id)
              << " cash=" << account->balance.total << " fees=" << account->fees
              << '\n';
    if (equity) {
      std::cout << "equity=" << *equity << '\n';
    }
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
