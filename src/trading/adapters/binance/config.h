#pragma once

#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <vector>
#include <unordered_set>

#include "trading/model/identifiers.h"
#include "trading/model/types.h"

namespace trading::binance {

struct Config {
  bool testnet{true};
  bool execution_enabled{false};
  std::vector<Symbol> symbols{"BTCUSDT"};
  ExecutionClientId client_id{"BINANCE-SPOT"};
  std::string data_client_id{"BINANCE-SPOT-DATA"};
  AccountId account_id{"BINANCE-SPOT-001"};
  std::string api_key;
  std::string api_secret;
  // Durable order identities allow restart reconciliation of submissions with unknown results.
  // Use a different file for each account/process. An empty path disables persistence.
  std::string order_journal_path{".binance_spot_orders.json"};
  unsigned depth_limit{1000};
  unsigned recv_window_ms{5000};
  unsigned request_weight_per_minute{1200};
  std::chrono::milliseconds request_timeout{10000};
  std::chrono::milliseconds reconnect_delay{1000};
  std::chrono::milliseconds reconciliation_interval{5000};
  std::chrono::milliseconds book_stale_timeout{30000};
  Decimal max_notional_per_order{Decimal::fromString("100")};

  std::string httpUrl() const {
    return testnet ? "https://testnet.binance.vision" : "https://api.binance.com";
  }
  std::string marketUrl() const {
    return testnet ? "wss://stream.testnet.binance.vision" : "wss://stream.binance.com:9443";
  }
  std::string userUrl() const {
    return testnet ? "wss://ws-api.testnet.binance.vision/ws-api/v3"
                   : "wss://ws-api.binance.com:443/ws-api/v3";
  }
  void loadCredentialsFromEnvironment() {
    if (const auto* value = std::getenv("BINANCE_API_KEY")) { api_key = value; }
    if (const auto* value = std::getenv("BINANCE_API_SECRET")) { api_secret = value; }
  }
  void validate(bool execution = false) const {
    if (symbols.empty() || symbols.size() > 20 || client_id.empty() || data_client_id.empty() || account_id.empty() ||
        depth_limit == 0 || depth_limit > 5000 || recv_window_ms == 0 || recv_window_ms > 60000 ||
        request_weight_per_minute < 250 || request_timeout.count() <= 0 ||
        reconnect_delay.count() <= 0 || reconciliation_interval.count() <= 0 ||
        book_stale_timeout.count() <= 0 || max_notional_per_order.raw() <= 0) {
      throw std::invalid_argument("invalid Binance spot configuration");
    }
    std::unordered_set<Symbol> unique;
    for (const auto& symbol : symbols) {
      if (symbol.empty() || symbol.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") !=
                                std::string::npos) {
        throw std::invalid_argument("Binance symbols must be uppercase exchange symbols");
      }
      if (!unique.insert(symbol).second) { throw std::invalid_argument("duplicate Binance symbol"); }
    }
    if (execution && (api_key.empty() || api_secret.empty())) {
      throw std::invalid_argument("BINANCE_API_KEY and BINANCE_API_SECRET are required");
    }
  }
};

}  // namespace trading::binance
