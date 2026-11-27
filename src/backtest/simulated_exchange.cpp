#include "backtest/simulated_exchange.h"

#include <algorithm>
#include <boost/multiprecision/cpp_int.hpp>
#include <limits>
#include <stdexcept>

namespace trading {
namespace {
VenueOrderId venueId(const ClientOrderId& id) { return "SIM-" + id; }
std::uint64_t available(const auto& entry) {
  return entry.historical_size - entry.consumed;
}
}  // namespace

SimulatedExchange::SimulatedExchange(SimulatedExchangeConfig config,
                                     BacktestClock& clock, EventSink& sink)
    : config_(std::move(config)), clock_(clock), sink_(sink) {
  if (venue().empty() || accountId().empty() || clientId().empty() ||
      config_.maker_fee_rate.raw() < 0 || config_.taker_fee_rate.raw() < 0) {
    throw std::invalid_argument("invalid simulated exchange config");
  }
}

void SimulatedExchange::addInstrument(const Instrument& instrument) {
  if (instrument.id.venue != venue() || instruments_.contains(instrument.id)) {
    throw std::invalid_argument("invalid or duplicate simulated instrument");
  }
  instruments_.emplace(instrument.id, instrument);
  books_.try_emplace(instrument.id);
}

SimulatedExchange::Levels& SimulatedExchange::levels(Book& book,
                                                     OrderSide side) {
  return side == OrderSide::Buy ? book.bids : book.asks;
}

void SimulatedExchange::emit(RuntimeMessage event) {
  if (!sink_.send(std::move(event))) {
    throw std::runtime_error("simulation event delivery failed");
  }
}

void SimulatedExchange::submit(const SubmitOrder& order) {
  // Even zero latency is queued: callbacks observe a fully settled match.
  clock_.scheduleAfterNs(config_.submit_latency_ns,
                         [this, order] { arrive(order); });
}

void SimulatedExchange::cancel(const CancelOrder& order) {
  clock_.scheduleAfterNs(config_.cancel_latency_ns,
                         [this, id = order.client_order_id] { cancelNow(id); });
}

void SimulatedExchange::validateSequence(const Book& book,
                                         std::uint64_t sequence,
                                         bool snapshot) const {
  if (sequence == 0 ||
      (book.initialized &&
       (snapshot ? sequence < book.sequence : sequence <= book.sequence))) {
    throw std::invalid_argument(
        "MBO sequence is zero, duplicate or out of order");
  }
  if (!snapshot && !book.initialized) {
    throw std::invalid_argument(
        "MBO replay must begin with a complete snapshot");
  }
}

void SimulatedExchange::removeHistorical(Book& book, BookOrderId id) {
  const auto found = book.historical.find(id);
  if (found == book.historical.end()) {
    return;
  }
  auto& prices = levels(book, found->second.side);
  auto level = prices.find(found->second.price);
  level->second.available -= available(*found->second.entry);
  level->second.queue.erase(found->second.entry);
  if (level->second.queue.empty()) {
    prices.erase(level);
  }
  book.historical.erase(found);
}

void SimulatedExchange::apply(Book& book, const OrderBookDelta& delta,
                              bool snapshot) {
  if (delta.action == BookAction::Clear) {
    while (!book.historical.empty()) {
      removeHistorical(book, book.historical.begin()->first);
    }
    for (auto& [price, level] : book.bids) {
      static_cast<void>(price);
      level.snapshot_tail.reset();
    }
    for (auto& [price, level] : book.asks) {
      static_cast<void>(price);
      level.snapshot_tail.reset();
    }
    return;
  }
  if (delta.action == BookAction::Delete) {
    removeHistorical(book, delta.order.order_id);
    return;
  }
  const auto& order = delta.order;
  const auto existing = book.historical.find(order.order_id);
  std::uint64_t consumed = 0;
  if (existing != book.historical.end()) {
    const auto loc = existing->second;
    consumed = std::min(loc.entry->consumed, order.size.raw());
    // Size reductions retain priority; size increases and repricing rejoin at
    // tail.
    if (loc.side == order.side && loc.price == order.price &&
        order.size.raw() <= loc.entry->historical_size) {
      auto& level = levels(book, loc.side).at(loc.price);
      level.available -= available(*loc.entry);
      loc.entry->historical_size = order.size.raw();
      loc.entry->consumed = std::min(loc.entry->consumed, order.size.raw());
      level.available += available(*loc.entry);
      return;
    }
    removeHistorical(book, order.order_id);
  }
  auto& level = levels(book, order.side)[order.price];
  if (order.size.raw() - consumed >
      std::numeric_limits<std::uint64_t>::max() - level.available) {
    throw std::overflow_error("MBO level quantity overflow");
  }
  auto position = level.queue.end();
  if (snapshot) {
    // Historical snapshot liquidity is ahead of existing simulated orders.
    position = level.snapshot_tail ? std::next(*level.snapshot_tail)
                                   : level.queue.begin();
  }
  const auto entry = level.queue.insert(
      position, Entry{order.order_id, {}, order.size.raw(), consumed});
  if (snapshot) {
    level.snapshot_tail = entry;
  }
  level.available += order.size.raw() - consumed;
  book.historical.emplace(order.order_id,
                          Location{order.side, order.price, entry});
}

void SimulatedExchange::process(const OrderBookDeltas& data) {
  auto& book = books_.at(data.instrument_id);
  if (data.deltas.empty() || (data.deltas.back().flags & kBookFlagLast) == 0) {
    throw std::invalid_argument("incomplete MBO event group");
  }
  const bool snapshot = (data.deltas.front().flags & kBookFlagSnapshot) != 0;
  validateSequence(book, data.sequence, snapshot);
  // Validate only touched IDs, avoiding a copy of the full MBO book per event.
  std::unordered_map<BookOrderId, std::optional<BookOrder>> touched;
  bool cleared = false;
  std::uint64_t previous = 0;
  const auto& instrument = instruments_.at(data.instrument_id);
  for (std::size_t i = 0; i < data.deltas.size(); ++i) {
    const auto& delta = data.deltas[i];
    if (delta.instrument_id != data.instrument_id ||
        delta.ts_init != data.ts_init || delta.ts_event != data.ts_event ||
        delta.sequence < previous || delta.sequence > data.sequence ||
        delta.sequence == 0 ||
        ((delta.flags & kBookFlagSnapshot) != 0) != snapshot ||
        ((delta.flags & kBookFlagLast) != 0) != (i + 1 == data.deltas.size()) ||
        (snapshot && ((i == 0 && delta.action != BookAction::Clear) ||
                      (i != 0 && delta.action != BookAction::Add)))) {
      throw std::invalid_argument("invalid MBO event group metadata");
    }
    previous = delta.sequence;
    if (delta.action == BookAction::Clear) {
      cleared = true;
      touched.clear();
      continue;
    }
    const auto& order = delta.order;
    if (order.order_id == 0) {
      throw std::invalid_argument("MBO order ID is zero");
    }
    if (!touched.contains(order.order_id)) {
      const auto found = book.historical.find(order.order_id);
      if (!cleared && found != book.historical.end()) {
        const auto& loc = found->second;
        touched.emplace(order.order_id,
                        BookOrder{loc.side, loc.price,
                                  Quantity::fromRaw(loc.entry->historical_size),
                                  order.order_id});
      } else {
        touched.emplace(order.order_id, std::nullopt);
      }
    }
    auto& state = touched.at(order.order_id);
    if ((delta.action == BookAction::Add && state) ||
        (delta.action != BookAction::Add && !state)) {
      throw std::invalid_argument(
          "duplicate Add or unknown Update/Delete MBO order ID");
    }
    if (delta.action == BookAction::Delete) {
      state.reset();
      continue;
    }
    if ((order.side != OrderSide::Buy && order.side != OrderSide::Sell) ||
        order.price.raw() <= 0 || order.size.isZero() ||
        instrument.tick_size.raw() <= 0 || instrument.lot_size.isZero() ||
        order.price.raw() % instrument.tick_size.raw() != 0 ||
        order.size.raw() % instrument.lot_size.raw() != 0) {
      throw std::invalid_argument("invalid MBO price or quantity");
    }
    state = order;
  }
  if (previous != data.sequence) {
    throw std::invalid_argument("MBO group sequence mismatch");
  }
  for (const auto& delta : data.deltas) {
    apply(book, delta, snapshot);
  }
  book.sequence = data.sequence;
  book.initialized = true;
  const auto historicalBest = [](const Levels& prices,
                                 bool bid) -> std::optional<Price> {
    const auto has_history = [](const Level& level) {
      return std::any_of(
          level.queue.begin(), level.queue.end(),
          [](const auto& entry) { return entry.historical_id != 0; });
    };
    if (bid) {
      for (auto it = prices.rbegin(); it != prices.rend(); ++it) {
        if (has_history(it->second)) {
          return it->first;
        }
      }
    } else {
      for (const auto& [price, level] : prices) {
        if (has_history(level)) {
          return price;
        }
      }
    }
    return std::nullopt;
  };
  const auto bid = historicalBest(book.bids, true);
  const auto ask = historicalBest(book.asks, false);
  if (bid && ask && *bid > *ask) {
    throw std::invalid_argument("crossed historical MBO book");
  }
}

void SimulatedExchange::fill(const SubmitOrder& order, Price price,
                             std::uint64_t quantity, bool maker) {
  using boost::multiprecision::cpp_int;
  const auto& instrument = instruments_.at(order.instrument_id);
  const auto rate = maker ? config_.maker_fee_rate : config_.taker_fee_rate;
  const cpp_int fee_raw =
      cpp_int(price.raw()) * quantity * instrument.contract_multiplier.raw() *
      rate.raw() / (cpp_int(Price::kScale) * Price::kScale * Price::kScale);
  if (fee_raw > std::numeric_limits<std::int64_t>::max()) {
    throw std::overflow_error("simulated fee overflow");
  }
  const auto fee = Money::fromRaw(fee_raw.convert_to<std::int64_t>(),
                                  instrument.quote_currency);
  emit(OrderFilled{order.client_order_id, venueId(order.client_order_id),
                   order.instrument_id, order.side, Quantity::fromRaw(quantity),
                   price, clientId() + "-FILL-" + std::to_string(++fill_id_),
                   fee, clock_.nowNs()});
}

std::uint64_t SimulatedExchange::match(Book& book, const SubmitOrder& order,
                                       std::uint64_t leaves, bool execute,
                                       bool maker) {
  auto& prices = levels(
      book, order.side == OrderSide::Buy ? OrderSide::Sell : OrderSide::Buy);
  const auto consume = [&](Price price, Level& level) {
    if (leaves == 0 ||
        (order.order_type == OrderType::Limit &&
         (order.side == OrderSide::Buy ? price > order.limit_price
                                       : price < order.limit_price))) {
      return false;
    }
    if (!execute) {
      leaves -= std::min(leaves, level.available);
      return true;
    }
    for (auto& entry : level.queue) {
      if (leaves == 0) {
        break;
      }
      if (entry.historical_id == 0) {
        continue;
      }  // No simulated self matching.
      const auto amount = std::min(leaves, available(entry));
      if (amount == 0) {
        continue;
      }
      entry.consumed += amount;
      level.available -= amount;
      leaves -= amount;
      fill(order, price, amount, maker);
    }
    return true;
  };
  if (order.side == OrderSide::Buy) {
    for (auto& [price, level] : prices) {
      if (!consume(price, level)) {
        break;
      }
    }
  } else {
    for (auto it = prices.rbegin(); it != prices.rend(); ++it) {
      if (!consume(it->first, it->second)) {
        break;
      }
    }
  }
  return leaves;
}

void SimulatedExchange::arrive(const SubmitOrder& order) {
  if (!instruments_.contains(order.instrument_id) || order.quantity.isZero() ||
      !submitted_ids_.insert(order.client_order_id).second) {
    emit(OrderRejected{order.client_order_id,
                       "invalid or duplicate simulated order", clock_.nowNs()});
    return;
  }
  auto& book = books_.at(order.instrument_id);
  if (!book.initialized) {
    emit(OrderRejected{order.client_order_id,
                       "historical MBO book is not initialized",
                       clock_.nowNs()});
    return;
  }
  emit(OrderAccepted{order.client_order_id, venueId(order.client_order_id),
                     clock_.nowNs()});
  if (order.time_in_force == TimeInForce::Fok &&
      match(book, order, order.quantity.raw(), false) != 0) {
    emit(OrderCanceled{order.client_order_id, "FOK insufficient liquidity",
                       clock_.nowNs()});
    return;
  }
  const auto leaves = match(book, order, order.quantity.raw(), true);
  if (leaves == 0) {
    return;
  }
  if (order.order_type == OrderType::Market ||
      order.time_in_force != TimeInForce::Gtc) {
    emit(OrderCanceled{order.client_order_id, "unfilled immediate remainder",
                       clock_.nowNs()});
    return;
  }
  auto& level = levels(book, order.side)[order.limit_price];
  auto& queue = level.queue;
  const auto entry =
      queue.insert(queue.end(), Entry{0, order.client_order_id, 0, 0});
  ++level.own_count;
  orders_.emplace(order.client_order_id,
                  RestingOrder{order, leaves,
                               Location{order.side, order.limit_price, entry}});
}

void SimulatedExchange::eraseOrder(const ClientOrderId& id) {
  const auto found = orders_.find(id);
  if (found == orders_.end()) {
    return;
  }
  auto& prices = levels(books_.at(found->second.order.instrument_id),
                        found->second.location.side);
  auto level = prices.find(found->second.location.price);
  level->second.queue.erase(found->second.location.entry);
  --level->second.own_count;
  if (level->second.queue.empty()) {
    prices.erase(level);
  }
  orders_.erase(found);
}

void SimulatedExchange::cancelNow(const ClientOrderId& id) {
  if (!orders_.contains(id)) {
    emit(OrderCancelRejected{id, "order is not resting at cancel arrival",
                             clock_.nowNs()});
    return;
  }
  eraseOrder(id);
  emit(OrderCanceled{id, "simulated cancel", clock_.nowNs()});
}

std::pair<OrderBookDeltas, TradeTick> SimulatedExchange::process(
    const MboExecution& data) {
  // 1. 校验回放顺序及被执行的历史挂单：必须已知、成交量合法且不超过
  // 历史剩余量。价格和被动方向从该挂单的位置取得。
  auto& book = books_.at(data.instrument_id);
  validateSequence(book, data.sequence, false);
  const auto found = book.historical.find(data.order_id);
  if (found == book.historical.end() || data.quantity.isZero() ||
      data.trade_id.empty() ||
      data.quantity.raw() > found->second.entry->historical_size ||
      data.quantity.raw() %
              instruments_.at(data.instrument_id).lot_size.raw() !=
          0) {
    throw std::invalid_argument("invalid MBO execution or unknown order ID");
  }
  const auto location = found->second;
  auto& level = levels(book, location.side).at(location.price);
  auto& target = *location.entry;
  // 2. 抵扣策略先前已模拟吃掉的流动性，避免同一份量再次驱动成交。
  // 剩余 budget 是本次历史执行可用于撮合排在目标挂单前的策略单的量。
  const auto already_consumed = std::min(target.consumed, data.quantity.raw());
  auto budget = data.quantity.raw() - already_consumed;
  // 3. 只检查同档位中排在目标历史挂单之前的节点，按队列顺序成交策略单。
  // 若途中还有未耗尽的历史挂单，则本次执行未遵循这个队列的 FIFO 顺序；
  // 无法证明后方策略单会成交，因此 blocked 后不再撮合后续策略单。
  bool blocked = false;
  std::vector<ClientOrderId> completed;
  for (auto it = level.queue.begin();
       level.own_count != 0 && it != location.entry && budget != 0; ++it) {
    if (it->historical_id != 0) {
      blocked = blocked || available(*it) != 0;
      continue;
    }
    if (blocked) {
      continue;
    }
    auto& resting = orders_.at(it->client_id);
    const auto amount = std::min(budget, resting.leaves);
    resting.leaves -= amount;
    budget -= amount;
    // 策略单此前已挂在簿上，按 maker 计费并发送 OrderFilled。
    fill(resting.order, location.price, amount, true);
    if (resting.leaves == 0) {
      completed.push_back(it->client_id);
    }
  }
  // 4. 历史簿仍按原始成交量减量，与策略本次实际成交多少无关。
  // 同步抵扣 consumed，并用更新前后的可用量维护档位 available。
  level.available -= available(target);
  target.historical_size -= data.quantity.raw();
  target.consumed -= already_consumed;
  level.available += available(target);
  const auto size = Quantity::fromRaw(target.historical_size);
  const auto action = size.isZero() ? BookAction::Delete : BookAction::Update;
  // 遍历结束后再移除已耗尽的历史单和已完全成交的策略单，避免遍历时
  // 删除队列节点；未完全成交的策略单保留原排队位置。
  if (size.isZero()) {
    removeHistorical(book, data.order_id);
  }
  for (const auto& id : completed) {
    eraseOrder(id);
  }
  book.sequence = data.sequence;
  // 5. 返回历史执行对应的公开簿 Update/Delete 和行情 TradeTick，交给
  // BacktestEngine 发布。主动方向取被动挂单方向的反面；TradeTick 本身
  // 不再触发撮合，策略成交回报已由上面的 fill 单独发送。
  OrderBookDelta delta{
      data.instrument_id,
      action,
      BookOrder{location.side, location.price, size, data.order_id},
      kBookFlagLast,
      data.sequence,
      data.ts_event,
      data.ts_init};
  return {OrderBookDeltas{data.instrument_id,
                          {delta},
                          data.sequence,
                          data.ts_event,
                          data.ts_init},
          TradeTick{data.instrument_id, location.price, data.quantity,
                    location.side == OrderSide::Buy ? AggressorSide::Seller
                                                    : AggressorSide::Buyer,
                    data.trade_id, data.sequence, data.ts_event, data.ts_init}};
}

void SimulatedExchange::matchResting(const InstrumentId& instrument_id) {
  auto& book = books_.at(instrument_id);
  // Traverse only levels containing crossing orders, preserving FIFO at each
  // price.
  const auto collect = [&](Levels& prices, std::optional<Price> opposite,
                           OrderSide side) {
    std::vector<ClientOrderId> candidates;
    if (!opposite) {
      return candidates;
    }
    const auto add = [&](const auto& level) {
      for (const auto& entry : level.queue) {
        if (!entry.client_id.empty()) {
          candidates.push_back(entry.client_id);
        }
      }
    };
    if (side == OrderSide::Buy) {
      for (auto it = prices.rbegin();
           it != prices.rend() && it->first >= *opposite; ++it) {
        add(it->second);
      }
    } else {
      for (auto it = prices.begin();
           it != prices.end() && it->first <= *opposite; ++it) {
        add(it->second);
      }
    }
    return candidates;
  };
  const auto bestAvailable = [](const Levels& prices,
                                bool bid) -> std::optional<Price> {
    if (bid) {
      for (auto it = prices.rbegin(); it != prices.rend(); ++it) {
        if (it->second.available != 0) {
          return it->first;
        }
      }
    } else {
      for (const auto& [price, level] : prices) {
        if (level.available != 0) {
          return price;
        }
      }
    }
    return std::nullopt;
  };
  auto candidates =
      collect(book.bids, bestAvailable(book.asks, false), OrderSide::Buy);
  auto sells =
      collect(book.asks, bestAvailable(book.bids, true), OrderSide::Sell);
  candidates.insert(candidates.end(), sells.begin(), sells.end());
  for (const auto& id : candidates) {
    auto& resting = orders_.at(id);
    resting.leaves = match(book, resting.order, resting.leaves, true, true);
    if (resting.leaves == 0) {
      eraseOrder(id);
    }
  }
}

void SimulatedExchange::cancelAll() {
  // Sort by ID so end-of-run events do not depend on unordered_map iteration.
  std::vector<ClientOrderId> ids;
  for (const auto& [id, order] : orders_) {
    static_cast<void>(order);
    ids.push_back(id);
  }
  std::sort(ids.begin(), ids.end());
  for (const auto& id : ids) {
    cancelNow(id);
  }
}
}  // namespace trading
