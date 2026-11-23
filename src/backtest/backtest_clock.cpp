#include "backtest/backtest_clock.h"

#include <limits>
#include <stdexcept>

namespace trading {
Scheduler::TimerId BacktestClock::scheduleAfter(std::chrono::milliseconds delay,
                                                Callback callback) {
  if (delay.count() < 0 || delay > kMaxDelay) {
    throw std::invalid_argument("invalid backtest timer delay");
  }
  return scheduleAfterNs(static_cast<std::uint64_t>(delay.count()) * 1'000'000,
                         std::move(callback));
}

Scheduler::TimerId BacktestClock::scheduleAfterNs(std::uint64_t delay,
                                                  Callback callback) {
  if (!callback || delay > std::numeric_limits<std::uint64_t>::max() - now_ ||
      next_id_ == std::numeric_limits<TimerId>::max()) {
    throw std::invalid_argument("invalid backtest timer");
  }
  const auto id = ++next_id_;
  const Key key{now_ + delay, id};
  callbacks_.emplace(key, std::move(callback));
  keys_.emplace(id, key);
  return id;
}

void BacktestClock::cancel(TimerId id) noexcept {
  const auto found = keys_.find(id);
  if (found == keys_.end()) {
    return;
  }
  callbacks_.erase(found->second);
  keys_.erase(found);
}

void BacktestClock::advanceTo(std::uint64_t timestamp) {
  if (timestamp < now_) {
    throw std::invalid_argument("backtest time went backwards");
  }
  std::size_t count = 0;
  while (!callbacks_.empty() && callbacks_.begin()->first.first <= timestamp) {
    if (++count > 1'000'000) {
      throw std::runtime_error("backtest callback loop did not settle");
    }
    auto node = callbacks_.extract(callbacks_.begin());
    now_ = node.key().first;
    keys_.erase(node.key().second);
    node.mapped()();
    if (after_callback_) {
      after_callback_();
    }
  }
  now_ = timestamp;
}

void BacktestClock::clear() noexcept {
  callbacks_.clear();
  keys_.clear();
}
}  // namespace trading
