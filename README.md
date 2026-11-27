# EasyTrader

See [architecture.md](architecture.md) for component boundaries, threading,
and event-by-event flow diagrams.

A small live-trading architecture inspired by NautilusTrader. It demonstrates:

- a `TradingKernel` which owns the shared engines, state, messaging, and trader;
- ports-and-adapters boundaries for runtime ingress and execution clients;
- one core `folly::EventBase` thread for all mutable trading state;
- typed, synchronous `MessageBus` dispatch inside the core thread;
- an `Actor` lifecycle abstraction;
- multiple asynchronous producers feeding one consumer through
  three unbounded `folly::UMPSCQueue` inputs for system, execution, and market data;
- application logging through `spdlog` with configurable levels;
- fake market data and execution clients running on a Folly CPU executor;
- a Binance Spot HTTPS/WSS adapter with book recovery, order reconciliation,
  multi-asset balances, and durable order identities;
- cache-first market data handling and risk-before-execution order handling;
- exact fixed-point prices and quantities with up to nine decimal places;
- cached instrument definitions and account state used by risk checks;
- bounded, newest-first quote, trade, and bar histories;
- indexed order lifecycle state from submission through terminal events;
- currency-aware balances, net positions, fees, and realized PnL by account
  and instrument;
- quote-driven unrealized PnL, mark value, net exposure, and account equity;
- managed public order books for L1 MBP, L2 MBP, and L3 MBO data;
- atomic depth snapshots, incremental book deltas, and cache-backed strategy
  access;
- an order-book imbalance strategy which submits FOK limit orders synchronously
  and publishes signals for observation;
- separate TWAP and VWAP algorithms with exact lot-size allocation and core-thread timers;
- Python strategies executing through embedded CPython on the same core thread.

## Modules

All headers and implementation files live together under `src`.

- `model`: exact value types, domain events, commands, and public order books.
- `common`: actor, message bus, event-sink port, and live event-loop primitives.
- `cache`: instrument, market-data, order, account, position, and public-book
  state.
- `data`, `risk`, `execution`, `portfolio`: trading domain engines; `execution`
  also contains the independent TWAP and VWAP algorithms.
- `system`: the common `TradingKernel`, strategy manager, and live `TradingNode`.
  Named client factories supply adapters, metadata, and routing to the same Node.
- `trading`: strategy actors, including the order-book imbalance example.
- `adapters`: shared order-book synchronization, with fake clients in `fake/`
  and Binance Spot clients in `binance/`.
- `python`: the optional embedded interpreter, strategy bridge, and Python API.

## Build

Dependencies are installed with Homebrew:

```bash
brew install folly spdlog boost openssl@3 pybind11 python@3.14 ninja
```

Link the installed static libraries into the workspace:

```bash
mkdir -p third_party/folly/lib third_party/spdlog/lib third_party/fmt/lib third_party/openssl/lib
ln -s "$(brew --prefix folly)/lib/libfolly.a" third_party/folly/lib/libfolly.a
ln -s "$(brew --prefix spdlog)/lib/libspdlog.a" third_party/spdlog/lib/libspdlog.a
ln -s "$(brew --prefix fmt)/lib/libfmt.a" third_party/fmt/lib/libfmt.a
ln -s "$(brew --prefix openssl@3)/lib/libcrypto.a" third_party/openssl/lib/libcrypto.a
ln -s "$(brew --prefix openssl@3)/lib/libssl.a" third_party/openssl/lib/libssl.a
```

Blade is installed from its official repository:

```bash
git clone https://github.com/blade-build/blade-build.git
./blade-build/install
```

Ensure its Python is visible:

```bash
export PATH="/opt/homebrew/opt/python@3.14/libexec/bin:$HOME/bin:$PATH"
```

Then build, test, and run:

```bash
blade build //...
blade run //:core_test
blade run //:trading_node_test
blade run //:book_sync_test
blade run //:trading_demo
blade run //:twap_test
blade run //:twap_demo
blade run //:vwap_test
blade run //:vwap_demo
blade run //:scheduled_execution_test
```

The build enables `-Wall -Wextra -Wpedantic -Werror`. Homebrew headers are
treated as system headers. Folly, compiled spdlog, and its external fmt dependency
are declared as Blade prebuilt static libraries. The unbounded queue references `glog` symbols,
which are linked through `BLADE_ROOT`; Blade's declared-dependency check reports
these symbols as warnings on this macOS setup.

## MBO backtesting

Backtests reuse the live kernel with a virtual nanosecond clock and a simulated
exchange. Stream MBO snapshots, order updates, cancellations and explicit
executions from CSV; simulate FIFO queue position, latency, partial fills,
GTC/IOC/FOK limits, market sweeps and maker/taker fees.

```bash
blade build //:backtest_demo //:backtest_test
./blade-bin/backtest_demo examples/data/mbo.csv
./blade-bin/backtest_test
```

See [MBO backtesting](docs/backtesting.md) for the CSV contract, strategy API,
matching assumptions, performance benchmark and supported scope.

## Python strategies

The optional `python_strategy` library embeds CPython 3.14 with pybind11. Run the
included Python strategy and its integration tests from the repository root:

```bash
blade build //:python_demo //:python_strategy_test
./blade-bin/python_demo python/strategies
./blade-bin/python_strategy_test tests/python
```

The [example strategy](python/strategies/example_strategy.py) submits one limit
order on its first quote. The demo checks the filled order and final position 1.
See [Python strategy execution](architecture.md#python-strategy-execution) for
the callback API, threading, and object lifetime rules. The current build uses
Homebrew's Python 3.14 headers and library path. Blade's symbol checker does not
resolve this custom library path and reports Python symbols as warnings; the
Python targets explicitly declare `#python3.14` and link the interpreter.

## VWAP execution

TWAP and VWAP share `ScheduledExecutionAlgorithm`, which executes an
`ExecutionPlan` of child quantities and delays, tracks progress, and stops
timers on cancellation or failure. Each algorithm implements only `createPlan`:
TWAP allocates equal time slices; VWAP allocates expected-volume buckets.

VWAP splits a target using an explicit expected-volume profile supplied by the
strategy. Each weight represents one equal-duration time bucket. For example:

```cpp
SubmitOrder order{
    "VWAP-1", InstrumentId{"BTC-USD", "SIM"}, OrderSide::Buy,
    Quantity::fromString("6"), Price::fromString("100.05"), "my-strategy"};
order.time_in_force = TimeInForce::Ioc;
order.exec_algorithm_id = "VWAP";
order.vwap = VwapConfig{std::chrono::milliseconds(100), {1, 2, 3}};
context().submitOrder(order);
```

This submits quantities 1, 2, and 3 at 0, 100, and 200 ms. Quantities are rounded
in exact instrument lots, empty buckets are skipped, and undersized allocations
are merged. Every child passes through routing and risk checks. Query progress
with `kernel.vwapExecution("VWAP-1")` or `node.vwapExecution("VWAP-1")`;
`kernel.cancelVwap("VWAP-1")` stops future submissions.

The current algorithm supports IOC/FOK limit orders with a fixed limit price.
It uses the supplied volume forecast throughout execution; it does not estimate
the profile from live trade ticks. See [VWAP execution](architecture.md#vwap-execution)
for rounding, timing, and failure rules. `vwap_demo` checks three filled children
and final position 6.

## Binance Spot

The Binance observer defaults to testnet and public data. It loads instrument
filters and subscribes to diff depth, book ticker, trades, and closed one-minute
bars. It does not install a trading strategy.

```bash
blade build //:binance_demo //:binance_adapter_test //:binance_protocol_test
./blade-bin/binance_adapter_test
./blade-bin/binance_protocol_test
./blade-bin/binance_demo --public-check
./blade-bin/binance_demo --symbol BTCUSDT --seconds 30
```

`--mainnet` selects the live exchange. `--execution` additionally enables the
authenticated order client and account synchronization, using `BINANCE_API_KEY`
and `BINANCE_API_SECRET` from the environment. The observer still submits no
orders. Applications register `binance::SpotClientFactory` with the common
`TradingNode` and attach their own strategies. Simulation uses `FakeClientFactory`
through the same Node; `makeFakeNodeConfig()` configures the included fake demos.
See [Client factories and Node lifecycle](architecture.md#client-factories-and-node-lifecycle)
for composing multiple adapters and adding new ones.
See [Binance Spot adapter](architecture.md#binance-spot-adapter) for supported
orders, recovery behavior, persistence, and live accounting semantics.

## Logging

Application logs use [spdlog](https://github.com/gabime/spdlog). The examples
configure synchronous console output with timestamps, severity, and thread IDs.
The default level is `info`: order acceptances, fills, signals, and final positions
are visible; quote updates use `debug`, and order denials and rejections use `warn`.
Prices, quantities, and positions are formatted through their exact `toString()`
representations.

Set `SPDLOG_LEVEL` when launching an example:

```bash
SPDLOG_LEVEL=debug blade run //:trading_demo
SPDLOG_LEVEL=warn blade run //:twap_demo
```

Applications embedding the core configure spdlog themselves. Folly's internal
`glog` dependency remains linked separately from application logging.
