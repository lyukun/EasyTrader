#pragma once

#include <string>

#include "trading/common/client_lifecycle.h"

namespace trading {

class DataClient : public ClientLifecycle {
 public:
  virtual const std::string& clientId() const = 0;
};

}  // namespace trading
