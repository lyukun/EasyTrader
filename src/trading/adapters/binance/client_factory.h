#pragma once

#include "trading/adapters/binance/http_client.h"
#include "trading/system/client_factory.h"

namespace trading::binance {

class SpotClientFactory final : public trading::ClientFactory {
 public:
  explicit SpotClientFactory(Config config,
                              std::shared_ptr<Transport> transport = makeTlsTransport())
      : config_(std::move(config)), transport_(std::move(transport)) {}
  ClientComponents create(const ClientContext& context) const override;
 private:
  Config config_;
  std::shared_ptr<Transport> transport_;
};

}  // namespace trading::binance
