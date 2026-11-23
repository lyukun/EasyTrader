prebuilt_cc_library(
    name = "folly",
    hdrs = [],
    static_library = "third_party/folly/lib/libfolly.a",
)

prebuilt_cc_library(
    name = "fmt",
    hdrs = [],
    static_library = "third_party/fmt/lib/libfmt.a",
)

prebuilt_cc_library(
    name = "spdlog",
    hdrs = [],
    static_library = "third_party/spdlog/lib/libspdlog.a",
    deps = [":fmt"],
)

prebuilt_cc_library(
    name = "openssl_crypto",
    hdrs = [],
    static_library = "third_party/openssl/lib/libcrypto.a",
)

prebuilt_cc_library(
    name = "openssl_ssl",
    hdrs = [],
    static_library = "third_party/openssl/lib/libssl.a",
    deps = [":openssl_crypto"],
)

cc_library(
    name = "trading_core",
    srcs = [
        "src/adapters/book_sync.cpp",
        "src/adapters/fake/fake_clients.cpp",
        "src/backtest/backtest_clock.cpp",
        "src/backtest/backtest_engine.cpp",
        "src/backtest/data_source.cpp",
        "src/backtest/simulated_exchange.cpp",
        "src/cache/cache.cpp",
        "src/common/live_event_loop.cpp",
        "src/data/data_engine.cpp",
        "src/execution/execution_engine.cpp",
        "src/execution/scheduled_execution_algorithm.cpp",
        "src/execution/twap_algorithm.cpp",
        "src/execution/vwap_algorithm.cpp",
        "src/model/order_book.cpp",
        "src/model/trading_state.cpp",
        "src/model/types.cpp",
        "src/portfolio/portfolio.cpp",
        "src/risk/risk_engine.cpp",
        "src/system/trader.cpp",
        "src/system/trading_kernel.cpp",
        "src/system/trading_node.cpp",
        "src/trading/ema_cross_strategy.cpp",
        "src/trading/example_strategy.cpp",
        "src/trading/order_book_imbalance_strategy.cpp",
        "src/trading/twap_example_strategy.cpp",
        "src/trading/vwap_example_strategy.cpp",
    ],
    hdrs = glob(["src/**/*.h"], exclude=["src/python/**/*.h", "src/adapters/binance/**/*.h"]),
    deps = [":folly", ":spdlog"],
    export_incs = ["src"],
)

cc_binary(
    name = "backtest_demo",
    srcs = ["src/backtest_main.cpp"],
    deps = [":trading_core"],
)

cc_binary(
    name = "backtest_test",
    srcs = ["tests/backtest_test.cpp"],
    deps = [":trading_core"],
)

cc_binary(
    name = "trading_demo",
    srcs = ["src/main.cpp"],
    deps = [":trading_core"],
)

cc_library(
    name = "binance_adapter",
    srcs = glob(["src/adapters/binance/*.cpp"]),
    hdrs = glob(["src/adapters/binance/*.h"]),
    deps = [":trading_core", ":openssl_ssl"],
    export_incs = ["src"],
)

cc_binary(
    name = "binance_demo",
    srcs = ["src/binance_main.cpp"],
    deps = [":binance_adapter", ":trading_core"],
)

cc_binary(
    name = "binance_adapter_test",
    srcs = ["tests/binance_adapter_test.cpp"],
    deps = [":binance_adapter", ":trading_core"],
)

cc_binary(
    name = "binance_protocol_test",
    srcs = ["tests/binance_protocol_test.cpp"],
    deps = [":binance_adapter"],
)

cc_binary(
    name = "core_test",
    srcs = ["tests/core_test.cpp"],
    deps = [":trading_core"],
)

cc_binary(
    name = "trading_node_test",
    srcs = ["tests/trading_node_test.cpp"],
    deps = [":trading_core"],
)

cc_binary(
    name = "book_sync_test",
    srcs = ["tests/book_sync_test.cpp"],
    deps = [":trading_core"],
)

cc_binary(
    name = "twap_demo",
    srcs = ["src/twap_main.cpp"],
    deps = [":trading_core"],
)

cc_binary(
    name = "twap_test",
    srcs = ["tests/twap_test.cpp"],
    deps = [":trading_core"],
)

cc_binary(
    name = "vwap_demo",
    srcs = ["src/vwap_main.cpp"],
    deps = [":trading_core"],
)

cc_binary(
    name = "vwap_test",
    srcs = ["tests/vwap_test.cpp"],
    deps = [":trading_core"],
)

cc_binary(
    name = "scheduled_execution_test",
    srcs = ["tests/scheduled_execution_test.cpp"],
    deps = [":trading_core"],
)

PYTHON_CPPFLAGS = [
    "-isystem",
    "/opt/homebrew/opt/python@3.14/Frameworks/Python.framework/Versions/3.14/include/python3.14",
]

cc_library(
    name = "python_strategy",
    srcs = [
        "src/python/bindings.cpp",
        "src/python/python_runtime.cpp",
        "src/python/python_strategy.cpp",
    ],
    hdrs = glob(["src/python/*.h"]),
    deps = [":trading_core", "#python3.14"],
    export_incs = ["src"],
    extra_cppflags = PYTHON_CPPFLAGS,
)

cc_binary(
    name = "python_demo",
    srcs = ["src/python_main.cpp"],
    deps = [":python_strategy", ":trading_core", ":spdlog"],
)

cc_binary(
    name = "python_strategy_test",
    srcs = ["tests/python_strategy_test.cpp"],
    deps = [":python_strategy", ":trading_core"],
    extra_cppflags = PYTHON_CPPFLAGS,
)
