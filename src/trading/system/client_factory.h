#pragma once

#include <folly/executors/CPUThreadPoolExecutor.h>

#include <functional>
#include <memory>
#include <vector>

#include "trading/common/event_sink.h"
#include "trading/data/data_client.h"
#include "trading/execution/execution_client.h"
#include "trading/model/instrument.h"

namespace trading {

struct ClientContext {
  EventSink& event_sink;
  folly::CPUThreadPoolExecutor& io_executor;
};

struct ExecutionClientRegistration {
  std::unique_ptr<ExecutionClient> client;
  bool route_for_venue{true};
  bool default_route{false};
};

struct BookDefinition {
  InstrumentId instrument_id;
  BookType book_type{BookType::L2Mbp};
};

struct NotionalLimit {
  InstrumentId instrument_id;
  Decimal value;
};

// A factory creates fresh instances per Node. Shared venue resources stay inside
// this bundle; cancellation is separate from joining any one client's workers.
struct ClientComponents {
  std::vector<Instrument> instruments;
  std::vector<Account> accounts;
  std::vector<BookDefinition> books;
  std::vector<NotionalLimit> notional_limits;
  std::vector<std::unique_ptr<DataClient>> data_clients;
  std::vector<ExecutionClientRegistration> execution_clients;
  std::function<void()> cancel_io{};
};

class ClientFactory {
 public:
  virtual ~ClientFactory() = default;
  virtual ClientComponents create(const ClientContext& context) const = 0;
};

}  // namespace trading
