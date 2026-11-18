#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "trading/cache/cache.h"
#include "trading/common/message_bus.h"
#include "trading/common/scheduler.h"

namespace trading {

enum class ExecutionStatus { Running, Completed, Stopped, Failed };

struct ExecutionState {
  SubmitOrder primary_order;
  ExecutionStatus status{ExecutionStatus::Running};
  std::vector<ClientOrderId> child_order_ids;
  Quantity submitted_quantity;
  Quantity filled_quantity;
  std::string last_reason;
};

struct ExecutionSlice {
  Quantity quantity;
  // First slice: delay from submission. Later slices: delay from prior submission.
  std::chrono::milliseconds delay_before{0};
};

using ExecutionPlan = std::vector<ExecutionSlice>;

// Runs a finite slice plan on the core thread. Algorithms supply only the plan.
class ScheduledExecutionAlgorithm {
 public:
  using SubmitOrderHandler = std::function<void(const SubmitOrder&)>;
  using OrderIdInUseHandler = std::function<bool(const ClientOrderId&)>;
  static constexpr std::size_t kMaxSlices = 1024;
  static constexpr std::size_t kMaxExecutions = 1024;

  virtual ~ScheduledExecutionAlgorithm();
  ScheduledExecutionAlgorithm(const ScheduledExecutionAlgorithm&) = delete;
  ScheduledExecutionAlgorithm& operator=(const ScheduledExecutionAlgorithm&) = delete;

  void submit(const SubmitOrder& order);
  void process(const ClientOrderId& child_order_id, bool terminal_failure = false);
  bool cancel(const ClientOrderId& primary_order_id);
  void stop() noexcept;
  const ExecutionState* execution(const ClientOrderId& primary_order_id) const;
  bool ownsOrderId(const ClientOrderId& order_id) const;

 protected:
  ScheduledExecutionAlgorithm(ExecAlgorithmId algorithm_id, const Cache& cache,
                              MessageBus& message_bus, Scheduler& scheduler,
                              SubmitOrderHandler submit_order,
                              OrderIdInUseHandler order_id_in_use);
  virtual std::optional<ExecutionPlan> createPlan(
      const SubmitOrder& order, const Instrument& instrument) = 0;
  void deny(const SubmitOrder& order, const std::string& reason);

 private:
  struct Schedule {
    ExecutionState state;
    ExecutionPlan plan;
    std::size_t next_slice{0};
    Scheduler::TimerId timer_id{0};
  };

  bool orderIdInUse(const ClientOrderId& id) const;
  void scheduleNext(const std::shared_ptr<Schedule>& schedule);
  void submitSlice(const std::shared_ptr<Schedule>& schedule);
  void fail(const std::shared_ptr<Schedule>& schedule, std::string reason);

  ExecAlgorithmId algorithm_id_;
  const Cache& cache_;
  MessageBus& message_bus_;
  Scheduler& scheduler_;
  SubmitOrderHandler submit_order_;
  OrderIdInUseHandler order_id_in_use_;
  bool stopped_{false};
  std::shared_ptr<int> lifetime_{std::make_shared<int>(0)};
  std::unordered_map<ClientOrderId, std::shared_ptr<Schedule>> schedules_;
  std::unordered_map<ClientOrderId, ClientOrderId> child_to_primary_;
};

}  // namespace trading
