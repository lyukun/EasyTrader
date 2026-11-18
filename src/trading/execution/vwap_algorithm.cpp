#include "trading/execution/vwap_algorithm.h"

#include <boost/multiprecision/cpp_int.hpp>

#include <algorithm>
#include <numeric>
#include <utility>

namespace trading {

VwapAlgorithm::VwapAlgorithm(const Cache& cache, MessageBus& message_bus,
                            Scheduler& scheduler, SubmitOrderHandler submit_order,
                            OrderIdInUseHandler order_id_in_use)
    : ScheduledExecutionAlgorithm("VWAP", cache, message_bus, scheduler,
                                  std::move(submit_order), std::move(order_id_in_use)) {}

std::optional<ExecutionPlan> VwapAlgorithm::createPlan(
    const SubmitOrder& order, const Instrument& instrument) {
  if (order.twap) {
    deny(order, "cannot use TWAP parameters");
    return std::nullopt;
  }
  if (!order.vwap || order.vwap->interval.count() <= 0 ||
      order.vwap->volume_profile.empty() ||
      order.vwap->volume_profile.size() > kMaxSlices) {
    deny(order, "has an invalid interval or volume profile");
    return std::nullopt;
  }
  const auto& profile = order.vwap->volume_profile;
  const auto interval = order.vwap->interval.count();
  // A gap can span several empty buckets and must fit the live timer API.
  const auto max_delay = Scheduler::kMaxDelay.count();
  if (interval > max_delay ||
      (profile.size() > 1 &&
       interval > max_delay / static_cast<std::int64_t>(profile.size() - 1))) {
    deny(order, "bucket delay exceeds the scheduler range");
    return std::nullopt;
  }
  const auto lot = instrument.lot_size.raw();
  using boost::multiprecision::cpp_int;
  cpp_int total_weight = 0;
  for (const auto weight : profile) {
    total_weight += weight;
  }
  if (total_weight == 0) {
    deny(order, "volume profile must contain positive volume");
    return std::nullopt;
  }
  const auto lots = order.quantity.raw() / lot;
  const auto minimum_lots = instrument.min_quantity.raw() / lot +
                            (instrument.min_quantity.raw() % lot != 0);
  if (lots < minimum_lots) {
    deny(order, "quantity is below the instrument minimum");
    return std::nullopt;
  }

  // Largest-remainder apportionment keeps the exact lot total. Integer
  // arithmetic also supports profiles whose sum exceeds uint64_t.
  std::vector<std::uint64_t> bucket_lots(profile.size());
  std::vector<cpp_int> remainders(profile.size());
  std::uint64_t allocated = 0;
  for (std::size_t i = 0; i < profile.size(); ++i) {
    const cpp_int numerator = cpp_int(lots) * profile[i];
    bucket_lots[i] = (numerator / total_weight).convert_to<std::uint64_t>();
    remainders[i] = numerator % total_weight;
    allocated += bucket_lots[i];
  }
  std::vector<std::size_t> priority(profile.size());
  std::iota(priority.begin(), priority.end(), 0);
  std::stable_sort(priority.begin(), priority.end(), [&](auto lhs, auto rhs) {
    return remainders[lhs] > remainders[rhs];
  });
  for (std::uint64_t i = 0; i < lots - allocated; ++i) {
    ++bucket_lots[priority[i]];
  }

  ExecutionPlan plan;
  std::size_t previous_bucket = 0;
  std::uint64_t carry = 0;
  for (std::size_t i = 0; i < profile.size(); ++i) {
    if (bucket_lots[i] == 0) {
      continue;
    }
    carry += bucket_lots[i];
    if (carry >= minimum_lots) {
      plan.push_back({Quantity::fromRaw(carry * lot),
                      std::chrono::milliseconds((i - previous_bucket) * interval)});
      previous_bucket = i;
      carry = 0;
    }
  }
  if (carry != 0) {
    // A final undersized allocation joins the last valid child.
    auto& last = plan.back().quantity;
    last = Quantity::fromRaw(last.raw() + carry * lot);
  }
  return plan;
}

}  // namespace trading
