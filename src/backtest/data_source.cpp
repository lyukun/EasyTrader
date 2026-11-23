#include "backtest/data_source.h"

#include <charconv>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace trading {
namespace {
constexpr std::string_view kHeader =
    "ts_event,ts_init,sequence,symbol,venue,action,side,price,quantity,order_"
    "id,flags,trade_id";
std::vector<std::string_view> split(std::string_view line) {
  std::vector<std::string_view> fields;
  while (true) {
    const auto comma = line.find(',');
    fields.push_back(line.substr(0, comma));
    if (comma == std::string_view::npos) {
      break;
    }
    line.remove_prefix(comma + 1);
  }
  if (fields.size() != 12) {
    throw std::invalid_argument("expected 12 CSV fields");
  }
  return fields;
}
std::uint64_t number(std::string_view value) {
  std::uint64_t result = 0;
  const auto parsed =
      std::from_chars(value.data(), value.data() + value.size(), result);
  if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) {
    throw std::invalid_argument("invalid unsigned CSV integer");
  }
  return result;
}
OrderSide side(std::string_view value) {
  if (value == "B") {
    return OrderSide::Buy;
  }
  if (value == "S") {
    return OrderSide::Sell;
  }
  throw std::invalid_argument("CSV side must be B or S");
}
BookAction action(std::string_view value) {
  if (value == "A") {
    return BookAction::Add;
  }
  if (value == "U") {
    return BookAction::Update;
  }
  if (value == "D") {
    return BookAction::Delete;
  }
  if (value == "C") {
    return BookAction::Clear;
  }
  throw std::invalid_argument("CSV action must be A, U, D, C or E");
}
}  // namespace

MboCsvDataSource::MboCsvDataSource(std::istream& stream) : stream_(stream) {
  std::string header;
  if (!std::getline(stream_, header)) {
    throw std::invalid_argument("missing MBO CSV header");
  }
  if (!header.empty() && header.back() == '\r') {
    header.pop_back();
  }
  if (header != kHeader) {
    throw std::invalid_argument("invalid MBO CSV header");
  }
}

std::optional<BacktestData> MboCsvDataSource::next() {
  OrderBookDeltas group{};
  std::string row;
  try {
    while (std::getline(stream_, row)) {
      ++line_;
      if (!row.empty() && row.back() == '\r') {
        row.pop_back();
      }
      if (row.empty()) {
        continue;
      }
      const auto fields = split(row);
      const auto ts_event = number(fields[0]);
      const auto ts_init = number(fields[1]);
      const auto sequence = number(fields[2]);
      InstrumentId id{std::string(fields[3]), std::string(fields[4])};
      const auto flags_value = number(fields[10]);
      if (id.empty() || flags_value > (kBookFlagLast | kBookFlagSnapshot)) {
        throw std::invalid_argument("invalid CSV instrument or flags");
      }
      const auto flags = static_cast<std::uint8_t>(flags_value);
      if (fields[5] == "E") {
        if (!group.deltas.empty() || flags != kBookFlagLast) {
          throw std::invalid_argument(
              "execution must be its own complete event group");
        }
        return MboExecution{id,
                            number(fields[9]),
                            Quantity::fromString(fields[8]),
                            std::string(fields[11]),
                            sequence,
                            ts_event,
                            ts_init};
      }
      const auto book_action = action(fields[5]);
      BookOrder order{OrderSide::Buy, {}, {}, 0};
      if (book_action != BookAction::Clear) {
        order = BookOrder{side(fields[6]), Price::fromString(fields[7]),
                          Quantity::fromString(fields[8]), number(fields[9])};
      }
      if (group.deltas.empty()) {
        group.instrument_id = id;
        group.ts_event = ts_event;
        group.ts_init = ts_init;
      } else if (id != group.instrument_id || ts_init != group.ts_init ||
                 ts_event != group.ts_event) {
        throw std::invalid_argument(
            "MBO group spans instruments or timestamps");
      }
      group.sequence = sequence;
      group.deltas.push_back(OrderBookDelta{id, book_action, order, flags,
                                            sequence, ts_event, ts_init});
      if (group.deltas.size() > 1'000'000) {
        throw std::invalid_argument("MBO group exceeds row limit");
      }
      if ((flags & kBookFlagLast) != 0) {
        return group;
      }
    }
    if (stream_.bad() || (!stream_.eof() && stream_.fail())) {
      throw std::runtime_error("MBO CSV read failed");
    }
    if (!group.deltas.empty()) {
      throw std::invalid_argument("unterminated MBO CSV group");
    }
    return std::nullopt;
  } catch (const std::exception& error) {
    throw std::runtime_error("MBO CSV line " + std::to_string(line_) + ": " +
                             error.what());
  }
}
}  // namespace trading
