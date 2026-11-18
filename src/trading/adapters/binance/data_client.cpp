#include "trading/adapters/binance/data_client.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <unordered_map>

#include "trading/adapters/book_sync.h"

namespace trading::binance {

struct DataClient::Impl {
  struct Book {
    Book(const InstrumentId& id, EventSink& sink) : tracker(id, sink) {}
    BookSyncTracker tracker;
    std::atomic<bool> ready{false};
    std::optional<SnapshotRequestId> request;
    std::uint64_t last_event_ns{0};
    std::chrono::steady_clock::time_point last_depth_time{};
  };

  EventSink& sink;
  std::shared_ptr<HttpClient> http;
  std::unordered_map<Symbol, std::unique_ptr<Book>> books;
  std::atomic<bool> running{false};
  std::mutex mutex;
  std::condition_variable condition;
  std::thread websocket;
  std::thread snapshots;
  bool started{false};
  bool connected{false};

  Impl(EventSink& sink, std::shared_ptr<HttpClient> http) : sink(sink), http(std::move(http)) {
    if (!this->http) { throw std::invalid_argument("Binance HTTP client is required"); }
    for (const auto& symbol : this->http->config().symbols) {
      books.emplace(symbol, std::make_unique<Book>(InstrumentId{symbol, "BINANCE"}, sink));
    }
  }

  void emit(RuntimeMessage event) {
    if (!sink.send(std::move(event))) { throw std::runtime_error("Binance data ingress rejected"); }
  }

  bool pause(std::chrono::milliseconds duration) {
    std::unique_lock lock(mutex);
    condition.wait_for(lock, duration, [&] { return !running.load(); });
    return running.load();
  }

  void reset() {
    const std::lock_guard lock(mutex);
    connected = false;
    for (auto& [symbol, book] : books) {
      book->ready.store(false);
      book->last_event_ns = 0;
      book->request = book->tracker.reset();
      emit(BookSyncStatus{{symbol, "BINANCE"}, false, nowNs()});
    }
  }

  void receive(const std::string& frame) {
    const auto parsed = protocol::parseMarketMessage(frame);
    std::visit([&](const auto& message) {
      using T = std::decay_t<decltype(message)>;
      if constexpr (!std::is_same_v<T, protocol::IgnoredMessage>) {
        const auto found = books.find(message.symbol);
        if (found == books.end()) { return; }
        const InstrumentId id{message.symbol, "BINANCE"};
        const auto now = nowNs();
        const auto timestamp = [&] {
          if constexpr (std::is_same_v<T, protocol::BookTicker>) {
            return message.transaction_time_ms.value_or(message.event_time_ms.value_or(
                static_cast<std::int64_t>(now / 1'000'000)));
          } else if constexpr (std::is_same_v<T, protocol::Trade>) {
            return message.trade_time_ms;
          } else { return message.event_time_ms; }
        }();
        const auto time = millisecondsToNs(timestamp);
        if constexpr (std::is_same_v<T, protocol::DepthUpdate>) {
          OrderBookDeltas deltas{id, {}, message.final_update_id, time, now};
          const auto side = [&](const auto& levels, OrderSide direction) {
            for (const auto& level : levels) {
              const auto size = Quantity::fromString(level.quantity);
              deltas.deltas.push_back(OrderBookDelta{id, size.isZero() ? BookAction::Delete : BookAction::Update,
                  {direction, Price::fromString(level.price), size, 0}, 0, message.final_update_id, time, now});
            }
          };
          side(message.bids, OrderSide::Buy);
          side(message.asks, OrderSide::Sell);
          if (!deltas.deltas.empty()) { deltas.deltas.back().flags |= kBookFlagLast; }
          const std::lock_guard lock(mutex);
          auto& book = *found->second;
          book.last_event_ns = time;
          book.last_depth_time = std::chrono::steady_clock::now();
          if (const auto request = book.tracker.handleDeltas(std::move(deltas), message.first_update_id)) {
            book.ready.store(false);
            emit(BookSyncStatus{id, false, now});
            book.request = request;
            condition.notify_all();
          }
        } else if constexpr (std::is_same_v<T, protocol::BookTicker>) {
          emit(QuoteTick{id, Price::fromString(message.bid_price), Price::fromString(message.ask_price),
              Quantity::fromString(message.bid_quantity), Quantity::fromString(message.ask_quantity), message.update_id, time});
        } else if constexpr (std::is_same_v<T, protocol::Trade>) {
          emit(TradeTick{id, Price::fromString(message.price), Quantity::fromString(message.quantity),
              message.buyer_is_maker ? AggressorSide::Seller : AggressorSide::Buyer,
              "BINANCE-" + message.symbol + "-" + std::to_string(message.trade_id),
              static_cast<std::uint64_t>(message.trade_id), time, now});
        } else if constexpr (std::is_same_v<T, protocol::KlineUpdate>) {
          const auto& kline = message.kline;
          if (!kline.closed) { return; }
          emit(Bar{{id, 60'000'000'000}, Price::fromString(kline.open), Price::fromString(kline.high),
                   Price::fromString(kline.low), Price::fromString(kline.close), Quantity::fromString(kline.volume),
                   millisecondsToNs(kline.close_time_ms), now});
        }
      }
    }, parsed);
  }

  void runWebsocket() {
    auto delay = http->config().reconnect_delay;
    while (running.load()) {
      try {
        reset();
        std::string streams;
        for (const auto& symbol : http->config().symbols) {
          auto lower = symbol;
          std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
            return static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
          });
          for (const auto* suffix : {"@depth@100ms", "@bookTicker", "@trade", "@kline_1m"}) {
            if (!streams.empty()) { streams += '/'; }
            streams += lower + suffix;
          }
        }
        http->transport()->stream(http->config().marketUrl() + "/stream?streams=" + streams, "", running,
            [&] {
              const std::lock_guard lock(mutex);
              connected = true;
              condition.notify_all();
              delay = http->config().reconnect_delay;
            },
            [&](const std::string& frame) { receive(frame); }, http->config().request_timeout);
      } catch (const std::exception&) {
        if (running.load()) { spdlog::warn("Binance market connection lost; rebuilding books"); }
      }
      reset();
      if (!pause(delay)) { break; }
      delay = std::min(delay * 2, std::chrono::milliseconds(30000));
    }
  }

  void runSnapshots() {
    while (running.load()) {
      Symbol symbol;
      SnapshotRequestId request = 0;
      {
        std::unique_lock lock(mutex);
        condition.wait_for(lock, std::chrono::seconds(1), [&] {
          if (!running.load()) { return true; }
          if (!connected) { return false; }
          for (const auto& [id, book] : books) {
            static_cast<void>(id);
            if (book->request) { return true; }
          }
          return false;
        });
        if (!running.load()) { break; }
        if (!connected) { continue; }
        for (auto& [id, book] : books) {
          if (book->ready.load() && std::chrono::steady_clock::now() - book->last_depth_time >=
                                      http->config().book_stale_timeout) {
            book->ready.store(false);
            book->request = book->tracker.reset();
            emit(BookSyncStatus{{id, "BINANCE"}, false, nowNs()});
          }
        }
        for (const auto& [id, book] : books) {
          if (book->request) { symbol = id; request = *book->request; break; }
        }
        if (symbol.empty()) { continue; }
      }
      bool accepted = false;
      try {
        auto snapshot = http->depth(symbol);
        const std::lock_guard lock(mutex);
        auto& book = *books.at(symbol);
        if (!running.load() || !connected || !book.request || *book.request != request) { continue; }
        if (book.last_event_ns != 0) { snapshot.ts_event = book.last_event_ns; }
        accepted = book.tracker.acceptSnapshot(request, snapshot);
        if (accepted) {
          book.request.reset();
          book.last_depth_time = std::chrono::steady_clock::now();
          // Report synchronization completion after all snapshot and replay writes.
          emit(BookSyncStatus{{symbol, "BINANCE"}, true, nowNs()});
          book.ready.store(true);
        }
      } catch (const std::exception&) {
        if (running.load()) { spdlog::warn("Binance depth snapshot failed for {}; retrying", symbol); }
      }
      if (!accepted && !pause(http->config().reconnect_delay)) { break; }
    }
  }
};

DataClient::DataClient(EventSink& sink, std::shared_ptr<HttpClient> http)
    : impl_(std::make_unique<Impl>(sink, std::move(http))) {}
DataClient::~DataClient() { stop(); }
const std::string& DataClient::clientId() const { return impl_->http->config().data_client_id; }
void DataClient::start() {
  if (impl_->started) { throw std::logic_error("Binance data client can only start once"); }
  impl_->started = true;
  impl_->running.store(true);
  impl_->snapshots = std::thread([this] { impl_->runSnapshots(); });
  impl_->websocket = std::thread([this] { impl_->runWebsocket(); });
}
void DataClient::requestStop() {
  impl_->running.store(false);
  impl_->condition.notify_all();
}
void DataClient::stop() {
  requestStop();
  if (impl_->websocket.joinable()) { impl_->websocket.join(); }
  if (impl_->snapshots.joinable()) { impl_->snapshots.join(); }
}
bool DataClient::ready(const InstrumentId& id) const {
  const auto found = impl_->books.find(id.symbol);
  return id.venue == "BINANCE" && found != impl_->books.end() && found->second->ready.load();
}
}  // namespace trading::binance
