#pragma once

#include <memory>

#include "trading/adapters/binance/http_client.h"
#include "trading/common/event_sink.h"
#include "trading/execution/execution_client.h"

namespace trading::binance {

class SpotExecutionClient final : public ExecutionClient {
 public:
  SpotExecutionClient(EventSink& sink, std::shared_ptr<HttpClient> http);
  ~SpotExecutionClient() override;
  const ExecutionClientId& clientId() const override;
  const AccountId& accountId() const override;
  const Venue& venue() const override;
  void start() override;
  void requestStop() override;
  void stop() override;
  bool ready() const;
  void submit(const SubmitOrder& order) override;
  void cancel(const CancelOrder& order) override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace trading::binance
