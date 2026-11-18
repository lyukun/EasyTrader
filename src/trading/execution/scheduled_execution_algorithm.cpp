#include "trading/execution/scheduled_execution_algorithm.h"

#include <limits>
#include <stdexcept>
#include <utility>

namespace trading {

ScheduledExecutionAlgorithm::ScheduledExecutionAlgorithm(
    ExecAlgorithmId algorithm_id, const Cache& cache, MessageBus& message_bus,
    Scheduler& scheduler, SubmitOrderHandler submit_order,
    OrderIdInUseHandler order_id_in_use)
    : algorithm_id_(std::move(algorithm_id)),
      cache_(cache),
      message_bus_(message_bus),
      scheduler_(scheduler),
      submit_order_(std::move(submit_order)),
      order_id_in_use_(std::move(order_id_in_use)) {
  if (algorithm_id_.empty() || !submit_order_) {
    throw std::invalid_argument(
        "scheduled execution requires an ID and submit handler");
  }
}

ScheduledExecutionAlgorithm::~ScheduledExecutionAlgorithm() {
  lifetime_.reset();
  stop();
}

void ScheduledExecutionAlgorithm::deny(const SubmitOrder& order,
                                       const std::string& reason) {
  message_bus_.publish(OrderDenied{
      order.client_order_id, algorithm_id_ + " " + reason, order.ts_init});
}

bool ScheduledExecutionAlgorithm::orderIdInUse(const ClientOrderId& id) const {
  return ownsOrderId(id) || cache_.order(id) ||
         (order_id_in_use_ && order_id_in_use_(id));
}

void ScheduledExecutionAlgorithm::submit(const SubmitOrder& order) {
  message_bus_.assertOwner();
  if (orderIdInUse(order.client_order_id)) {
    throw std::invalid_argument(algorithm_id_ +
                                " client order ID already exists");
  }
  if (stopped_) {
    deny(order, "is stopped");
    return;
  }
  if (order.client_order_id.empty() || order.strategy_id.empty() ||
      order.exec_algorithm_id !=
          std::optional<ExecAlgorithmId>{algorithm_id_} ||
      order.exec_spawn_id) {
    deny(order, "has invalid primary order identity");
    return;
  }
  if (schedules_.size() >= kMaxExecutions) {
    deny(order, "execution limit exceeded");
    return;
  }
  if (order.order_type != OrderType::Limit ||
      (order.time_in_force != TimeInForce::Ioc &&
       order.time_in_force != TimeInForce::Fok)) {
    deny(order, "requires a limit order with IOC or FOK");
    return;
  }
  const auto* instrument = cache_.instrument(order.instrument_id);
  if (!instrument || order.quantity.isZero() || order.limit_price.raw() <= 0) {
    deny(order, "requires a cached instrument and positive quantity and price");
    return;
  }
  if (order.quantity.raw() % instrument->lot_size.raw() != 0 ||
      order.limit_price.raw() % instrument->tick_size.raw() != 0) {
    deny(order, "quantity or price is not aligned to instrument increments");
    return;
  }

  auto plan = createPlan(order, *instrument);
  if (!plan) {
    return;  // The algorithm published its parameter validation denial.
  }
  if (plan->empty() || plan->size() > kMaxSlices) {
    deny(order, "has an empty plan or exceeded the slice limit");
    return;
  }
  auto schedule = std::make_shared<Schedule>();
  schedule->state.primary_order = order;
  schedule->state.child_order_ids.reserve(plan->size());
  std::uint64_t planned = 0;
  for (std::size_t i = 0; i < plan->size(); ++i) {
    const auto& slice = (*plan)[i];
    if (slice.delay_before.count() < 0 ||
        slice.delay_before > Scheduler::kMaxDelay ||
        (i != 0 && slice.delay_before.count() == 0)) {
      deny(order, "has an invalid slice delay");
      return;
    }
    if (slice.quantity < instrument->min_quantity ||
        slice.quantity > instrument->max_quantity ||
        slice.quantity.raw() % instrument->lot_size.raw() != 0) {
      deny(order,
           "child quantity is outside instrument limits or off lot size");
      return;
    }
    // Bound the running sum by the target to prevent unsigned overflow.
    if (slice.quantity.raw() > order.quantity.raw() - planned) {
      deny(order, "planned quantity exceeds the primary quantity");
      return;
    }
    planned += slice.quantity.raw();
    const auto id = order.client_order_id + "-E" + std::to_string(i + 1);
    if (orderIdInUse(id)) {
      deny(order, "child order ID already exists");
      return;
    }
    schedule->state.child_order_ids.push_back(id);
  }
  if (planned != order.quantity.raw()) {
    deny(order, "planned quantity does not equal the primary quantity");
    return;
  }
  schedule->plan = std::move(*plan);
  schedules_.emplace(order.client_order_id, schedule);
  for (const auto& id : schedule->state.child_order_ids) {
    child_to_primary_.emplace(id, order.client_order_id);
  }
  // 提交第一个订单
  scheduleNext(schedule);
}

void ScheduledExecutionAlgorithm::fail(
    const std::shared_ptr<Schedule>& schedule, std::string reason) {
  if (schedule->state.status != ExecutionStatus::Running) {
    return;
  }
  schedule->state.status = ExecutionStatus::Failed;
  schedule->state.last_reason = algorithm_id_ + " " + std::move(reason);
  scheduler_.cancel(schedule->timer_id);
  schedule->timer_id = 0;
}

void ScheduledExecutionAlgorithm::scheduleNext(
    const std::shared_ptr<Schedule>& schedule) {
  if (schedule->state.status != ExecutionStatus::Running ||
      schedule->next_slice == schedule->plan.size()) {
    return;
  }
  const auto delay = schedule->plan[schedule->next_slice].delay_before;
  if (delay.count() == 0) {
    submitSlice(schedule);
    return;
  }
  try {
    const std::weak_ptr<int> lifetime = lifetime_;
    schedule->timer_id =
        scheduler_.scheduleAfter(delay, [this, lifetime, schedule] {
          if (!lifetime.expired()) {
            submitSlice(schedule);
          }
        });
  } catch (...) {
    fail(schedule, "timer scheduling failed");
    throw;
  }
}

void ScheduledExecutionAlgorithm::submitSlice(
    const std::shared_ptr<Schedule>& schedule) {
  message_bus_.assertOwner();
  if (schedule->state.status != ExecutionStatus::Running ||
      schedule->next_slice == schedule->plan.size()) {
    return;
  }
  schedule->timer_id = 0;
  const auto index = schedule->next_slice++;
  auto child = schedule->state.primary_order;
  child.client_order_id = schedule->state.child_order_ids[index];
  child.quantity = schedule->plan[index].quantity;
  child.exec_spawn_id = schedule->state.primary_order.client_order_id;
  child.exec_algorithm_id.reset();
  child.twap.reset();
  child.vwap.reset();
  schedule->state.submitted_quantity = Quantity::fromRaw(
      schedule->state.submitted_quantity.raw() + child.quantity.raw());
  try {
    submit_order_(child);
    scheduleNext(schedule);
  } catch (...) {
    fail(schedule, "child submission or scheduling failed");
    throw;
  }
}

void ScheduledExecutionAlgorithm::process(const ClientOrderId& child_order_id,
                                          bool terminal_failure) {
  message_bus_.assertOwner();
  const auto child = child_to_primary_.find(child_order_id);
  if (child == child_to_primary_.end()) {
    return;
  }
  const auto schedule = schedules_.at(child->second);
  if (terminal_failure) {
    fail(schedule, "child ended without a full fill: " + child_order_id);
  }
  std::uint64_t filled = 0;
  for (std::size_t i = 0; i < schedule->state.child_order_ids.size(); ++i) {
    const auto& id = schedule->state.child_order_ids[i];
    if (const auto* order = cache_.order(id)) {
      if (order->filled_quantity.raw() >
          std::numeric_limits<std::uint64_t>::max() - filled) {
        throw std::overflow_error(
            "execution filled quantity exceeds representable range");
      }
      filled += order->filled_quantity.raw();
      if (order->order.quantity != schedule->plan[i].quantity ||
          order->order.limit_price !=
              schedule->state.primary_order.limit_price) {
        fail(schedule, "child quantity or limit price changed: " + id);
      }
      if (order->status == OrderStatus::Canceled ||
          order->status == OrderStatus::Denied ||
          order->status == OrderStatus::Rejected ||
          order->status == OrderStatus::Expired) {
        fail(schedule, "child ended without a full fill: " + id);
      }
    }
  }
  schedule->state.filled_quantity = Quantity::fromRaw(filled);
  if (filled > schedule->state.primary_order.quantity.raw()) {
    fail(schedule, "fills exceed the primary quantity");
  } else if (filled == schedule->state.primary_order.quantity.raw() &&
             schedule->state.status == ExecutionStatus::Running) {
    schedule->state.status = ExecutionStatus::Completed;
    scheduler_.cancel(schedule->timer_id);
    schedule->timer_id = 0;
  }
}

bool ScheduledExecutionAlgorithm::cancel(
    const ClientOrderId& primary_order_id) {
  message_bus_.assertOwner();
  const auto it = schedules_.find(primary_order_id);
  if (it == schedules_.end() ||
      it->second->state.status != ExecutionStatus::Running) {
    return false;
  }
  auto& schedule = *it->second;
  schedule.state.status = ExecutionStatus::Stopped;
  schedule.state.last_reason =
      algorithm_id_ + " scheduling stopped; submitted children remain live";
  scheduler_.cancel(schedule.timer_id);
  schedule.timer_id = 0;
  return true;
}

void ScheduledExecutionAlgorithm::stop() noexcept {
  stopped_ = true;
  for (const auto& [id, schedule] : schedules_) {
    static_cast<void>(id);
    if (schedule->state.status == ExecutionStatus::Running) {
      schedule->state.status = ExecutionStatus::Stopped;
      scheduler_.cancel(schedule->timer_id);
      schedule->timer_id = 0;
    }
  }
}

const ExecutionState* ScheduledExecutionAlgorithm::execution(
    const ClientOrderId& id) const {
  const auto it = schedules_.find(id);
  return it == schedules_.end() ? nullptr : &it->second->state;
}

bool ScheduledExecutionAlgorithm::ownsOrderId(const ClientOrderId& id) const {
  return schedules_.contains(id) || child_to_primary_.contains(id);
}

}  // namespace trading
