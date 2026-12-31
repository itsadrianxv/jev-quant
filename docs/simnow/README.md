<!-- Source: curated from http://www.openctp.cn/CTPAPI.html and http://openctp.cn/Trading.html
     Fetched: 2026-09-26 -->

# SimNow (CTP) venue reference documentation

Reference material for connecting the trading system to SimNow, the CTP
futures simulation venue operated by 上期技术 (SHFE Technology). CTP is the
dominant China futures trading counter, and SimNow is its official public
simulation environment. CTPAPI is a native C++ callback API over TCP (not
HTTP/WebSocket), so a SimNow venue adapter differs fundamentally from the
Binance UM futures demo adapter.

## SimNow environments and front addresses

All environments use BrokerID `9999`, AppID `simnow_client_test`, and
AuthCode `0000000000000000`. Registration is on <https://www.simnow.com.cn>
(the same portal distributes the official CTPAPI SDK).

| Environment | Trading front | Market-data front |
|-------------|---------------|-------------------|
| 7x24 (always on) | `tcp://182.254.243.31:40001` | `tcp://182.254.243.31:40011` |
| 仿真 (follows real sessions) | `tcp://182.254.243.31:30001` | `tcp://182.254.243.31:30011` |
| 仿真 (alternate) | `tcp://182.254.243.31:30002` | `tcp://182.254.243.31:30012` |
| 仿真 (alternate) | `tcp://182.254.243.31:30003` | `tcp://182.254.243.31:30013` |

Note: the 7x24 environment replays the most recent trading day's tick data
around the clock; the 仿真 environments follow real trading sessions and real
market data. SimNow matching is market-maker style against the live order
book, so partial fills occur only in specific instruments.

## Files in this directory

| Path | What it is |
|------|------------|
| `adapter-design.md` | SimNow venue adapter architecture and concurrency boundaries |
| `adapter-operations.md` | BYO CTP SDK build instructions, credentials setup, and smoke checks |
| `ctpapi-downloads-and-docs.md` | Notes on official CTPAPI SDK versions and upstream download links |
| `openctp-sim-environment.md` | Notes on the openctp 7x24 TTS simulation alternative |

## Bring your own CTP SDK (not bundled)

This repository does not redistribute proprietary SFIT CTP headers, shared
libraries (`.so`/`.dll`/`.lib`), XML schema files, or official PDF manuals.
Download CTP 6.7.11 (or another compatible `se` release) from
<https://www.simnow.com.cn> (or a community mirror such as
<http://www.openctp.cn/CTPAPI.html>) and unpack it into a local gitignored
directory such as `./ctp_sdk`:

```text
ctp_sdk/
├── headers/
│   ├── ThostFtdcMdApi.h
│   ├── ThostFtdcTraderApi.h
│   ├── ThostFtdcUserApiDataType.h
│   └── ThostFtdcUserApiStruct.h
└── lib/linux64/
    ├── thostmduserapi_se.so
    └── thosttraderapi_se.so
```

Then configure with `-DJEV_ENABLE_SIMNOW=ON -DCTP_SDK_DIR=/path/to/ctp_sdk`
(or export `CTP_SDK_DIR` / `CTP_TRADER_API_DIR`). The `se` (看穿式) variant is
required for production counters, and SimNow accepts the same SDK.

## Reference implementations

- <https://github.com/vnpy/vnpy_ctp> — C++ CTP 6.7.11 wrapper used by
  VeighNa; a good map of which callbacks matter in practice.
- <https://github.com/openctp/openctp> — CTPAPI ecosystem; `demo/` has CTP
  demo source code, and its TTS system offers a 7x24 CTPAPI-compatible
  simulation environment (see `openctp-sim-environment.md`). Note that
  connecting to TTS requires replacing the CTP dll/so with the TTS
  compatible ones; the official CTP libraries fail with error 4097 there.

## Known gaps

- The official 上期技术 site (www.sfit.com.cn) requires login for downloads;
  the openctp mirror of SDK versions and official PDFs was used instead.
  Verify against SimNow when in doubt.
- CTPAPI behavior details (flow control limits, front failover, session
  heartbeat parameters) live in the PDFs, not in the headers.
