#pragma once

#include <istream>
#include <optional>

#include "backtest/mbo_data.h"

namespace trading {

class BacktestDataSource {
 public:
  virtual ~BacktestDataSource() = default;
  virtual std::optional<BacktestData> next() = 0;
};

// Reads one complete event group at a time; memory is bounded by group size.
class MboCsvDataSource final : public BacktestDataSource {
 public:
  explicit MboCsvDataSource(std::istream& stream);
  std::optional<BacktestData> next() override;

 private:
  std::istream& stream_;
  std::size_t line_{1};
};
}  // namespace trading
