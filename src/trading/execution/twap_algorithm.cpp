#include "trading/execution/twap_algorithm.h"

#include <algorithm>
#include <utility>

namespace trading {

TwapAlgorithm::TwapAlgorithm(const Cache& cache, MessageBus& message_bus,
                            Scheduler& scheduler, SubmitOrderHandler submit_order,
                            OrderIdInUseHandler order_id_in_use)
    : ScheduledExecutionAlgorithm("TWAP", cache, message_bus, scheduler,
                                  std::move(submit_order), std::move(order_id_in_use)) {}

std::optional<ExecutionPlan> TwapAlgorithm::createPlan(
    const SubmitOrder& order, const Instrument& instrument) {
  if (order.vwap) {
    deny(order, "cannot use VWAP parameters");
    return std::nullopt;
  }
  if (!order.twap || order.twap->interval.count() <= 0 ||
      order.twap->horizon < order.twap->interval ||
      order.twap->interval > Scheduler::kMaxDelay) {
    deny(order, "has an invalid horizon or interval");
    return std::nullopt;
  }
  const auto requested = order.twap->horizon / order.twap->interval;
  if (requested > static_cast<std::int64_t>(kMaxSlices)) {
    deny(order, "slice limit exceeded");
    return std::nullopt;
  }
  const auto lot = instrument.lot_size.raw();
  const auto lots = order.quantity.raw() / lot;
  const auto minimum_lots = instrument.min_quantity.raw() / lot +
                            (instrument.min_quantity.raw() % lot != 0);
  const auto count = std::min(static_cast<std::uint64_t>(requested),
                              lots / minimum_lots);
  if (count == 0) {
    deny(order, "quantity is below the instrument minimum");
    return std::nullopt;
  }
  const auto per_slice = lots / count;
  const auto remainder = lots % count;
  ExecutionPlan plan;
  plan.reserve(count);
  for (std::uint64_t i = 0; i < count; ++i) {
    plan.push_back({Quantity::fromRaw((per_slice + (i < remainder)) * lot),
                    i == 0 ? std::chrono::milliseconds(0) : order.twap->interval});
  }
  return plan;
}

}  // namespace trading
