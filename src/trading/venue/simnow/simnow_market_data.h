#pragma once
#include <array>
#include <cstdint>
#include "ctp_transport.h"
#include "simnow_control.h"
#include "trading/market_data/market_data_consumer.h"

namespace Trading {
// Mutable market state belongs to the MarketDataConsumer worker.
class SimNowMarketData {
  public:
    SimNowMarketData(MarketDataConsumer* market, const SimNowConfig& config,
                     Ctp::Transport* transport, SimNowControl& control);
    void enqueue(const Ctp::Event& event) noexcept;
    void enqueueDepth(const CThostFtdcDepthMarketDataField& p,
                      const Common::PerformanceTrace& trace) noexcept;
    void pollMarket() noexcept;

  private:
    using Kind = Ctp::Kind;

    // Compact cache-line-aligned queue entry (256B = 4 exact cache lines vs 584B Ctp::Event),
    // preventing inter-slot false sharing and halving cross-core line transfers.
    struct alignas(64) QueuedMarketEvent {
        double last_price = 0.0;
        double upper_limit = 0.0;
        double lower_limit = 0.0;
        double open_interest = 0.0;
        std::array<double, 5> bid_price{};
        std::array<double, 5> ask_price{};
        union {
            struct {
                int volume;
                std::array<int, 5> bid_vol;
                std::array<int, 5> ask_vol;
            } depth_vol;
            struct {
                int request_id;
                int error;
            } ctrl;
        } u{};
        Kind kind = Kind::Error;
        bool last = true;
        bool has_depth = false;
        bool instrument_matches = false;
        TThostFtdcDateType trading_day{};
        Common::PerformanceTrace trace{};
    };
    static_assert(sizeof(QueuedMarketEvent) == 256,
                  "QueuedMarketEvent must fit in exactly four 64-byte cache lines");

    MarketDataConsumer* market;
    const SimNowConfig& config;
    Ctp::Transport* transport;
    SimNowControl& control;
    Common::LFQueue<QueuedMarketEvent> market_events;
    bool market_connected = false;
    int market_next_id = 0, market_login_request = 0;
    TThostFtdcDateType last_market_day_{};
    std::uint32_t last_market_day_num_ = 0;
    bool market_day_synced_ = false;
    bool trading_day_checked_ = false;
    bool quote_valid_initialized_ = false;
    bool last_quote_valid_ = false;

    void depth(const QueuedMarketEvent& q);
    [[gnu::noinline, gnu::cold]] void syncMarketDay(const char* day);
    void marketRequest(Kind kind);
    void marketEvent(const QueuedMarketEvent& e);
};
}  // namespace Trading
