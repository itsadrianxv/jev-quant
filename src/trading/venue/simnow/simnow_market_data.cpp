#include "simnow_market_data.h"
#include "ctp_mapping.h"
#include "common/macros.h"
#include <charconv>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <syncstream>

namespace Trading {
namespace {
using Ctp::stage;

std::uint32_t parseDayNumber(const char* day) noexcept {
    if (!day || !day[0]) return 0;
    const auto len = ::strnlen(day, sizeof(TThostFtdcDateType) - 1);
    std::uint32_t value = 0;
    const auto res = std::from_chars(day, day + len, value);
    return (res.ec == std::errc{} && res.ptr == day + len) ? value : 0;
}
}  // namespace

SimNowMarketData::SimNowMarketData(MarketDataConsumer* m, const SimNowConfig& c,
        Ctp::Transport* t, SimNowControl& shared)
    : market(m), config(c), transport(t), control(shared), market_events(c.capacity) {}

void SimNowMarketData::enqueueDepth(const CThostFtdcDepthMarketDataField& p,
                                    const Common::PerformanceTrace& trace) noexcept {
    if (auto* slot = market_events.tryGetNextToWriteTo()) {
        slot->kind = Kind::Depth;
        slot->last = true;
        slot->has_depth = true;
        const auto inst_len = config.instrument.size();
        slot->instrument_matches =
                inst_len < sizeof(p.InstrumentID) &&
                std::memcmp(p.InstrumentID, config.instrument.data(), inst_len + 1) == 0;
        if (LIKELY(slot->instrument_matches)) {
            std::memcpy(slot->trading_day, p.TradingDay, sizeof(slot->trading_day) - 1);
            slot->trading_day[sizeof(slot->trading_day) - 1] = '\0';
            slot->last_price = p.LastPrice;
            slot->upper_limit = p.UpperLimitPrice;
            slot->lower_limit = p.LowerLimitPrice;
            slot->open_interest = p.OpenInterest;
            slot->u.depth_vol = {
                    p.Volume,
                    {p.BidVolume1, p.BidVolume2, p.BidVolume3, p.BidVolume4, p.BidVolume5},
                    {p.AskVolume1, p.AskVolume2, p.AskVolume3, p.AskVolume4, p.AskVolume5}};
            slot->bid_price = {p.BidPrice1, p.BidPrice2, p.BidPrice3, p.BidPrice4, p.BidPrice5};
            slot->ask_price = {p.AskPrice1, p.AskPrice2, p.AskPrice3, p.AskPrice4, p.AskPrice5};
        }
        if (UNLIKELY(trace.source_id != 0)) {
            slot->trace = trace;
        } else if (UNLIKELY(slot->trace.source_id != 0)) {
            slot->trace = {};
        }
        market_events.updateWriteIndex();
        return;
    }
    control.overflow.store(true, std::memory_order_release);
}

void SimNowMarketData::enqueue(const Ctp::Event& event) noexcept {
    if (LIKELY(event.kind == Kind::Depth)) {
        if (const auto* p = std::get_if<CThostFtdcDepthMarketDataField>(&event.payload)) {
            enqueueDepth(*p, event.trace);
            return;
        }
    }
    // One SDK producer and one business-worker consumer per bounded SPSC queue.
    if (auto* slot = market_events.tryGetNextToWriteTo()) {
        slot->kind = event.kind;
        slot->u.ctrl = {event.request_id, event.error};
        slot->last = event.last;
        slot->has_depth = false;
        slot->instrument_matches = false;
        if (UNLIKELY(slot->trace.source_id != 0)) {
            slot->trace = {};
        }
        market_events.updateWriteIndex();
        return;
    }
    control.overflow.store(true, std::memory_order_release);
}

void SimNowMarketData::syncMarketDay(const char* day) {
    std::scoped_lock lock(control.market_state_mutex);
    control.market_state.market_day = day;
    if (!control.market_state.trading_day.empty() && day[0] &&
        control.market_state.trading_day != day) {
        // TODO(simnow-rollover): Reconcile and roll positions before continuing across trading days.
        throw std::runtime_error("Trading day changed; restart from an empty account");
    }
    std::memcpy(last_market_day_, day, sizeof(last_market_day_));
    last_market_day_num_ = parseDayNumber(day);
    market_day_synced_ = true;
    trading_day_checked_ = !control.market_state.trading_day.empty();
}

void SimNowMarketData::depth(const QueuedMarketEvent& q) {
    if (UNLIKELY(!q.instrument_matches)) return;
    if (UNLIKELY(!market_day_synced_ ||
                 std::memcmp(q.trading_day, last_market_day_, sizeof(last_market_day_)) != 0)) {
        syncMarketDay(q.trading_day);
    } else if (UNLIKELY(!trading_day_checked_)) {
        const auto td = control.trading_day_yyyymmdd.load(std::memory_order_acquire);
        if (td != 0) {
            if (UNLIKELY(last_market_day_[0] && last_market_day_num_ != td)) {
                syncMarketDay(q.trading_day);
            } else {
                trading_day_checked_ = true;
            }
        }
    }

    bool quote_valid = false;
    market->publishMarketUpdateInPlace([&](Exchange::MarketUpdate& u) {
        u.type_ = Exchange::MarketUpdateType::DEPTH_SNAPSHOT;
        u.ticker_id_ = config.ticker_id;
        if (UNLIKELY(q.trace.source_id != 0)) {
            u.trace_ = q.trace;
        } else if (UNLIKELY(u.trace_.source_id != 0)) {
            u.trace_ = {};
        }
        auto& d = u.depth_snapshot_;
        d.last_price_ = Ctp::price(q.last_price);
        d.upper_limit_price_ = Ctp::price(q.upper_limit);
        d.lower_limit_price_ = Ctp::price(q.lower_limit);
        d.volume_ = q.u.depth_vol.volume >= 0
                ? static_cast<Common::Qty>(q.u.depth_vol.volume)
                : Common::Qty_INVALID;
        d.open_interest_ = (q.open_interest >= 0.0 && q.open_interest < 1e100)
                ? q.open_interest
                : std::numeric_limits<double>::quiet_NaN();
        for (std::size_t i = 0; i < 5; ++i) {
            const auto bv = q.u.depth_vol.bid_vol[i];
            const auto bp = bv > 0 ? Ctp::price(q.bid_price[i]) : Common::Price_INVALID;
            d.bids_[i] = bp != Common::Price_INVALID
                    ? Exchange::PriceLevel{bp, static_cast<Common::Qty>(bv)}
                    : Exchange::PriceLevel{Common::Price_INVALID, Common::Qty_INVALID};
            const auto av = q.u.depth_vol.ask_vol[i];
            const auto ap = av > 0 ? Ctp::price(q.ask_price[i]) : Common::Price_INVALID;
            d.asks_[i] = ap != Common::Price_INVALID
                    ? Exchange::PriceLevel{ap, static_cast<Common::Qty>(av)}
                    : Exchange::PriceLevel{Common::Price_INVALID, Common::Qty_INVALID};
        }
        quote_valid = d.bids_[0].price_ != Common::Price_INVALID &&
                      d.asks_[0].price_ != Common::Price_INVALID &&
                      d.asks_[0].price_ > d.bids_[0].price_;
    });

    if (UNLIKELY(!quote_valid_initialized_ || quote_valid != last_quote_valid_)) {
        last_quote_valid_ = quote_valid;
        quote_valid_initialized_ = true;
        control.market_quote_valid.store(quote_valid, std::memory_order_release);
    }
}

void SimNowMarketData::marketRequest(Kind kind) {
    const auto id=++market_next_id;
    if(kind==Kind::MarketLogin) market_login_request=id;
    std::osyncstream(std::clog)<<"event=simnow_startup stage="<<stage(kind)<<" request="<<id<<'\n';
    if(transport->request(kind,id)!=0) throw std::runtime_error("CTP startup request not submitted");
}

void SimNowMarketData::marketEvent(const QueuedMarketEvent& e) {
    if (LIKELY(e.kind == Kind::Depth)) {
        if (UNLIKELY(control.fatal.load(std::memory_order_acquire) ||
                     control.stopping.load(std::memory_order_acquire))) {
            return;
        }
        if (LIKELY(e.has_depth)) depth(e);
        return;
    }
    if(e.kind==Kind::Disconnected) {
        control.disconnected.store(true, std::memory_order_release);
        throw std::runtime_error("CTP disconnected; execution status may be unknown");
    }
    if(control.fatal.load(std::memory_order_acquire) ||
       control.stopping.load(std::memory_order_acquire)) return;
    if(e.u.ctrl.error) throw std::runtime_error("CTP response error code="+std::to_string(e.u.ctrl.error));
    if(e.kind==Kind::MarketConnected) {
        if(market_connected) throw std::runtime_error("CTP reconnection is unsupported");
        market_connected=true;
        marketRequest(Kind::MarketLogin);
    } else if(e.kind==Kind::MarketLogin) {
        // SimNow may return zero instead of echoing the sole pending MD login ID.
        if(!market_login_request || !e.last ||
           (e.u.ctrl.request_id!=0 && e.u.ctrl.request_id!=market_login_request)) return;
        market_login_request=0;
        marketRequest(Kind::Subscription);
    } else if(e.kind==Kind::Subscription) {
        control.market_subscribed.store(e.last, std::memory_order_release);
    }
}

void SimNowMarketData::pollMarket() noexcept {
    try {
        for (std::size_t batch = 0; batch < 256; ++batch) {
            auto* pending = market_events.getNextToReadMutable();
            if (!pending) break;
            // Capture dequeue timestamp before dereferencing the slot payload
            // (matching TradeEngine::processMarketUpdates) so LFENCE+RDTSC does
            // not stall serially behind a cross-core L3 miss on pending->trace.
            const auto received_ns =
                    UNLIKELY(config.measurement != nullptr) ? Common::nowSteadyNs() : 0;
            if (UNLIKELY(control.stopping.load(std::memory_order_acquire) ||
                         control.fatal.load(std::memory_order_acquire))) {
                break;
            }
            if (UNLIKELY(pending->trace.source_id != 0)) {
                pending->trace.t[1] = received_ns;
            }
            try { marketEvent(*pending); } catch(const std::exception& ex) { control.signalFailure(ex.what()); }
            market_events.updateReadIndex();
        }
    } catch(const std::exception& ex) { control.signalFailure(ex.what()); }
}

}  // namespace Trading
