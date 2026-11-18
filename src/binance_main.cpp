#include <spdlog/cfg/env.h>
#include <spdlog/spdlog.h>

#include <iostream>
#include <string>

#include "trading/adapters/binance/client_factory.h"
#include "trading/system/trading_node.h"

int main(int argc, char** argv) {
  spdlog::cfg::load_env_levels();
  try {
    trading::binance::Config config;
    std::chrono::milliseconds duration{30000};
    bool public_check = false;
    for (int i = 1; i < argc; ++i) {
      const std::string arg = argv[i];
      if (arg == "--mainnet") { config.testnet = false; }
      else if (arg == "--execution") { config.execution_enabled = true; }
      else if (arg == "--public-check") { public_check = true; }
      else if (arg == "--symbol" && i + 1 < argc) { config.symbols = {argv[++i]}; }
      else if (arg == "--seconds" && i + 1 < argc) {
        const auto seconds = std::stoll(argv[++i]);
        if (seconds <= 0 || seconds > 86400) { throw std::invalid_argument("seconds must be in 1..86400"); }
        duration = std::chrono::milliseconds(seconds * 1000);
      } else {
        std::cerr << "Usage: binance_demo [--mainnet] [--execution] [--symbol BTCUSDT] "
                     "[--seconds 30] [--public-check]\n";
        return 2;
      }
    }
    config.loadCredentialsFromEnvironment();
    config.validate(config.execution_enabled);
    if (public_check) {
      auto http = std::make_shared<trading::binance::HttpClient>(config, trading::binance::makeTlsTransport());
      http->synchronizeClock();
      const auto instruments = http->instruments();
      const auto depth = http->depth(config.symbols.front());
      spdlog::info("Binance public check passed: {} instruments, snapshot sequence={}, bids={}, asks={}",
                   instruments.size(), depth.sequence, depth.bids.size(), depth.asks.size());
      return 0;
    }
    trading::TradingNodeConfig node_config;
    node_config.addClientFactory("BINANCE", std::make_shared<trading::binance::SpotClientFactory>(config));
    trading::TradingNode node(std::move(node_config));
    std::size_t quotes = 0, books = 0, trades = 0;
    node.subscribe<trading::QuoteTick>([&](const auto&) { ++quotes; });
    node.subscribe<trading::TradeTick>([&](const auto&) { ++trades; });
    node.subscribe<trading::OrderBookDeltas>([&](const auto&) { ++books; });
    node.subscribe<trading::BookSyncStatus>([](const auto& status) {
      spdlog::info("{} book ready={}", status.instrument_id.toString(), status.ready);
    });
    node.subscribe<trading::ExecutionConnectivity>([](const auto& status) {
      spdlog::info("{} execution ready={}", status.client_id, status.ready);
    });
    spdlog::info("Binance spot {} observer starts; execution={}",
                 config.testnet ? "testnet" : "mainnet", config.execution_enabled);
    node.run(duration);
    spdlog::info("Received quotes={}, book batches={}, trades={}", quotes, books, trades);
    return books != 0 ? 0 : 1;
  } catch (const std::exception& error) {
    spdlog::error("Binance adapter: {}", error.what());
    return 1;
  }
}
