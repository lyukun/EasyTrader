#pragma once

#include <map>
#include <unordered_map>

#include "common/scheduler.h"

namespace trading {

// Single-threaded virtual time. Equal-time callbacks run in insertion order.
class BacktestClock final : public Scheduler {
 public:
  std::uint64_t nowNs() const { return now_; }
  TimerId scheduleAfter(std::chrono::milliseconds delay,
                        Callback callback) override;
  TimerId scheduleAfterNs(std::uint64_t delay, Callback callback);
  void cancel(TimerId id) noexcept override;
  void advanceTo(std::uint64_t timestamp);
  void clear() noexcept;
  void setAfterCallback(Callback callback) {
    after_callback_ = std::move(callback);
  }

 private:
  using Key = std::pair<std::uint64_t, TimerId>;
  std::uint64_t now_{0};
  TimerId next_id_{0};
  std::map<Key, Callback> callbacks_;
  std::unordered_map<TimerId, Key> keys_;
  Callback after_callback_;
};
}  // namespace trading
