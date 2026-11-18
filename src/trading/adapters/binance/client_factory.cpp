#include "trading/adapters/binance/client_factory.h"

#include "trading/adapters/binance/data_client.h"
#include "trading/adapters/binance/execution_client.h"

namespace trading::binance {

ClientComponents SpotClientFactory::create(const ClientContext& context) const {
  config_.validate(config_.execution_enabled);
  auto http = std::make_shared<HttpClient>(config_, transport_);
  ClientComponents result;
  result.instruments = http->instruments();
  for (const auto& instrument : result.instruments) {
    result.books.push_back({instrument.id, BookType::L2Mbp});
    result.notional_limits.push_back({instrument.id, config_.max_notional_per_order});
  }
  result.data_clients.push_back(std::make_unique<DataClient>(context.event_sink, http));
  if (config_.execution_enabled) {
    const auto currency = result.instruments.front().quote_currency;
    Account account{config_.account_id, "BINANCE", currency, Money::zero(currency),
        AccountBalance::cash(Money::zero(currency)), Money::zero(currency), Money::zero(currency)};
    account.external_balances = true;
    result.accounts.push_back(std::move(account));
    result.execution_clients.push_back({
        std::make_unique<SpotExecutionClient>(context.event_sink, http), true, false});
  }
  result.cancel_io = [http] { http->cancel(); };
  return result;
}
}  // namespace trading::binance
