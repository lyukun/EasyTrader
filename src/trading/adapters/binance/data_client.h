#pragma once

#include <memory>

#include "trading/adapters/binance/http_client.h"
#include "trading/common/event_sink.h"
#include "trading/data/data_client.h"

namespace trading::binance {

class DataClient final : public trading::DataClient {
 public:
  DataClient(EventSink& sink, std::shared_ptr<HttpClient> http);
  ~DataClient() override;
  DataClient(const DataClient&) = delete;
  DataClient& operator=(const DataClient&) = delete;
  const std::string& clientId() const override;
  void start() override;
  void requestStop() override;
  void stop() override;
  bool ready(const InstrumentId& instrument_id) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace trading::binance
