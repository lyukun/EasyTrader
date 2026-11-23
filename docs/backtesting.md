# MBO backtesting

`BacktestEngine` reuses the live `TradingKernel`: strategies, routing, risk,
execution algorithms, order state, positions, fees and portfolio valuation all
run through the same components. `SimulatedExchange` implements `ExecutionClient`;
`BacktestClock` implements `Scheduler`. There are no worker threads or sleeps.
The architecture follows the parent project's backtest engine, simulated venue,
and shared kernel boundaries.

Build and run from the repository root:

```bash
blade build //:backtest_demo //:backtest_test
./blade-bin/backtest_demo examples/data/mbo.csv
./blade-bin/backtest_test
./blade-bin/backtest_test --benchmark 1000000
```

The example places a buy for 2 at the first best bid, behind historical order
101. Historical order 102 arrives later. Executing 101 advances the queue;
executions against 102 then fill the simulated buy in two parts. The result is
position 2, cash 999799.98 USD, fees 0.02 USD and equity 999999.98 USD.
`backtest_demo [csv_path] [symbol] [venue]` uses fixed BTC/USD instrument filters
and a fixed example strategy. For other instruments, configure the actual
currency, tick and lot sizes in an application using the API below.

## CSV contract

The exact header is:

```csv
ts_event,ts_init,sequence,symbol,venue,action,side,price,quantity,order_id,flags,trade_id
```

| Field | Meaning |
| --- | --- |
| `ts_event` | Venue timestamp in unsigned integer nanoseconds. |
| `ts_init` | Receive/replay timestamp in nanoseconds, at least `ts_event`. |
| `sequence` | Positive event sequence for this instrument. |
| `symbol`, `venue` | Instrument identity; register every instrument before starting. |
| `action` | `C` clear, `A` add, `U` absolute size/price update, `D` cancel/delete, `E` execution. |
| `side` | `B` bid, `S` ask for A/U/D. Blank for C/E. |
| `price` | Exact decimal price for A/U. D may use 0; E derives the price from the resting ID. |
| `quantity` | Absolute displayed size for A/U; executed size for E; 0 for C/D. |
| `order_id` | Positive historical resting order ID, scoped to the instrument. 0 for C. |
| `flags` | Bit 0 (`1`) ends the event group; bit 1 (`2`) marks a snapshot. |
| `trade_id` | Required historical execution identifier for E. Blank for other actions. |

A complete initial snapshot is mandatory for each instrument. It starts with C,
followed by A rows, all carrying the snapshot flag; its last row has flags 3.
All rows in one group share instrument, `ts_event` and `ts_init`. Their sequences
are nondecreasing; the final sequence is the group's sequence. Only the final
row carries the Last flag. E is a standalone row with flags 1. Decimal price and
quantity must align with registered instrument ticks and lots.

Groups must arrive in nondecreasing `ts_init` order across all instruments.
Equal-time groups keep file order. After initialization, sequence numbers must
strictly increase per instrument. A replacement snapshot may repeat the current
sequence, but cannot decrease it; normalize venue sequence resets before replay.
Sequences need not be contiguous, since source feeds may include other record
types. A/U/D refer to known IDs except that A must introduce a new ID. Invalid
input aborts the run and the engine cannot resume after an error.

E **itself** reduces or deletes the historical resting order and emits its
informational `TradeTick`. Do not also supply the U/D caused by the same
execution. D and downward U advance the queue without filling simulated orders.
Separate `TradeTick` inputs in the C++ API update strategies and valuation only;
they cannot generate another simulated fill. CSV supports C/A/U/D/E exclusively.

The reader handles LF/CRLF and skips blank lines. It uses unquoted CSV with no
embedded commas. Errors include the row number. It retains at most one complete
event group, capped at one million rows, rather than loading the file into RAM.

## API and event ordering

```cpp
#include <fstream>
#include "backtest/backtest_engine.h"

trading::SimulatedExchangeConfig config;
config.submit_latency_ns = 50'000;
config.cancel_latency_ns = 30'000;
config.maker_fee_rate = trading::Decimal::fromString("0.0001");
config.taker_fee_rate = trading::Decimal::fromString("0.0002");
trading::BacktestEngine engine(config);
engine.addInstrument(instrument);
engine.addAccount(account); // ID/venue match config; external_balances=false
engine.addStrategy(std::make_unique<MyStrategy>(engine.clock()));
std::ifstream file("mbo.csv");
trading::MboCsvDataSource source(file);
const auto result = engine.run(source);
const auto equity = engine.kernel().portfolio().equity(config.account_id);
```

Instrument, account and strategy registration must precede `start()`/`run()`.
Use `engine.clock().nowNs()` when stamping strategy commands or when a strategy
needs current simulation time. `run()` starts the trader at the first input
timestamp. Startup submissions are processed before the first market group and
are rejected if its book is not yet initialized; strategies normally submit
from market-data callbacks.

Each group follows this order:

1. Advance virtual time to `ts_init`, processing earlier pending commands and
   all timers due at or before that time. Ties run in timer insertion order.
2. Apply the historical group to the simulated venue and shared public book.
3. Publish book callbacks, update valuation and publish a derived quote if both
   historical sides are present. E also publishes a trade.
4. Deliver queued acceptances/fills/cancellations through `ExecutionEngine`.
   It updates cache/account/positions before strategy receipt callbacks.
5. Settle submissions and cancellations created by callbacks at zero latency.

The exchange queues receipts even at zero latency. A strategy can submit a
hedge or cancel from an order callback without modifying an active matching
iterator. TWAP/VWAP timers use the same virtual clock. Equal-time market groups
are processed one at a time, settling strategy orders between groups.

For externally managed streams, call `start(start_ns)`, `process(BacktestData)`
repeatedly, then `finish()`. No orders or timers are flushed past the current
batch between calls. `finish(end_ns)` or `run(source, end_ns)` advances timers
only through the explicit horizon. Without an end timestamp, EOF is the cutoff.
The engine stops algorithms and strategies, cancels resting orders, and expires
submissions whose arrival is beyond the cutoff. Final positions remain open for
valuation. Construct a new engine for each independent run.

## Matching and performance

Limit GTC/IOC/FOK and market orders are supported. Takers sweep historical
liquidity in price/FIFO order, respecting limit prices. IOC and market remainders
cancel; FOK first checks the complete available sweep and consumes nothing if
insufficient. Simulated orders do not match each other. A historical quote
crossing a previously resting order fills it with maker fees; arrival-time
crossing orders receive taker fees. Fees use fixed-point notional, contract
multiplier and the configured nonnegative rate, in quote currency.

At one price, historical and simulated entries share a FIFO queue. Size
reductions preserve exchange priority; a price change or size increase moves
that historical ID to the tail. The public `OrderBook` preserves its existing
same-price update behavior; execution priority belongs to the simulated venue.
Snapshots reset consumption and conservatively rebase own orders behind all
snapshot orders. E fills simulated entries before its target, sharing that
execution's volume across own orders. If unconsumed historical liquidity remains
ahead of an own order, an execution against a later ID provides insufficient
FIFO evidence and that own order stays unfilled.

Simulated takers leave the historical public book unchanged. The venue records
consumed size per historical ID so another simulated order cannot reuse it.
Size updates preserve consumed volume, bounded by the new size. Historical
executions first retire volume already consumed by simulated takers. Delete
removes the record; a fresh Add or snapshot provides fresh liquidity.

Both books use ordered price maps, linked queues and hashed ID-to-node indexes.
MBO updates/deletes do not scan all orders at one price; shared level totals
update incrementally. Snapshot construction is linear in same-price queue size.
Matching visits crossed levels and queue entries needed for execution. A later
target execution with own orders at that price can scan its queue prefix.
Strategy `bids()`/`asks()` queries still return copied level snapshots; requesting
full depth in every callback can dominate runtime. The synthetic benchmark
measures the full replay path with 10,000 same-price historical orders and
one-order updates. It excludes CSV parsing and user strategy computation.

Memory for input is bounded, but shared cache retains all orders, fills and
positions for reporting, and active historical books retain live MBO IDs.
Large trading runs therefore need memory proportional to strategy activity.

## Current boundaries

One engine supports one venue/account and multiple registered instruments and
strategies. Accounting and cash/margin/net-position rules follow the shared
portfolio; there is no FX conversion, derivatives settlement, hidden liquidity,
auction matching or alternate venue priority policy. This is historical replay:
simulated trades do not alter the subsequent historical order flow.

Market-buy risk uses the worst displayed sweep price with a 1% reserve. It is
indicative pricing: delayed arrivals can encounter different prices. Limit
orders reserve their limit notional. Fees and latency-driven price changes can
exceed a tight cash budget; shared accounting rejects any fill making balances
invalid and aborts the run. Use marketable IOC limits to control execution price
and supply sufficient account cash for fees. No production dataset or feed
adapter is bundled; normalize your venue's records to the CSV contract first.
