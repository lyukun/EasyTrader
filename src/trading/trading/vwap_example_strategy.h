#pragma once

#include <string_view>

#include "trading/trading/strategy.h"

namespace trading {

struct VwapExampleConfig {
  InstrumentId instrument_id;
  Quantity trade_size;
  VwapConfig vwap;
};

// Submits one VWAP buy target on the first quote for its instrument
class VwapExampleStrategy : public Strategy {
 public:
  explicit VwapExampleStrategy(VwapExampleConfig config);
  std::string_view id() const override { return "vwap-example"; }
  void start() override;
  void stop() override { running_ = false; }

 private:
  VwapExampleConfig config_;
  bool running_{false};
  bool submitted_{false};
};

}  // namespace trading
