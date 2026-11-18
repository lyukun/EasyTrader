#include <spdlog/cfg/env.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <memory>

#include "trading/system/trading_node.h"
#include "trading/adapters/fake_clients.h"
#include "trading/trading/vwap_example_strategy.h"

int main() {
  spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] [thread %t] %v");
  spdlog::cfg::load_env_levels();
  auto config = trading::makeFakeNodeConfig();
  config.run_duration = std::chrono::seconds(1);
  trading::TradingNode node(config);
  const trading::InstrumentId instrument{"BTC-USD", "SIM"};
  node.addStrategy(std::make_unique<trading::VwapExampleStrategy>(
      trading::VwapExampleConfig{
          instrument, trading::Quantity::fromString("6"),
          {std::chrono::milliseconds(100), {1, 2, 3}}}));
  node.subscribe<trading::OrderFilled>([](const auto& fill) {
    spdlog::info("[vwap] filled {} qty={}", fill.client_order_id,
                fill.quantity.toString());
  });
  node.run();

  const auto* execution = node.vwapExecution("VWAP-1");
  const auto position = node.portfolio().position("SIM-001", instrument);
  spdlog::info("[vwap] final position={}", position.toString());
  return execution && execution->status == trading::VwapStatus::Completed &&
                 execution->child_order_ids.size() == 3 &&
                 execution->filled_quantity == trading::Quantity::fromString("6") &&
                 position == trading::Decimal::fromString("6")
             ? 0
             : 1;
}
