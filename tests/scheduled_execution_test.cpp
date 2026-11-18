#include <chrono>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "trading/execution/scheduled_execution_algorithm.h"

namespace {

using namespace std::chrono_literals;
using trading::ExecutionPlan;
using trading::ExecutionStatus;
using trading::Quantity;

void require(bool condition, std::string_view message) {
  if (!condition) {
    throw std::runtime_error(std::string(message));
  }
}

class ManualScheduler final : public trading::Scheduler {
 public:
  TimerId scheduleAfter(std::chrono::milliseconds delay, Callback callback) override {
    if (fail_schedule) {
      throw std::runtime_error("timer unavailable");
    }
    require(!pending, "execution scheduled more than one pending timer");
    delays.push_back(delay);
    pending = std::move(callback);
    return ++next_id_;
  }
  void cancel(TimerId id) noexcept override {
    if (id == next_id_) {
      pending.reset();
    }
  }
  Callback take() {
    require(pending.has_value(), "execution has no pending timer");
    auto callback = std::move(*pending);
    pending.reset();
    return callback;
  }
  std::optional<Callback> pending;
  std::vector<std::chrono::milliseconds> delays;
  bool fail_schedule{false};

 private:
  TimerId next_id_{0};
};

class PlanAlgorithm final : public trading::ScheduledExecutionAlgorithm {
 public:
  PlanAlgorithm(const trading::Cache& cache, trading::MessageBus& bus,
                trading::Scheduler& scheduler, SubmitOrderHandler submit)
      : ScheduledExecutionAlgorithm("PLAN", cache, bus, scheduler,
                                     std::move(submit), {}) {}
  ExecutionPlan plan;

 protected:
  std::optional<ExecutionPlan> createPlan(
      const trading::SubmitOrder&, const trading::Instrument&) override {
    return plan;
  }
};

trading::SubmitOrder request() {
  trading::SubmitOrder order{"P", {"BTC-USD", "SIM"}, trading::OrderSide::Buy,
                            Quantity::fromString("1"), trading::Price::fromString("100")};
  order.exec_algorithm_id = "PLAN";
  order.time_in_force = trading::TimeInForce::Ioc;
  return order;
}

struct Fixture {
  Fixture()
      : algorithm(cache, bus, scheduler, [this](const auto& order) {
          orders.push_back(order);
          if (deny_child) {
            bus.publish(trading::OrderDenied{order.client_order_id, "risk denied"});
          }
        }) {
    cache.addInstrument({{"BTC-USD", "SIM"}, "BTC", "USD", 2, 1,
                         trading::Price::fromString("0.01"), Quantity::fromString("0.1"),
                         Quantity::fromString("0.1"), Quantity::fromString("10")});
    bus.subscribe<trading::OrderDenied>([this](const auto& event) {
      ++denials;
      algorithm.process(event.client_order_id, true);
    });
  }
  trading::Cache cache;
  trading::MessageBus bus;
  ManualScheduler scheduler;
  std::vector<trading::SubmitOrder> orders;
  int denials{0};
  bool deny_child{false};
  PlanAlgorithm algorithm;
};

void testPlanValidationBeforeSubmission() {
  const auto q = Quantity::fromString("0.5");
  const std::vector<ExecutionPlan> invalid{
      {},
      {{Quantity{}, 0ms}},
      {{Quantity::fromString("0.15"), 0ms}},
      {{Quantity::fromString("11"), 0ms}},
      {{q, -1ms}, {q, 10ms}},
      {{q, 0ms}, {q, 0ms}},
      {{q, 0ms}, {q, trading::Scheduler::kMaxDelay + 1ms}},
      {{q, 0ms}},
      {{Quantity::fromString("0.6"), 0ms}, {q, 10ms}},
  };
  for (const auto& plan : invalid) {
    Fixture f;
    f.algorithm.plan = plan;
    f.algorithm.submit(request());
    require(f.denials == 1 && f.orders.empty() && !f.scheduler.pending &&
                !f.algorithm.ownsOrderId("P") && !f.algorithm.ownsOrderId("P-E1"),
            "invalid plan submitted a child, scheduled a timer, or reserved an ID");
  }
}

void testRelativeDelaysAndChildIdentity() {
  Fixture f;
  f.algorithm.plan = {{Quantity::fromString("0.2"), 70ms},
                       {Quantity::fromString("0.3"), 130ms},
                       {Quantity::fromString("0.5"), 40ms}};
  auto order = request();
  order.execution_client_id = "SIM-EXEC";
  order.reduce_only = true;
  order.twap = trading::TwapConfig{300ms, 100ms};
  order.vwap = trading::VwapConfig{100ms, {1, 2, 3}};
  f.algorithm.submit(order);
  require(f.orders.empty() && f.scheduler.delays.back() == 70ms,
          "common execution ignored the initial delay");
  f.scheduler.take()();
  require(f.orders.size() == 1 && f.scheduler.delays.back() == 130ms,
          "common execution ignored the next relative delay");
  const auto& child = f.orders.front();
  require(child.client_order_id == "P-E1" && child.exec_spawn_id == "P" &&
              child.execution_client_id == order.execution_client_id && child.reduce_only &&
              child.limit_price == order.limit_price && child.strategy_id == order.strategy_id &&
              !child.exec_algorithm_id && !child.twap && !child.vwap,
          "common execution lost identity or forwarded algorithm parameters");
  f.scheduler.take()();
  require(f.orders.size() == 2 && f.scheduler.delays.back() == 40ms,
          "common execution did not preserve nonuniform spacing");
  f.scheduler.take()();
  const auto* state = f.algorithm.execution("P");
  require(f.orders.size() == 3 && !f.scheduler.pending && state &&
              state->submitted_quantity == order.quantity && state->status == ExecutionStatus::Running,
          "common execution confused submission with actual fills");
}

void testCancellationAndLifetime() {
  Fixture f;
  f.algorithm.plan = {{Quantity::fromString("1"), 100ms}};
  f.algorithm.submit(request());
  auto stale = f.scheduler.take();
  require(f.algorithm.cancel("P"), "common execution could not cancel a delayed start");
  stale();
  require(f.orders.empty() && !f.scheduler.pending &&
              f.algorithm.execution("P")->status == ExecutionStatus::Stopped,
          "canceled initial callback still submitted a child");

  ManualScheduler scheduler;
  trading::Scheduler::Callback after_destruction;
  int submissions = 0;
  {
    Fixture lifetime;
    PlanAlgorithm algorithm(lifetime.cache, lifetime.bus, scheduler,
                            [&](const auto&) { ++submissions; });
    algorithm.plan = {{Quantity::fromString("1"), 100ms}};
    algorithm.submit(request());
    after_destruction = scheduler.take();
  }
  after_destruction();
  require(submissions == 0, "common timer used a destroyed execution algorithm");
}

void testSynchronousDenialAndInitialSchedulingFailure() {
  Fixture denied;
  denied.deny_child = true;
  denied.algorithm.plan = {{Quantity::fromString("0.5"), 0ms},
                            {Quantity::fromString("0.5"), 100ms}};
  denied.algorithm.submit(request());
  require(denied.orders.size() == 1 && !denied.scheduler.pending &&
              denied.algorithm.execution("P")->status == ExecutionStatus::Failed,
          "synchronous child denial did not stop common scheduling");

  Fixture unavailable;
  unavailable.scheduler.fail_schedule = true;
  unavailable.algorithm.plan = {{Quantity::fromString("1"), 100ms}};
  bool threw = false;
  try {
    unavailable.algorithm.submit(request());
  } catch (const std::runtime_error&) {
    threw = true;
  }
  require(threw && unavailable.orders.empty() && !unavailable.scheduler.pending &&
              unavailable.algorithm.execution("P")->status == ExecutionStatus::Failed,
          "failed initial timer was hidden or left execution running");
}

}  // namespace

int main() {
  try {
    testPlanValidationBeforeSubmission();
    testRelativeDelaysAndChildIdentity();
    testCancellationAndLifetime();
    testSynchronousDenialAndInitialSchedulingFailure();
    std::cout << "all scheduled execution tests passed\n";
    return EXIT_SUCCESS;
  } catch (const std::exception& e) {
    std::cerr << "scheduled execution test failed: " << e.what() << '\n';
    return EXIT_FAILURE;
  }
}
