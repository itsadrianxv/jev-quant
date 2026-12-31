# jev-quant

[中文](./README_ZH.md)

A C++20 multi-venue trading pipeline connecting market data ingestion, incremental and snapshot order books, pre-trade risk checks, order state management, and venue adapters for Binance UM Futures Testnet, localhost [simex](https://github.com/itsadrianxv/simex), and SHFE SimNow (CTP, bring-your-own SDK).

## Hot-path architecture

- **Order book (`FlatLevelSide`, `MarketOrderBook`).** Two-level SoA B+tree (32-slot leaves, branchless binary search, borrow/merge rebalancing) paired with an epoch-stamped open-addressed order table and lazy incremental state.
- **Lock-free transport (`LFQueue`).** 64-byte-aligned power-of-2 bitmask SPSC rings with separated producer and consumer cache lines and cached head/tail indices.
- **Allocation and logging (`MemPool`, `AsyncLogger`).** O(1) bump allocator with a FIFO free-index ring on 64-byte-aligned storage, plus an asynchronous logger using thread-local producer tokens, a 2-digit formatting lookup table, and batched flushes off the hot path.
- **Synchronization and timing (`TradeEngine`, `time_utils.h`).** C++20 atomic SeqLock for account state handoff, 3-tier adaptive spin on market and gateway workers, packed wire structs (`ClientRequest` 128B, `ClientResponse` 48B, `MarketUpdate` 320B), and calibrated serialized `LFENCE + RDTSC` timestamps with `steady_clock` fallback.

## Benchmarks

Measured on Release `-O3` with LTO (3-trial medians, AMD Zen 4 under WSL2, pinned cores; WSL2 tail latencies are not bare-metal Linux numbers). See PR #38 and `docs/profiling/` for methodology and Callgrind traces.

| Benchmark | Before | After | Delta |
| --- | ---: | ---: | ---: |
| `simnow_e2e_mt` (`dec->t8` p50, decision to CTP submit) | 7,088.0 ns | 321-331 ns | -95.5% (22.1x) |
| `simnow_e2e_mt` (`dec->t8` p99) | 22,025.0 ns | 1,264.0 ns | -94.3% (17.4x) |
| `simnow_e2e_mt` (`t8-t7` submit boundary p50) | 6,253.0 ns | 41.0 ns | -99.3% (152.5x) |
| `simnow_e2e_mt` (`t7-t6` OrderGateway handoff p50) | 163.0 ns | 11.0 ns | -93.3% (14.8x) |
| `simnow_e2e_mt` (`LOCAL_SUM` p50, 3 core hops + 6 timestamps) | 7,935.0 ns | 455.0 ns | -94.3% (17.4x) |
| `lf_queue_throughput` (2M items, CPU 2 -> 4) | 45.77 ns/item | 9.49 ns/item | -79.3% (4.82x) |
| `mem_pool_churn` (64K/65K occupancy) | 36.2 ns/pair | 3.6 ns/pair | -90.1% (10.1x) |
| `order_book_incremental` (200K book updates) | 120.1 ns/op | 46.8 ns/op | -61.0% (2.57x) |
| `engine_snapshot_cycle` (100K depth cycles) | 400.7 ns/cycle | 145.9 ns/cycle | -63.6% (2.75x) |
| `async_logger_hot` (100K records) | 186.4 ns/log | 101.0 ns/log | -45.8% (1.85x) |

Callgrind microarchitectural simulation (`--cache-sim=yes --branch-sim=yes`):

| Benchmark | Instructions (`Ir`) | L1d misses (`D1m`) | Branch mispredicts (`Bcm`) |
| --- | ---: | ---: | ---: |
| `simnow_order_submit` (1K) | 23.25M -> 3.99M (-82.8%) | 1.53M -> 27.4K (-98.2%) | 354K -> 20.4K (-94.2%) |
| `mem_pool_churn` (2K) | 560.4K -> 78.0K (-86.1%) | 29.6K -> 4.7K (-84.2%) | 2,127 -> 5 (-99.8%) |
| `order_book_incremental` (10K) | 3.60M -> 2.39M (-33.6%) | 167.2K -> 21.2K (-87.4%) | LLd misses: 2,680 -> 0 (-100%) |
| `binance_depth_book` | 11.90M -> 2.83M (-76.3%) | 187.2K -> 32.6K (-82.6%) | 56.7K -> 21.3K (-62.5%) |

## Quick start

### Prerequisites

- C++20 compiler (GCC 11+, Clang 13+, or MSVC 19.29+; CI tests GCC 13 on Ubuntu 24.04)
- CMake 3.24+ and Ninja 1.11+
- `libcurl`, OpenSSL, `nlohmann_json`, and Boost headers

### Build and test (Linux)

```bash
sudo apt-get update
sudo apt-get install -y cmake g++ ninja-build libcurl4-openssl-dev nlohmann-json3-dev libboost-dev

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DJEV_ENABLE_SIMEX=OFF
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

This default build compiles the core pipeline, Binance UM Futures adapter, and unit/component/integration tests with zero proprietary dependencies.

### SimNow (CTP) adapter: bring your own SDK

This repository does not redistribute SFIT CTP headers, `.so` libraries, or official PDF documentation. To enable the Linux x64 SimNow adapter:

1. Download the official CTP 6.7.11 C++ SDK from <https://www.simnow.com.cn> and unpack it into a local gitignored directory such as `./ctp_sdk` (containing `headers/ThostFtdc*.h` and `lib/linux64/thosttraderapi_se.so` + `thostmduserapi_se.so`, or `include/` and `lib/`).
2. Configure CMake with `JEV_ENABLE_SIMNOW=ON` and `CTP_SDK_DIR`:

```bash
cmake -S . -B build/simnow -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DJEV_ENABLE_SIMEX=OFF \
  -DJEV_ENABLE_SIMNOW=ON \
  -DCTP_SDK_DIR=/path/to/ctp_sdk
cmake --build build/simnow --parallel
ctest --test-dir build/simnow --output-on-failure
```

You can also pass `-DCTP_TRADER_API_DIR=/path/to/ctp_sdk` or export `CTP_SDK_DIR` in your shell. See [docs/simnow/adapter-operations.md](docs/simnow/adapter-operations.md) for credentials, smoke checks, and risk limits.

### Simex venue

The optional localhost [simex](https://github.com/itsadrianxv/simex) adapter connects to a running `simex_server` over TCP and UDP. It expects a compatible `simex` checkout at `../simex` (override with `-DJEV_SIMEX_SOURCE_DIR=...`); pass `-DJEV_ENABLE_SIMEX=OFF` to build without it. See [docs/simex-venue.md](docs/simex-venue.md).

### Configuration and run

Copy `.env.example` to `.env`, set the required venue and decision-provider keys, then run:

```bash
cp .env.example .env
./build/jev_trading
```

The process runs in the foreground and shuts down cleanly on `Ctrl+C`.

## Repository layout

```text
src/
├── common/      # FlatLevelSide B+tree, LFQueue, MemPool, AsyncLogger, RDTSC clock
├── exchange/    # Packed ClientRequest / ClientResponse / MarketUpdate structs
├── trading/     # MarketDataConsumer, OrderGateway, TradeEngine, RiskManager, VenueAdapters
└── tools/       # jev_replay and variant helpers
tests/           # Layered GoogleTest suites (unit, component, integration)
docs/            # SimNow BYO-CTP docs, simex integration guide, profiling traces
```

## License

MIT
