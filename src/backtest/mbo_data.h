#pragma once

#include "model/events.h"

namespace trading {

// A historical execution of a particular resting order, NOT a cancellation.
// This event itself reduces the historical order; do not also replay that
// execution as an Update/Delete. TradeTick is informational and never matches.
struct MboExecution {
  InstrumentId instrument_id;
  BookOrderId order_id;
  Quantity quantity;
  TradeId trade_id;
  std::uint64_t sequence;
  std::uint64_t ts_event;
  std::uint64_t ts_init;
};

using BacktestData = std::variant<OrderBookDeltas, MboExecution, TradeTick>;

inline std::uint64_t replayTimestamp(const BacktestData& data) {
  return std::visit([](const auto& event) { return event.ts_init; }, data);
}
}  // namespace trading
