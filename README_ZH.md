# jev-quant

[English](./README.md)

基于 C++20 的多交易场所低延迟交易管线，连接行情接入、增量与快照订单簿、事前风控、订单状态管理与多场所适配器，支持 Binance UM Futures Testnet、本地 [simex](https://github.com/itsadrianxv/simex) 模拟交易所以及 SHFE SimNow（CTP，需自行提供本地 SDK）。

## 热路径架构

- **订单簿（`FlatLevelSide`、`MarketOrderBook`）。** 二级 SoA B+ 树（32 槽位叶子节点、无分支二分查找、借位与合并再平衡），配合带纪元戳的开放寻址订单表与延迟初始化增量状态。
- **无锁队列（`LFQueue`）。** 64 字节对齐的 2 的幂掩码 SPSC 环形队列，分离生产者与消费者缓存行并缓存读写索引。
- **内存池与异步日志（`MemPool`、`AsyncLogger`）。** 基于 64 字节对齐存储的 O(1) 线性分配器加 FIFO 空闲索引环；异步日志器使用线程本地生产者句柄、两位数查表格式化与批量落盘，将慢速 I/O 移出热路径。
- **同步与计时（`TradeEngine`、`time_utils.h`）。** 账户状态交接采用 C++20 原子 SeqLock；行情与网关工作线程采用三级自适应自旋；内部消息结构体按缓存行紧凑排布（`ClientRequest` 128B、`ClientResponse` 48B、`MarketUpdate` 320B）；时间测量使用校准后的序列化 `LFENCE + RDTSC` 时钟并在不支持时回退至 `steady_clock`。

## 性能基准

在 Release `-O3` 开启 LTO 下测得（AMD Zen 4 WSL2 绑核三次中位数；WSL2 尾延迟不能等同于裸机 Linux 指标）。方法说明与 Callgrind 追踪记录见 PR #38 与 `docs/profiling/`。

| 基准项 | 优化前 | 优化后 | 变化 |
| --- | ---: | ---: | ---: |
| `simnow_e2e_mt`（`dec->t8` p50，决策到 CTP 提交） | 7,088.0 ns | 321-331 ns | -95.5% (22.1x) |
| `simnow_e2e_mt`（`dec->t8` p99） | 22,025.0 ns | 1,264.0 ns | -94.3% (17.4x) |
| `simnow_e2e_mt`（`t8-t7` 提交边界 p50） | 6,253.0 ns | 41.0 ns | -99.3% (152.5x) |
| `simnow_e2e_mt`（`t7-t6` OrderGateway 交接 p50） | 163.0 ns | 11.0 ns | -93.3% (14.8x) |
| `simnow_e2e_mt`（`LOCAL_SUM` p50，跨 3 核与 6 次时间戳） | 7,935.0 ns | 455.0 ns | -94.3% (17.4x) |
| `lf_queue_throughput`（2M 条，CPU 2 -> 4） | 45.77 ns/item | 9.49 ns/item | -79.3% (4.82x) |
| `mem_pool_churn`（64K/65K 占用） | 36.2 ns/pair | 3.6 ns/pair | -90.1% (10.1x) |
| `order_book_incremental`（200K 增量更新） | 120.1 ns/op | 46.8 ns/op | -61.0% (2.57x) |
| `engine_snapshot_cycle`（100K 深度快照周期） | 400.7 ns/cycle | 145.9 ns/cycle | -63.6% (2.75x) |
| `async_logger_hot`（100K 条日志） | 186.4 ns/log | 101.0 ns/log | -45.8% (1.85x) |

Callgrind 微架构模拟（`--cache-sim=yes --branch-sim=yes`）：

| 基准项 | 指令数（`Ir`） | L1d 缺失（`D1m`） | 分支预测失误（`Bcm`） |
| --- | ---: | ---: | ---: |
| `simnow_order_submit`（1K） | 23.25M -> 3.99M (-82.8%) | 1.53M -> 27.4K (-98.2%) | 354K -> 20.4K (-94.2%) |
| `mem_pool_churn`（2K） | 560.4K -> 78.0K (-86.1%) | 29.6K -> 4.7K (-84.2%) | 2,127 -> 5 (-99.8%) |
| `order_book_incremental`（10K） | 3.60M -> 2.39M (-33.6%) | 167.2K -> 21.2K (-87.4%) | LLd 缺失：2,680 -> 0 (-100%) |
| `binance_depth_book` | 11.90M -> 2.83M (-76.3%) | 187.2K -> 32.6K (-82.6%) | 56.7K -> 21.3K (-62.5%) |

## 快速开始

### 先决条件

- 兼容 C++20 的编译器（GCC 11+、Clang 13+ 或 MSVC 19.29+；CI 使用 Ubuntu 24.04 上的 GCC 13）
- CMake 3.24+ 与 Ninja 1.11+
- `libcurl`、OpenSSL、`nlohmann_json` 与 Boost 头文件

### 构建与测试（Linux）

```bash
sudo apt-get update
sudo apt-get install -y cmake g++ ninja-build libcurl4-openssl-dev nlohmann-json3-dev libboost-dev

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DJEV_ENABLE_SIMEX=OFF
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

默认构建包含核心交易管线、Binance UM Futures 适配器以及单元、组件和集成测试，不依赖任何闭源二进制文件。

### SimNow（CTP）适配器：自带本地 SDK

本仓库不再附带任何上期技术（SFIT）CTP 头文件、`.so` 动态库或官方 PDF 文档。如需在 Linux x64 下启用 SimNow 适配器：

1. 从 <https://www.simnow.com.cn> 下载官方 CTP 6.7.11 C++ SDK，解压至本地忽略目录（例如 `./ctp_sdk`，包含 `headers/ThostFtdc*.h` 以及 `lib/linux64/thosttraderapi_se.so`、`thostmduserapi_se.so`，或 `include/` 与 `lib/` 结构）。
2. 在 CMake 中显式开启 `JEV_ENABLE_SIMNOW=ON` 并指定 `CTP_SDK_DIR`：

```bash
cmake -S . -B build/simnow -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DJEV_ENABLE_SIMEX=OFF \
  -DJEV_ENABLE_SIMNOW=ON \
  -DCTP_SDK_DIR=/path/to/ctp_sdk
cmake --build build/simnow --parallel
ctest --test-dir build/simnow --output-on-failure
```

也支持 `-DCTP_TRADER_API_DIR=/path/to/ctp_sdk` 或通过环境变量导出 `CTP_SDK_DIR`。账户配置、冒烟验证与风控限制请参阅 [docs/simnow/adapter-operations.md](docs/simnow/adapter-operations.md)。

### Simex 交易场所

可选的本地 [simex](https://github.com/itsadrianxv/simex) 适配器通过 TCP 与 UDP 连接独立运行的 `simex_server`，默认查找 `../simex`（可通过 `-DJEV_SIMEX_SOURCE_DIR=...` 覆盖），或通过 `-DJEV_ENABLE_SIMEX=OFF` 关闭。详情请参阅 [docs/simex-venue.md](docs/simex-venue.md)。

### 配置与运行

复制 `.env.example` 为 `.env` 并填写所需的交易场所与决策模型密钥，然后运行：

```bash
cp .env.example .env
./build/jev_trading
```

程序在前台运行，按 `Ctrl+C` 正常退出。

## 目录结构

```text
src/
├── common/      # FlatLevelSide B+ 树、LFQueue、MemPool、AsyncLogger、RDTSC 时钟
├── exchange/    # 紧凑排布的 ClientRequest / ClientResponse / MarketUpdate 结构体
├── trading/     # MarketDataConsumer、OrderGateway、TradeEngine、RiskManager 与各场所适配器
└── tools/       # jev_replay 与辅助工具
tests/           # 分层 GoogleTest 测试套件（unit、component、integration）
docs/            # SimNow 自带 SDK 说明、simex 集成指南与性能剖析记录
```

## 许可证

MIT
