#pragma once

#include <stdexcept>

#include "trading/model/events.h"
#include "trading/common/client_lifecycle.h"

namespace trading {

class ExecutionClient : public ClientLifecycle {
 public:
  virtual ~ExecutionClient() = default;
  virtual const ExecutionClientId& clientId() const = 0;
  virtual const AccountId& accountId() const = 0;
  virtual const Venue& venue() const = 0;
  virtual void submit(const SubmitOrder& order) = 0;
  virtual void cancel(const CancelOrder&) {
    throw std::logic_error("execution client does not support cancellation");
  }
};

}  // namespace trading
