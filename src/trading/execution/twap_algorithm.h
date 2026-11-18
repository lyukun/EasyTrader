#pragma once

#include "trading/execution/scheduled_execution_algorithm.h"

namespace trading {

using TwapStatus = ExecutionStatus;
using TwapExecutionState = ExecutionState;

class TwapAlgorithm final : public ScheduledExecutionAlgorithm {
 public:
  TwapAlgorithm(const Cache& cache, MessageBus& message_bus,
                Scheduler& scheduler, SubmitOrderHandler submit_order,
                OrderIdInUseHandler order_id_in_use = {});

 protected:
  std::optional<ExecutionPlan> createPlan(
      const SubmitOrder& order, const Instrument& instrument) override;
};

}  // namespace trading
