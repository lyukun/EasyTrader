# Architecture

This document describes the components, runtime boundaries, and event flows of
the C++ trading core. The design is inspired by NautilusTrader, but the diagrams
below describe only the components and behavior implemented in this repository.

The editable Mermaid source is
[docs/architecture/architecture.mermaid.md](docs/architecture/architecture.mermaid.md).

## System boundary

One `TradingNode` instance is the live system boundary. It owns the adapter
executor, concrete adapters, and `LiveEventLoop`. Its `TradingKernel` owns the
shared cache, portfolio, engines, message bus, and trader. External adapters may
produce events concurrently, but all mutable trading state is processed serially
on the core thread.

Applications configure strategies and run the node:

```cpp
trading::TradingNode node(trading::makeFakeNodeConfig());
node.addStrategy(std::make_unique<trading::OrderBookImbalanceStrategy>(config));
node.run();
```

`BacktestEngine` provides the historical runtime boundary. It owns the same
`TradingKernel`, a virtual `BacktestClock` implementing `Scheduler`, and a
`SimulatedExchange` implementing `ExecutionClient`. CSV event groups run on one
thread; exchange receipts enter its local `EventSink` queue and are dispatched
after matching settles. Historical L3 books remain separate from simulated
liquidity consumption and exchange FIFO queues. See
[MBO backtesting](docs/backtesting.md) for event ordering, data and matching rules.

The architecture follows five main rules:

1. `TradingKernel` is the common core and owns every shared trading component.
2. Adapters depend on `EventSink` and `ExecutionClient` ports, not core internals.
3. Every cross-thread event enters through `LiveEventLoop`.
4. Engines update state before publishing an event to strategies.
5. `MessageBus` callbacks run synchronously on the core thread.

## System architecture

![System architecture](docs/architecture/system-architecture.svg)

Like the upstream NautilusTrader diagram, this view shows logical engine
boundaries. In the live runtime, adapter events first cross `EventSink` and
`LiveEventLoop`, as shown in the threading diagram below.

The diagram uses the same top-level shape as NautilusTrader: adapters surround a
kernel containing the engines, portfolio, trader, cache, and messaging. The
arrows show logical dependencies, not separate worker threads. Every kernel
component and strategy callback runs on the same core thread.

## Component responsibilities

| Component | Responsibility | Does not own |
| --- | --- | --- |
| `TradingNode` | Live runtime, adapter composition, and lifecycle | Trading rules |
| `EventSink` | Adapter-facing port for runtime messages | Scheduling policy |
| `LiveEventLoop` | Three unbounded MPSC inputs, domain FIFO and priority dispatch | Domain validation |
| `TradingKernel` | Common-core ownership and typed runtime dispatch | Venue protocol logic |
| `DataEngine` | Validates data, updates the cache, then publishes | Portfolio accounting |
| `RiskEngine` | Pre-trade validation, trading state, inflight reservations | Venue acceptance |
| `ExecutionEngine` | Execution-client routing and order lifecycle handling | Account calculations |
| `ScheduledExecutionAlgorithm` | Plan validation, child submission, timers, primary progress, cancellation | Quantity allocation policy, venue protocol logic |
| `TwapAlgorithm` | Equal time slice plan with exact lot allocation | Timer state, child lifecycle |
| `VwapAlgorithm` | Volume-profile slice plan with bucket gaps | Timer state, child lifecycle, volume forecasting |
| `Scheduler` | Core-thread timed callbacks and cancellation | Trading decisions |
| `Portfolio` | Valuation, fill accounting, positions, PnL, and equity | Long-term persistence |
| `Cache` | In-memory state, indexes, histories, books, atomic fill commit | Accounting policy |
| `MessageBus` | Synchronous typed publish/subscribe on the owner thread | Cross-thread transport |
| `Trader` | Strategy registration, startup, shutdown, and context injection | Engine state |
| `PythonRuntime` | Embedded CPython lifetime and core-thread ownership | Trading rules |
| `PythonStrategy` | Python lifecycle and event callbacks through the strategy interface | Engine state |

## Client factories and Node lifecycle

`TradingNode` in `system` is shared by simulation and live adapters. Its runtime
configuration contains executor size, optional run duration,
central risk configuration, and named `ClientFactory` registrations. It has no
exchange-specific members or protocol branches. Zero duration runs until `stop()`.

A factory creates fresh `ClientComponents` for each node using `ClientContext`
(`EventSink` and the shared I/O executor). Components include instruments,
accounts, book definitions, default notional limits, data clients, execution
clients and routing, and an optional callback to cancel shared network resources.
Grouping one venue's components permits its data and execution clients to share
an HTTP client while the node remains independent of their implementation.
Factories construct clients without starting background workers or emitting events.

```cpp
trading::TradingNodeConfig runtime;
runtime.run_duration = std::chrono::seconds(30);
runtime.addClientFactory("SIM", std::make_shared<trading::FakeClientFactory>());
runtime.addClientFactory("BINANCE",
    std::make_shared<trading::binance::SpotClientFactory>(binance_config));
trading::TradingNode node(runtime);
node.addStrategy(std::make_unique<MyStrategy>());
node.run();
```

Node registers all instruments and accounts before books and execution routes.
Factory names and client IDs must be unique. Duplicate definitions, missing
execution accounts, conflicting venue routes, or multiple default routes fail
before starting clients. Multiple execution clients on one venue may be registered,
but only one can claim the venue route; select others by execution client ID.
Explicit central risk limits override factory defaults. Public-data-only nodes
need no account or execution client. Kernel also supports direct composition
without an initial default execution client.

`DataClient` and `ExecutionClient` implement `ClientLifecycle`: `start`,
`requestStop`, and `stop`. Node starts strategy subscriptions, execution clients,
then data clients. `requestStop` must be nonblocking and wake workers; `stop` waits
for client-owned workers. Synchronous clients can use the default no-op lifecycle.
Node owns and joins the shared Folly executor, including work from fake clients.

Shutdown halts new submissions, stops execution-algorithm timers, requests every
client to stop, cancels shared I/O, waits for clients and the executor, drains
final events on the core thread, and finally stops strategies. Start failures and
stop failures use this same cleanup path; one client's failure does not skip
cleanup of the others. The original startup or callback error is preserved.
`stop()` may be requested from another thread, and each Node can run only once.
Nodes and strategies are constructed and destroyed on their owning core thread.

The simulation convenience function `makeFakeNodeConfig()` selects a
`FakeClientFactory` and a 500 ms run. Simulation tick count,
tick interval, and notional defaults live in `FakeClientConfig`, rather than in
the generic runtime config. `SpotClientFactory` selects Binance clients;
`execution_enabled=false` creates only public market data. Adapter-specific Node
subclasses are not required.

## Threading and dispatch

![Threading and dispatch](docs/architecture/threading-and-dispatch.svg)

`FakeMarketDataClient` and `FakeExecutionClient` run work on
`folly::CPUThreadPoolExecutor`. They send domain events through `EventSink`
instead of mutating the cache or portfolio or calling strategy handlers.

`LiveEventLoop` has three unbounded `folly::UMPSCQueue` inputs, all consumed
on the same core thread. Events are classified by domain:

| Queue | Events |
| --- | --- |
| System | `TradingStateChanged` |
| Execution | All order lifecycle and recovery events, `AccountState`, `ExecutionConnectivity` |
| Market data | `QuoteTick`, `TradeTick`, `Bar`, `OrderBookDeltas`, `OrderBookDepth`, `BookSyncStatus` |

Before each dispatch the loop checks system, execution, then market data, matching
the parent's biased channel selection. Each queue preserves its dequeue order;
there is no global FIFO across domains. Connectivity stays with execution events,
and book synchronization status stays with book data, preserving their producer
order within each domain. An execution event can bypass a market-data backlog,
including when it arrives during a drain. A higher-priority event arriving after
its queue was checked waits for the next selection; the current handler completes
synchronously.

Each drain handles at most 128 events, then schedules a continuation through
`EventBase` so timers and other callbacks can run between drains. Selection uses
strict domain priority, with no per-domain quota; sustained system or execution
traffic can delay market data, as in the parent runner. All domains share one
wakeup reservation, and shutdown flushing drains all three queues. Handler errors
stop the loop and propagate to its caller.

`send()` returns `true` after enqueueing. All three queues are unbounded;
sustained producer overload grows memory usage, and allocation failures propagate
to the caller.

`MessageBus` asserts thread ownership. Strategies call
`context().submitOrder(order)` synchronously on the core thread. The context
invokes `TradingKernel::submitOrder` directly, including routing, risk checks,
and the execution-client call. TWAP and VWAP targets enter their algorithms
synchronously; their child orders run on the core thread, immediately or through
timers according to the execution plan.
Order submission stays synchronous; incoming market data, execution events,
and trading-state events enter their domain queues.

Local route and risk denials publish `OrderDenied` before `submitOrder` returns.
Strategy request state must therefore be established before submission. Venue
acceptance and fills arrive asynchronously through the adapter event queue.

An order is correlated by `client_order_id`, so its submission, acceptance, and
fills may be produced by different executor tasks.

`TradingKernel` registers the portfolio and risk handlers before any strategy
can subscribe. Price events therefore update portfolio valuations, and order
events refresh risk reservations, before strategy callbacks observe them.

## Event routing overview

`RuntimeMessage` is a closed `std::variant`. The following diagram covers every variant
currently accepted by `TradingKernel::dispatch`.

![Event routing overview](docs/architecture/event-routing-overview.svg)

`OrderBookImbalanceSignal` is an internal `MessageBus` publication, not a
`RuntimeMessage` variant. It is produced synchronously by the example
strategy after it reads the updated public book.

## Market-data event flows

### Quote and trade ticks

![Quote and trade flow](docs/architecture/quote-and-trade-flow.svg)

State is current before publication. Long positions use the bid and short
positions use the ask. Without a quote, valuation falls back to the latest
trade and then the latest accepted bar close.

### Bars

![Bar flow](docs/architecture/bar-flow.svg)

### Public order books

![Public order book flow](docs/architecture/public-order-book-flow.svg)

Strategies declare the public books they require when they start:

```cpp
context().ensureOrderBook(
    trading::InstrumentId{"BTC-USD", "SIM"}, trading::BookType::L2Mbp);
```

`OrderBookDepth` atomically initializes or replaces the current book.
`OrderBookDeltas` applies `Add`, `Update`, `Delete`, and `Clear` operations.
Strategy callbacks read the updated book through the cache:

```cpp
const auto* book = kernel.cache().orderBook(
    trading::InstrumentId{"BTC-USD", "SIM"});
const auto best_bid = book->bestBidPrice();
const auto best_ask = book->bestAskPrice();
```

`BookSyncTracker` belongs to the adapter and maintains one instrument's stream
position, snapshot request ownership, and bounded recovery buffer. It uses
update ID ranges for MBP frames with absolute level sizes: `first_sequence`
comes from the wire frame and `OrderBookDeltas::sequence` is its final ID.
Venue-specific linkage rules belong in the adapter.

The tracker suppresses duplicate and stale updates, and claims a snapshot
request when a range leaves a gap. The adapter fetches and retries that request,
passing its `SnapshotRequestId` to `acceptSnapshot`. `cancelSnapshot` releases an
abandoned request so a later update can claim recovery again. `reset` clears
stream progress and invalidates earlier requests. The adapter must discard
frames from obsolete transport connections before passing them to the tracker.

A snapshot is accepted only when it bridges all buffered updates and covers
any updates evicted from the buffer. It becomes a snapshot-flagged `Clear`
followed by `Add` operations, with `kBookFlagLast` on the closing delta. An empty
snapshot is a single flagged `Clear`. Snapshot and replay writes share the
tracker lock, preventing concurrent ingress from inserting a live update
between them. `EventSink` must enqueue these writes without calling downstream
handlers synchronously. Empty wire updates advance sequencing without
publishing an empty domain batch.

`DataEngine` requires complete groups ending in `kBookFlagLast`, validates
snapshot group structure, and publishes each group after updating the cached
book. It does not enforce wire sequence continuity or fetch snapshots.
Recovery replay produces one callback per event group; the tracker's `Synced`
state describes adapter progress, not a core-thread acknowledgement or trading
pause. The fake market client uses this synchronization path for its initial
snapshot and normal updates.

## Order event flows

### Submit order

This path describes direct orders and each child submitted by TWAP or VWAP.
Algorithm primary orders enter the algorithm before any client submission.

![Submit order flow](docs/architecture/submit-order-flow.svg)

`SubmitOrder` is a request passed directly to the synchronous submission API;
it is not a `RuntimeMessage`. The call returns after local processing and client
submission, while venue acceptance and fills still arrive later as events.

The call returns `void`; invariant errors propagate as exceptions. Applications
composing a kernel can call `kernel.submitOrder(order)` on the core thread.
Calls from a different thread are rejected before cache mutation.

Routing priority is explicit `ExecutionClientId`, then the client registered for
the instrument venue, then the default client. The selected client determines
the account used by risk, accounting, and order indexes.

Each `ExecutionClient` exposes an `ExecutionClientId`, `AccountId`, and `Venue`.
`SubmitOrder` selects an optional execution client rather than carrying an
account ID:

```cpp
SubmitOrder order{
    "ORDER-1",
    InstrumentId{"BTC-USD", "SIM"},
    OrderSide::Buy,
    Quantity::fromString("1"),
    Price::fromString("100"),
    "strategy-1",
    ExecutionClientId{"SIM-EXEC-2"},
};
```

One strategy can select different accounts through their execution clients.
Multiple clients for the same venue require explicit selection unless one is
installed as that venue's route.

### Pre-trade risk

Orders enter the cache as `Initialized` before risk evaluation. Admitted orders
become `Submitted`; local validation failures produce `OrderDenied`.

`RiskEngineConfig::max_notional_per_order` stores quote-currency limits by
`InstrumentId`. Notional uses exact arithmetic over price, quantity, and the
instrument contract multiplier. Cash-account checks require the account
currency to match the instrument quote currency.

The engine reserves cash for open buys and position quantity for open sells.
Later orders therefore see settled state and unreflected inflight exposure.
Reservations follow leaves quantity after updates and partial fills, and are
released for filled, canceled, denied, rejected, or expired orders.

Cash accounts cannot open short positions. `Reducing` orders must not cross
through a position; margin accounts leave funding and leverage checks to a
future margin model.

### Accepted, updated, canceled, denied, rejected, and expired

![Order lifecycle flow](docs/architecture/order-lifecycle-flow.svg)

This shared path covers:

- `OrderAccepted`: submitted to accepted, records the venue order ID.
- `OrderUpdated`: changes quantity, price, and leaves quantity for an open order.
- `OrderCanceled`: moves an open order to canceled.
- `OrderDenied`: records a local risk failure for a cached order.
- `OrderRejected`: records an external venue or broker rejection.
- `OrderExpired`: moves an open order to expired.

Local route failure is the exception: because no execution client and account
can be resolved, `TradingKernel` publishes `OrderDenied` directly without adding
an order to the cache.

### Filled

`OrderFilled` has a stronger consistency boundary than other lifecycle events
because one fill changes the order, account, and position together.

![Fill flow](docs/architecture/fill-flow.svg)

All validation and allocation completes before the cache changes domain state.
If price, quantity, fee currency, balance, or arithmetic validation fails, the
order, account, position, and fill registry remain unchanged.

## Control event flows

### Trading state

![Trading state flow](docs/architecture/trading-state-flow.svg)

`Active` permits orders that pass normal validation. `Reducing` permits only
valid reduce-only orders. `Halted` denies every new order.

### Shutdown

![Shutdown flow](docs/architecture/shutdown-flow.svg)

Shutdown is a runtime lifecycle operation, not a domain event in
`RuntimeMessage`.

## Strategy lifecycle and internal signals

![Strategy lifecycle](docs/architecture/strategy-lifecycle.svg)

Strategies are registered only while the trader is `Ready`. Startup follows
registration order; shutdown and partial-start rollback use reverse order.
Strategies subscribe to typed `MessageBus` events during `start()` and may
publish internal signals synchronously.

`Trader` injects the shared strategy context and rejects duplicate strategy IDs.

The included order-book imbalance strategy follows this path:

![Order book imbalance signal flow](docs/architecture/order-book-imbalance-signal-flow.svg)

`OrderBookImbalanceStrategy` compares sizes at the best bid and ask. When the
configured ratio is crossed, it publishes `OrderBookImbalanceSignal` and submits
a FOK limit order: buy at the best ask when bids are larger, sell at the best
bid otherwise. Quantity is capped by the thinner side and `max_signal_size`.
Cooldown and this strategy's inflight orders suppress repeat triggers.
`submitCount()` includes requests denied by local risk. Signal subscribers
observe the decision; the strategy itself submits the order. This example does
not claim a trading edge.

## Python strategy execution

`PythonStrategy` implements the existing C++ `Strategy` interface. `Trader`
registers, starts, and stops it alongside native strategies. The bridge subscribes
to typed `MessageBus` events and calls a cached Python method for each event.
Python callbacks execute on the same core thread as the engines:

```text
DataEngine -> MessageBus -> PythonStrategy -> Python on_quote
Python context.submit_order -> StrategyContext -> TradingKernel::submitOrder
```

Applications construct a shared interpreter before creating Python strategies:

```cpp
auto runtime = std::make_shared<trading::PythonRuntime>("python/strategies");
trading::TradingNode node(trading::makeFakeNodeConfig());
node.addStrategy(std::make_unique<trading::PythonStrategy>(
    runtime, "python-example", "example_strategy", "ExampleStrategy"));
node.run();
```

The constructor imports the module and instantiates its class without arguments.
Strategy IDs come from the C++ registration. Methods may be omitted or set to
`None`; other values must be callable:

| Python method | Arguments | Trigger |
| --- | --- | --- |
| `on_start` | `context` | Strategy startup, after event subscriptions are installed |
| `on_stop` | None | Shutdown or rollback after a partial start |
| `on_quote` | `QuoteTick` | Quote publication after cache and valuation updates |
| `on_order_accepted` | `OrderAccepted` | Venue acceptance after the order is updated |
| `on_order_filled` | `OrderFilled` | Fill publication after order and portfolio commit |
| `on_order_denied` | `OrderDenied` | Local route or risk denial |
| `on_order_rejected` | `OrderRejected` | Venue rejection |

Callbacks receive the same publications as native subscribers. A strategy can
filter events by instrument or client order ID. The first binding supports
quotes and these order events; trade ticks, bars, order books, and Python TWAP
configuration are outside this initial API.

The embedded `easytrader` module exposes `InstrumentId`, `Price`, `Quantity`,
`Decimal`, `Money`, `OrderSide`, `TimeInForce`, and a limit-order `SubmitOrder`.
Prices and quantities are constructed with `from_string`; Python `float` values
are not accepted. Fixed-point values expose exact `raw`, `precision`, string
formatting, and comparisons.

The context provides four operations:

- `submit_order(order)` copies the request, sets the registered strategy ID, and
  invokes synchronous C++ routing, risk checks, and execution-client submission.
- `quote(instrument_id)` returns the latest cached quote or `None`.
- `order(client_order_id)` returns the cached order state or `None`.
- `position(account_id, instrument_id)` returns the settled position or `None`.

Events and query results are read-only copies. Python can retain them after a
callback or kernel destruction without holding references into the cache.
The context itself checks core-thread ownership before touching engine state,
including for reads. Python background threads cannot query or submit through
it. Queries remain available during `on_stop`, but new submissions are disabled;
the context becomes invalid after stopping, even if Python retains it.

Local denial can reenter Python before `submit_order` returns, including from
`on_start`. Strategies must establish request state before submission. The
bridge holds no mutex across Python callbacks and retains the existing engine's
synchronous behavior.

`PythonRuntime` releases the GIL while C++ runs and waits. The bridge acquires it
for Python calls and Python object destruction. Strategies retain shared
ownership of the runtime, so the interpreter outlives their Python references.
Construction, strategy management, and final interpreter destruction must occur
on the core thread. Only one embedded interpreter can run at a time; an already
initialized external interpreter is rejected.

Python exceptions become C++ errors containing the strategy ID, hook name, and
traceback. Callback failures follow the existing event-loop stop and cleanup
path; start failures use `Trader` rollback. Long calculations or blocking I/O
inside a Python callback delay all other core-thread work. The embedded
interpreter provides no process isolation or callback timeout.

## Cache state and portfolio queries

Instruments and accounts are registered before processing market data or
orders. `FakeClientFactory` installs the demo `BTC-USD.SIM` instrument, `SIM-001`
account, and `SIM-EXEC` execution client. Custom composition roots register
definitions and clients through `TradingKernel::addInstrument`, `addAccount`,
and `addExecutionClient`.

`InstrumentId` combines a `Symbol` and `Venue`. `InstrumentId{"BTC-USD", "SIM"}`
renders as `BTC-USD.SIM`, keeping identical symbols from different venues as
distinct cache keys.

Quote and trade histories use `CacheConfig::tick_capacity`; bar histories use
`bar_capacity`. Index zero is the newest value. A bar with the same type and
event timestamp replaces the current value. An older bar is ignored and not
published.

Orders retain filled and leaves quantities, average fill price, accumulated
fees, timestamps, venue IDs, and terminal reasons. Secondary indexes support
queries by instrument, strategy, account, venue order ID, and lifecycle state.
Positions retain signed quantity, average open price, net realized PnL, fees,
and open/close timestamps:

```cpp
const auto* account = kernel.cache().account("SIM-001");
const auto* position = kernel.cache().positionForInstrument(
    "SIM-001", trading::InstrumentId{"BTC-USD", "SIM"});
const auto recent_trades =
    kernel.cache().trades(trading::InstrumentId{"BTC-USD", "SIM"});
```

`Money` couples balances, fees, and PnL to a `Currency`. `AccountBalance`
separates total, free, and locked money, although current cash accounting keeps
locked money at zero. Risk reservations track inflight exposure separately.

`Portfolio` exposes `unrealizedPnl`, `realizedPnl`, `totalPnl`, `markValue`,
`netExposure`, and `equity` queries. Valuation follows the
[quote and trade flow](#quote-and-trade-ticks); the atomic fill boundary and
missing-price behavior are described in the
[state consistency guarantees](#state-consistency-guarantees).

## State consistency guarantees

- The core thread serializes all engine and strategy state transitions.
- Market data and books are updated before their events are published.
- Execution lifecycle state is updated before strategy callbacks run.
- A new fill commits order, account, position, and fill identity as one logical
  transition.
- Exact fill replay is idempotent; conflicting reuse of a trade ID is rejected.
- Missing valuation prices produce `std::nullopt`, not a zero valuation.
- Prices, quantities, money, PnL, and fees use fixed-point arithmetic.
- `Money` rejects arithmetic across different currencies.

These guarantees are in-memory guarantees. The current core has no durable
cache backing, event store, startup reconciliation, or external message-bus
backing.

## Current scope compared with NautilusTrader

The component boundaries intentionally resemble NautilusTrader, but this core
implements a smaller surface:

- One serialized runtime context, with no separate backtest/live kernels.
- Typed in-process publish/subscribe only; no request/response or external bus.
- In-memory cache only; no database persistence or restart reconstruction.
- Public order books only; no own-order book.
- Net positions only; no hedging OMS or multiple position IDs per instrument.
- Cash-style linear accounting only; no FX conversion, derivative settlement,
  inverse/quanto PnL, margin, leverage, or liquidation model.
- No execution reconciliation, emulation, or throttling.
- Limit-order TWAP and forecast-profile VWAP algorithms; no market-order pricing
  or automatic child retries.

Unsupported behavior should be rejected explicitly rather than approximated by
the implemented cash and linear-product rules.

## Scheduled execution

TWAP and VWAP derive from `ScheduledExecutionAlgorithm`. Each implements
`createPlan(order, instrument)` and returns an `ExecutionPlan`, a vector of
`ExecutionSlice{quantity, delay_before}`. The common base owns all mutable
execution schedules and child ID mappings. This follows the parent project's
separation between algorithm policy and common spawning/lifecycle facilities,
with a smaller base specialized for finite time-slice plans.

`delay_before` is relative to primary submission for the first slice and to the
preceding child submission for later slices. A first delay of zero submits
synchronously. Every subsequent delay is positive. For example:

| Algorithm plan | Quantities | Relative delays | Ideal submission offsets |
| --- | --- | --- | --- |
| TWAP, target 3, interval 100 ms | 1, 1, 1 | 0, 100, 100 ms | 0, 100, 200 ms |
| VWAP, target 4, profile `{0, 1, 0, 3}` | 1, 3 | 100, 200 ms | 100, 300 ms |

The base validates the complete plan before reserving IDs or submitting a child:
the plan must contain 1 to 1024 slices, sum exactly to the primary quantity,
respect instrument quantity limits and lot size, use supported delays, and have
no child ID collisions. `Scheduler::kMaxDelay` defines the common delay bound
used by both plan validation and `LiveEventLoop`.

Each schedule retains one pending timer, its plan, the next slice index, and an
`ExecutionState`. `ExecutionStatus` has `Running`, `Completed`, `Stopped`, and
`Failed`; completion requires actual fills, rather than exhausted timers.
Existing `TwapStatus`/`VwapStatus` and `TwapExecutionState`/`VwapExecutionState`
names are aliases to these common definitions. Kernel and node query APIs and
the two typed algorithm configurations retain their existing signatures.

The base generates child IDs, clears all algorithm parameters from children,
and submits through the kernel's synchronous routing/risk/execution callback.
It handles child events after cache/portfolio updates, cancellation, stop,
submission/timer errors, and callback lifetime guards. A late callback submits
one child and then waits the next planned delay. It does not catch up by issuing
several children at once. `Scheduler` supplies timed callbacks; allocation
policy stays in the concrete algorithms.

`scheduled_execution_test` verifies invalid plan rejection before side effects,
nonuniform delays, child identity, delayed-start cancellation, stale callbacks,
synchronous denial, and initial timer failure. Existing TWAP/VWAP tests cover
allocation and execution outcomes through the kernel.

## TWAP execution

The kernel owns an optional `TwapAlgorithm` when a scheduler is configured.
`TradingNode` supplies `LiveEventLoop` as the scheduler. Algorithm child orders
call the existing synchronous routing/risk/execution path directly.

![TWAP execution flow](docs/architecture/twap-execution-flow.svg)

Strategies select `exec_algorithm_id = "TWAP"` with typed time parameters:

```cpp
SubmitOrder order{
    "TARGET-1", InstrumentId{"BTC-USD", "SIM"}, OrderSide::Buy,
    Quantity::fromString("3"), Price::fromString("100.05"), "my-strategy"};
order.time_in_force = TimeInForce::Ioc;
order.exec_algorithm_id = "TWAP";
order.twap = TwapConfig{
    std::chrono::milliseconds(300), std::chrono::milliseconds(100)};
context().submitOrder(order);
```

This target submits its first child immediately, followed by two children
100 ms apart. Every child passes through client routing and risk checks.

The primary's `TwapExecutionState` is separate from cached venue orders. Child
IDs use the primary ID plus `-E1`, `-E2`, etc.; each child records `exec_spawn_id`.
Primary and planned child IDs remain reserved for the algorithm instance's
lifetime. Children retain the primary limit price, side, strategy ID,
execution-client selection, and reduce-only flag.

Query progress with `kernel.twapExecution("TARGET-1")` or
`node.twapExecution("TARGET-1")`. `submitted_quantity` counts child requests,
including local denials; `filled_quantity` sums actual cached fills. `Completed`
means the target quantity was filled.

Timing and quantity rules:

- Horizon and interval are positive integer milliseconds, with horizon at least
  interval. Requested slice count is `floor(horizon / interval)`.
- Each child is a positive multiple of instrument lot size. Remainder lots go
  to the earliest children; planned quantities sum exactly to the target.
- Slice count is reduced when required by minimum child quantity. Every child
  must also satisfy the instrument maximum.
- Limit orders require IOC or FOK. Market orders and resting GTC orders are
  rejected; NautilusTrader's native TWAP supports market orders.
- Each instance accepts at most 1024 requested slices and 1024 retained
  executions. Live timer intervals fit a 32-bit unsigned millisecond duration.

A denial or an unfilled terminal child stops subsequent submissions and marks
the primary execution `Failed`. A changed child quantity or limit price also
stops the schedule. Automatic retries and restoration of unfilled child quantity
are not implemented. Progress continues to reflect fills of already submitted
children after a stop or failure.

`cancelTwap` cancels future scheduling, not venue orders. Runtime shutdown stops
algorithm timers and prevents new targets. A delayed timer sends one child,
then waits another interval; it does not issue a catch-up burst. The horizon
selects the slice count, not a guaranteed wall-clock completion deadline.

`TradingKernel(client, risk_config, &scheduler)` accepts a custom scheduler;
without one, TWAP requests are denied. `LiveEventLoop` implements the scheduler
with Folly timers. The deterministic test scheduler advances time explicitly.
Timer errors stop the live loop and propagate to its caller.

`TwapExampleStrategy` submits one target on its first quote. `twap_demo` uses
quantity 3, horizon 300 ms, and interval 100 ms, checking three filled children
and final position 3.

Upstream NautilusTrader includes an [EMACrossTWAP test strategy][upstream-twap].
Its backtest acceptance test registers `TwapAlgorithm` and supplies horizon and
interval parameters. The [execution algorithm guide][upstream-algorithms]
describes its primary/spawned order model.

[upstream-twap]: https://github.com/nautechsystems/nautilus_trader/blob/develop/python/tests/strategies/ema_cross_twap.py
[upstream-algorithms]: https://github.com/nautechsystems/nautilus_trader/blob/develop/docs/concepts/execution/algorithms.md

## VWAP execution

`VwapAlgorithm` generates a volume-profile plan for the shared scheduled
execution base, following the parent project's primary/spawned order boundary.
The kernel owns both
algorithms when a scheduler is configured. VWAP receives a typed `VwapConfig`
containing `interval` and `volume_profile`: a vector of nonnegative integer
weights for consecutive equal-duration buckets. The strategy supplies the
forecast, which stays fixed for this execution. The parent currently provides
native TWAP and custom algorithm infrastructure, rather than a native VWAP to
copy.

For a target of 6 with `VwapConfig{100ms, {1, 2, 3}}`, the ideal plan is:

| Bucket | Expected volume weight | Child quantity | Submission offset |
| ------ | ---------------------- | -------------- | ----------------- |
| 0 | 1 | 1 | 0 ms |
| 1 | 2 | 2 | 100 ms |
| 2 | 3 | 3 | 200 ms |

The ideal bucket quantity is `target * weight / sum(weights)`. Allocation uses
integer instrument lots: each bucket first receives the floor of its ideal lot
count, then remaining lots go to the largest fractional remainders. Ties favor
earlier buckets. Exact integer arithmetic covers both large weight sums and
large products. Planned child quantities sum exactly to the target.

Zero allocations produce no child. An allocation below the instrument minimum
carries forward to the next positive allocation until a valid child can be
formed. A final undersized remainder joins the last valid child. This can shift
small portions of the forecast between buckets. The complete plan is validated
before submission; an allocation exceeding the instrument maximum denies the
primary. For example, with lot size 0.1 and minimum quantity 0.3, a target of 1
and weights `{1, 1, 7, 1}` becomes one child of 1 in bucket 2.

Bucket indexes determine delays even when intervening buckets are empty. A
leading empty bucket delays the first submission. For `{0, 1, 0, 3, 0}`, the two
children start at offsets 100 and 300 ms with a 100 ms interval. Later timers
wait the original gap after the preceding submission; a delayed callback sends
one child and preserves the next gap. There is no catch-up burst or guaranteed
wall-clock completion deadline. No timer is retained for trailing empty buckets.

VWAP accepts 1 to 1024 buckets, at least one positive weight, and at most 1024
retained executions. The interval is positive and both it and the full bucket
span must fit the live scheduler's unsigned 32-bit millisecond delay range.
Limit price and target quantity must align to instrument increments. Orders
require IOC or FOK; child orders retain the strategy, side, limit price, client
selection, and reduce-only flag, and clear algorithm parameters before calling
`submitDirect`. Each child goes through current routing and risk checks.

`VwapExecutionState` records the primary, planned child IDs, submitted quantity,
filled quantity, status, and last failure reason. `Completed` means actual fills
reach the target, including after all children were submitted. A route or risk
denial, rejection, cancellation, expiry, changed child quantity/price, or
submission/timer exception stops scheduling and marks the execution `Failed`.
There are no automatic retries; existing child fills continue updating progress
after a failure or stop. `cancelVwap` cancels future timers and marks `Stopped`;
already submitted venue orders remain live. Node shutdown stops both algorithms.

TWAP, VWAP, and direct orders share ID protection. Primaries and planned child
IDs stay reserved for the algorithm instance's lifetime, including children not
yet in the cache. Query VWAP state through `TradingKernel::vwapExecution` or
`TradingNode::vwapExecution`. `VwapExampleStrategy` submits once on its first
quote; `vwap_demo` uses the plan above and verifies final position 6.

## Binance Spot adapter

`adapters/binance` is a separate Blade library over `trading_core`. It follows
the parent Binance adapter's split between market data, execution, HTTP requests,
and adapter-owned synchronization. `SpotClientFactory` provides these clients
and their initialization data to the common `TradingNode`; simulation uses
`FakeClientFactory` through the same runtime and lifecycle.

`Config` defaults to testnet, `BTCUSDT`, public data only, a 1,000-level seed
snapshot, and a per-order notional cap of 100 quote-currency units. Set
`execution_enabled` to connect the authenticated client, and `testnet=false` to
select mainnet. Load HMAC API credentials with `loadCredentialsFromEnvironment()`.
Credentials are never included in adapter logs or order journals.

```cpp
trading::binance::Config config;
config.symbols = {"BTCUSDT", "ETHUSDT"};
config.execution_enabled = true;
config.loadCredentialsFromEnvironment();
config.order_journal_path = ".binance_spot_orders.json";
config.max_notional_per_order = trading::Decimal::fromString("100");
trading::TradingNodeConfig runtime;
runtime.addClientFactory("BINANCE",
    std::make_shared<trading::binance::SpotClientFactory>(config));
trading::TradingNode node(runtime);
// Attach strategies with node.addStrategy(...), then run on this same core thread.
node.run(std::chrono::minutes(1));
```

The demo is an observer: enabling its execution client synchronizes accounts and
orders but does not install a strategy or submit orders. The constructor loads
instrument definitions before starting producers. Symbols are native exchange
symbols such as `BTCUSDT.BINANCE`; only configured symbols are traded or restored.

### Protocol models

`adapters/binance/protocol.h` defines the REST request parameters, response models,
market messages, and user-stream messages. `protocol.cpp` owns JSON field mappings
and serialization. `parse*` functions decode responses and websocket envelopes;
`toJson` encodes modeled response/message fields, and `toParameters` encodes REST
requests. Signed subscription requests have a separate `signaturePayload` with
the WS API's sorted, unescaped fields.

Prices, quantities, and commissions remain decimal strings in protocol models.
Integer IDs retain their full precision, and timestamp field names explicitly
end in `_ms`. Adapter normalization converts these values into core fixed-point
types and nanoseconds. Optional fields model nullable commission assets and
book-ticker timestamps. `ExecutionReport::orderClientOrderId()` resolves the
original client order ID carried by a cancellation report.

`HttpClient` exposes typed `submitOrder`, `cancelOrder`, `queryOrder`, `openOrders`,
and `accountTrades` methods. For example, reconciliation reads
`status.executed_quantity` and `trade.commission_asset`. Market and user messages
use `std::variant`; the execution worker queues typed user messages. Raw exchange
JSON does not enter the order or market-data business logic.

Models cover the fields consumed by the current adapter. Additional JSON fields
are ignored, so encoding a decoded model preserves that projection rather than
the entire original payload. Unsupported event and filter types have explicit
ignored/unknown variants. Venue status strings retain their original values for
business dispatch. The local order journal remains an independent storage format.

`binance_protocol_test` checks wire field names, request formatting, optional and
nullable fields, combined envelopes, cancellation identity, integer/decimal
precision, round trips, and malformed-input handling without credentials.

### Transport and market data

`Transport` is an injectable HTTPS/WSS port. The implementation uses Boost.Beast,
Asio, and OpenSSL with certificate verification, hostname verification, TLS SNI,
bounded messages, operation deadlines, ping/pong handling, and interruptible
stream shutdown. Worker threads perform network I/O; they never access mutable
core cache state. `HttpClient` signs REST query strings, accounts for endpoint
request weight, honors HTTP 429/418 cooldowns, and synchronizes timestamps against
server time. It never automatically retries a mutating request.

`DataClient` subscribes to `@depth@100ms`, `@bookTicker`, `@trade`, and
`@kline_1m` combined streams. Price and quantity strings retain fixed-point
precision. Zero-sized depth levels become deletes, each wire update ends with
`kBookFlagLast`, and an empty update advances adapter sequencing without emitting
an empty domain event. Spot book ticker messages can omit both event type and
event time; receipt time is used in that case. Only closed K lines become bars.

Each symbol owns a `BookSyncTracker`. The websocket reader continues buffering
diffs while a separate worker fetches the REST snapshot. A gap, reconnect, buffer
overflow that needs a newer snapshot, or a stale book starts recovery. The tracker
accepts a snapshot only if it bridges all retained updates. Initial REST depth is
limited by `depth_limit`; levels beyond that seed are known only after updates.

Recovery sends `BookSyncStatus{ready=false}`, the complete clear/add snapshot,
each buffered diff, then `BookSyncStatus{ready=true}`. These messages share the
market-data FIFO queue, so the completion marker cannot overtake the replay. These notifications
describe synchronization progress; they do not control order submission. Strategies
receive each complete snapshot or incremental batch and can submit orders during
recovery replay, subject to normal risk checks and execution-client availability.
The execution client does not consult market-data synchronization state.
A stale book is reseeded after
`book_stale_timeout` even when other streams on the connection remain active.

### Orders, reconciliation, and persistence

`SpotExecutionClient` supports base-quantity LIMIT orders with GTC/IOC/FOK,
base-quantity MARKET orders, and cancellation by client order ID. It uses signed
REST for commands and `userDataStream.subscribe.signature` on WebSocket API for
execution reports and balance events. Spot reduce-only orders are rejected.
Conditional orders, order lists, cancel-replace/amendment, quote-quantity market
orders, margin, futures, and other order types are outside the current core model.
The exchange enforces additional dynamic filters and order-count limits.

REST acknowledgements establish venue order identity; individual fills come from
user reports or `/myTrades`, with actual prices, trade IDs, and commission assets.
Venue IDs are scoped by symbol; fill IDs include account and symbol. Duplicate
reports are suppressed in the adapter and fills remain idempotent in the core.
An increase in cumulative quantity beyond known fills triggers reconciliation
before processing terminal state. Trade history requests paginate when needed.

A timeout, transport failure, HTTP 5xx, or an ambiguous Binance execution code
emits `OrderSubmissionUnknown` and keeps the order submitted and funds reserved.
It disables new trading and queries `/order` by the original client order ID;
it never resubmits the order. Repeated “order not found” responses for an unknown
submission keep trading disabled until venue evidence resolves the outcome.
Definitive rejections release the local order reservation. Failed cancellations
emit `OrderCancelRejected` and query the current order state.

On connection establishment and at `reconciliation_interval`, the client loads
open orders for configured symbols, checks tracked active or unknown orders,
recovers missing trades, and refreshes account balances. After reconnect it stays
disabled until this succeeds. Pre-existing orders are imported as external orders
with their already-filled quantity as a baseline; those historic fills are not
replayed into a fresh cache.

The default `.binance_spot_orders.json` records order identities before a submit
can reach the network, then checkpoints lifecycle state. Writes use fsync and
atomic rename, with an exclusive process lock. Restart restores active and
unknown orders for reconciliation without resubmitting them. The journal validates
account ID and testnet/mainnet selection. Use a separate journal for each account
and process; an empty path disables persistence. It does not persist the full
strategy, portfolio, or cache history. Prior IDs remain reserved in the journal.
Shutdown stops producers and drains their final events on the core thread; it
does not cancel venue orders automatically.

### Live accounting and risk

`Account::external_balances` selects authoritative multi-currency spot balances.
`AccountState` applies snapshots or changed-asset updates to `Account::balances`;
older balance events are ignored. `balance` exposes the configured base currency
for existing callers. Cash availability is checked against the funding asset:
quote currency for a buy and base currency for a sell. Local reservations prevent
overspending between commands; they are conservative when the venue has already
locked the same funds.

Fills update order state, session positions, and `fees_by_currency` without
debiting balances again. Commissions in BTC, BNB, or another asset retain their
currency. Initial inventory is represented by venue balances; session positions
represent observed trading changes, not total account holdings. Historical cost
basis is not reconstructed. Multi-asset live account equity returns no value
until valuation of all assets and initial inventory is implemented.

Local checks enforce lot sizes, market quantity limits, tick sizes, static
notional limits, and the configured per-order cap. Market orders use the latest
quote for indicative risk pricing, with a 1% reserve on buys; this is not an
execution-price cap. Use marketable IOC limit orders when a strict price bound is
required. Values remain subject to the core's nine-decimal fixed-point range.

`binance_adapter_test` exercises signed requests and subscriptions, snapshot
bridging and replay ordering, submissions during book recovery, ambiguous submissions, REST/UDS
deduplication, partial fills, multi-currency fees, cancellation, missed fills after
disconnect, order restoration, market parameters, and FIFO within the execution domain without keys.
`binance_demo --public-check` checks real public REST connectivity. Authenticated
testnet order acceptance requires the user's testnet credentials and a separate
explicit trading strategy.

Protocol references: [Binance Spot REST API](https://github.com/binance/binance-spot-api-docs/blob/master/rest-api.md),
[market streams](https://github.com/binance/binance-spot-api-docs/blob/master/web-socket-streams.md),
and [WebSocket API](https://github.com/binance/binance-spot-api-docs/blob/master/web-socket-api.md).
