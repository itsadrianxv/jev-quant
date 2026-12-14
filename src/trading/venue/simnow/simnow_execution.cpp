#include "simnow_execution.h"
#include "ctp_mapping.h"
#include "common/macros.h"
#include "trading/performance/measurement.h"
#include <algorithm>
#include <bit>
#include <charconv>
#include <cstring>
#include <iostream>
#include <limits>
#include <syncstream>

namespace Trading {
namespace {
using Ctp::put;
using Ctp::stage;

bool terminal(char status) noexcept {
    return status == THOST_FTDC_OST_AllTraded || status == THOST_FTDC_OST_Canceled ||
           status == THOST_FTDC_OST_PartTradedNotQueueing ||
           status == THOST_FTDC_OST_NoTradeNotQueueing;
}

template <std::size_t N>
void copyCStr(char (&dst)[N], const char* src) noexcept {
    if (!src) {
        dst[0] = '\0';
        return;
    }
    const auto len = ::strnlen(src, N - 1);
    std::memcpy(dst, src, len);
    dst[len] = '\0';
}

std::uint32_t parseTradingDayNum(const char* day) noexcept {
    if (!day || !day[0]) return 0;
    const auto len = ::strnlen(day, sizeof(TThostFtdcDateType) - 1);
    std::uint32_t value = 0;
    const auto res = std::from_chars(day, day + len, value);
    return (res.ec == std::errc{} && res.ptr == day + len) ? value : 0;
}

void logResponseFast(Common::OrderId order_id, Exchange::ClientResponseType type, int qty) {
    char buf[128];
    char* p = buf;
    constexpr char kPrefix[] = "event=simnow_response order=";
    std::memcpy(p, kPrefix, sizeof(kPrefix) - 1);
    p += sizeof(kPrefix) - 1;
    p = std::to_chars(p, buf + sizeof(buf) - 1, order_id).ptr;
    constexpr char kType[] = " type=";
    std::memcpy(p, kType, sizeof(kType) - 1);
    p += sizeof(kType) - 1;
    const auto name = Exchange::clientResponseTypeName(type);
    std::memcpy(p, name.data(), name.size());
    p += name.size();
    constexpr char kQty[] = " exec_qty=";
    std::memcpy(p, kQty, sizeof(kQty) - 1);
    p += sizeof(kQty) - 1;
    p = std::to_chars(p, buf + sizeof(buf) - 1, qty).ptr;
    *p++ = '\n';
    std::osyncstream(std::clog).write(buf, static_cast<std::streamsize>(p - buf));
}
}  // namespace

SimNowExecution::SimNowExecution(OrderGateway* g, const SimNowConfig& c,
        Ctp::Transport* t, SimNowControl& shared, StateSink sink)
    : gateway(g), config(c), transport(t), control(shared), state_sink(std::move(sink)),
      trader_events(c.capacity), order_ring_(kOrderRingSize) {}

void SimNowExecution::initTemplates() {
    working_order_ = {};
    put(working_order_.BrokerID, config.broker);
    put(working_order_.InvestorID, config.user);
    put(working_order_.UserID, config.user);
    put(working_order_.InstrumentID, config.instrument);
    put(working_order_.ExchangeID, "SHFE");
    working_order_.CombHedgeFlag[0] = THOST_FTDC_HF_Speculation;
    working_order_.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    working_order_.VolumeTotalOriginal = 1;
    working_order_.TimeCondition = THOST_FTDC_TC_GFD;
    working_order_.VolumeCondition = THOST_FTDC_VC_AV;
    working_order_.MinVolume = 1;
    working_order_.ContingentCondition = THOST_FTDC_CC_Immediately;
    working_order_.ForceCloseReason = THOST_FTDC_FCC_NotForceClose;

    working_cancel_ = {};
    put(working_cancel_.BrokerID, config.broker);
    put(working_cancel_.InvestorID, config.user);
    put(working_cancel_.UserID, config.user);
    put(working_cancel_.InstrumentID, config.instrument);
    put(working_cancel_.ExchangeID, "SHFE");
    working_cancel_.FrontID = front;
    working_cancel_.SessionID = session;
    working_cancel_.ActionFlag = THOST_FTDC_AF_Delete;
}

void SimNowExecution::initPriceTick(Common::Price tick) noexcept {
    price_tick_ = tick;
    if (tick <= 0 || tick == Common::Price_INVALID) {
        price_tick_inv_ = 0;
        price_tick_max_q_ = 0;
        price_tick_shift_ = 0;
        return;
    }
    const auto d = static_cast<std::uint64_t>(tick);
    const unsigned int k = static_cast<unsigned int>(std::countr_zero(d));
    const std::uint64_t odd = d >> k;
    // Compute odd^{-1} mod 2^64 via Newton-Raphson (exact in 6 iterations from inv=1).
    std::uint64_t inv = 1;
    for (int i = 0; i < 6; ++i) {
        inv *= 2ULL - odd * inv;
    }
    price_tick_inv_ = inv;
    price_tick_shift_ = k;
    price_tick_max_q_ = std::numeric_limits<std::uint64_t>::max() / d;
}

bool SimNowExecution::isOnPriceTick(Common::Price price) const noexcept {
    // Exact Lemire divisibility test: u % d == 0 iff rotr(u * odd^{-1}, k) <= floor((2^64-1)/d).
    const auto u = static_cast<std::uint64_t>(price);
    return std::rotr(u * price_tick_inv_, static_cast<int>(price_tick_shift_)) <= price_tick_max_q_;
}

void SimNowExecution::markDone(Order& o) noexcept {
    if (!o.done) {
        o.done = true;
        if (active_order_count_ > 0) {
            --active_order_count_;
        }
        if (active_order_ == &o) {
            active_order_ = nullptr;
        }
    }
}

SimNowExecution::Order* SimNowExecution::findByRef(const char* ref_str) noexcept {
    if (UNLIKELY(!ref_str || !ref_str[0])) return nullptr;
    const auto len = ::strnlen(ref_str, sizeof(TThostFtdcOrderRefType) - 1);
    std::uint64_t ref_num = 0;
    const auto res = std::from_chars(ref_str, ref_str + len, ref_num);
    if (UNLIKELY(res.ec != std::errc{} || res.ptr != ref_str + len)) return nullptr;
    auto& slot = order_ring_[ref_num & kOrderRingMask];
    if (LIKELY(slot.occupied && slot.ref_num == ref_num &&
               std::strcmp(slot.ref, ref_str) == 0)) {
        return &slot;
    }
    return nullptr;
}

SimNowExecution::Order* SimNowExecution::findByOrderId(Common::OrderId id) noexcept {
    if (active_order_ != nullptr && active_order_->order_id == id) {
        return active_order_;
    }
    if (max_stored_ref_ == 0) return nullptr;
    const std::uint64_t count =
            std::min<std::uint64_t>(max_stored_ref_ - min_stored_ref_ + 1, kOrderRingSize);
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::uint64_t ref_num = max_stored_ref_ - i;
        auto& slot = order_ring_[ref_num & kOrderRingMask];
        if (slot.occupied && slot.ref_num == ref_num && slot.order_id == id) {
            return &slot;
        }
    }
    return nullptr;
}

SimNowExecution::Order* SimNowExecution::findByRequestId(Kind kind, int req_id) noexcept {
    if (req_id == 0) return nullptr;
    if (active_order_ != nullptr &&
        (kind == Kind::InsertError ? active_order_->insert_id : active_order_->cancel_id) == req_id) {
        return active_order_;
    }
    if (max_stored_ref_ == 0) return nullptr;
    const std::uint64_t count =
            std::min<std::uint64_t>(max_stored_ref_ - min_stored_ref_ + 1, kOrderRingSize);
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::uint64_t ref_num = max_stored_ref_ - i;
        auto& slot = order_ring_[ref_num & kOrderRingMask];
        if (slot.occupied && slot.ref_num == ref_num &&
            (kind == Kind::InsertError ? slot.insert_id : slot.cancel_id) == req_id) {
            return &slot;
        }
    }
    return nullptr;
}

void SimNowExecution::rejectRequest(const Exchange::ClientRequest& r) {
    Order rejected{};
    rejected.order_id = r.order_id_;
    rejected.price = r.price_;
    rejected.qty = r.qty_;
    rejected.side = r.side_;
    rejected.offset = r.offset_;
    publish(rejected, r.type_ == Exchange::ClientRequestType::CANCEL
            ? Exchange::ClientResponseType::CANCEL_REJECTED
            : Exchange::ClientResponseType::REJECTED);
}

void SimNowExecution::handleRequest(const Exchange::ClientRequest& request) noexcept {
    try { submit(request, nullptr); }
    catch (const std::exception& ex) { fail(ex.what()); }
}

void SimNowExecution::handleRequestMutable(Exchange::ClientRequest& request) noexcept {
    try { submit(request, &request.trace_); }
    catch (const std::exception& ex) { fail(ex.what()); }
}

void SimNowExecution::enqueue(const Ctp::Event& event) noexcept {
    // One SDK producer and one business-worker consumer per bounded SPSC queue.
    if (auto* slot = trader_events.tryGetNextToWriteTo()) {
        *slot = event;
        trader_events.updateWriteIndex();
        return;
    }
    control.overflow.store(true, std::memory_order_release);
}

void SimNowExecution::state(bool enabled) {
    if (LIKELY(state_published && ready == enabled && !account_dirty_)) {
        return;
    }
    if (state_published && ready == enabled &&
        account.available_margin_ == published_account.available_margin_ &&
        account.used_margin_ == published_account.used_margin_ &&
        account.equity_ == published_account.equity_) {
        account_dirty_ = false;
        return;
    }
    ready = enabled;
    published_account = account;
    state_published = true;
    account_dirty_ = false;
    state_sink(enabled, account, volume_multiple_);
}

void SimNowExecution::fail(const std::string& reason) {
    control.signalFailure(reason);
    state(false);
}

void SimNowExecution::request(Kind kind) {
    const auto id = ++next_id;
    requests[id] = kind;
    std::osyncstream(std::clog) << "event=simnow_startup stage=" << stage(kind) << " request=" << id << '\n';
    if (transport->request(kind, id) != 0) throw std::runtime_error("CTP startup request not submitted");
}

void SimNowExecution::publish(Order& o, Exchange::ClientResponseType type, int qty, Common::Price price) {
    Exchange::ClientResponse r;
    r.type_ = type;
    r.client_id_ = gateway->clientId();
    r.ticker_id_ = config.ticker_id;
    r.client_order_id_ = o.order_id;
    r.venue_order_id_ = o.order_id;
    r.side_ = o.side;
    r.offset_ = o.offset;
    r.order_type_ = Common::OrderType::LIMIT;
    r.price_ = price == Common::Price_INVALID ? o.price : price;
    r.exec_qty_ = static_cast<Common::Qty>(qty);
    r.leaves_qty_ = o.qty - static_cast<Common::Qty>(o.fills);
    gateway->publishClientResponse(gateway->nextExpectedResponseSequence(), r);
    logResponseFast(r.client_order_id_, type, qty);
}

void SimNowExecution::finish(Order& o) {
    if (o.done || !o.has_terminal || o.fills < o.reported_fills) return;
    if (UNLIKELY(o.fills > o.reported_fills)) {
        throw std::runtime_error("CTP order/trade quantity mismatch");
    }
    if (o.fills < static_cast<int>(o.qty)) {
        publish(o, o.rejected ? Exchange::ClientResponseType::REJECTED
                              : Exchange::ClientResponseType::CANCELED);
    }
    markDone(o);
}

void SimNowExecution::cancel(Order& o, const Exchange::ClientRequest* observed) {
    if (o.done || o.has_terminal || o.cancel_sent ||
        control.disconnected.load(std::memory_order_acquire)) {
        return;
    }
    auto& p = working_cancel_;
    copyCStr(p.OrderRef, o.ref);
    copyCStr(p.OrderSysID, o.sys);
    const int action_id = ++next_id;
    p.OrderActionRef = action_id;
    o.cancel_id = action_id;
    o.cancel_sent = true;
    int rc = 0;
    if (observed != nullptr && observed->trace_.t[4] != 0) {
        auto trace = observed->trace_;
        rc = transport->cancelObserved(p, action_id, trace);
        if (config.measurement) config.measurement->recordTrace(*observed, trace, rc);
    } else {
        Common::PerformanceTrace empty_trace{};
        rc = transport->cancelObserved(p, action_id, empty_trace);
    }
    if (UNLIKELY(rc != 0)) {
        publish(o, Exchange::ClientResponseType::CANCEL_REJECTED);
        fail("Cancellation not submitted; order remains unresolved");
    }
}

void SimNowExecution::submit(const Exchange::ClientRequest& r,
                             Common::PerformanceTrace* mutable_trace) {
    if (UNLIKELY(r.client_id_ != gateway->clientId() || r.ticker_id_ != config.ticker_id)) {
        throw std::runtime_error("SimNow request identity mismatch");
    }
    if (UNLIKELY(r.type_ == Exchange::ClientRequestType::CANCEL)) {
        if (auto* o = findByOrderId(r.order_id_)) {
            cancel(*o, &r);
            return;
        }
        rejectRequest(r);
        return;
    }
    if (UNLIKELY(r.type_ != Exchange::ClientRequestType::NEW || !ready ||
                 control.stopping.load(std::memory_order_acquire) ||
                 control.fatal.load(std::memory_order_acquire) ||
                 r.order_type_ != Common::OrderType::LIMIT || r.qty_ != 1 ||
                 active_order_count_ != 0 ||
                 (r.side_ != Common::Side::BUY && r.side_ != Common::Side::SELL))) {
        rejectRequest(r);
        return;
    }
    const bool open = r.offset_ == Common::OrderOffset::OPEN;
    const int side = Common::sideToValue(r.side_);
    const int pos = net_position.load(std::memory_order_relaxed);
    if (UNLIKELY((open && pos != 0) ||
                 (!open && (r.offset_ != Common::OrderOffset::CLOSE_TODAY || pos != -side)))) {
        rejectRequest(r);
        return;
    }
    if (UNLIKELY(r.price_ <= 0 || r.price_ == Common::Price_INVALID ||
                 price_tick_ <= 0 || price_tick_ == Common::Price_INVALID ||
                 !isOnPriceTick(r.price_))) {
        rejectRequest(r);
        return;
    }

    auto& p = working_order_;
    const auto ref_num = ++next_ref;
    const auto ref_res = std::to_chars(p.OrderRef, p.OrderRef + sizeof(p.OrderRef) - 1, ref_num);
    if (UNLIKELY(ref_res.ec != std::errc{})) {
        throw std::invalid_argument("CTP field exceeds SDK width");
    }
    *ref_res.ptr = '\0';
    p.Direction = side > 0 ? THOST_FTDC_D_Buy : THOST_FTDC_D_Sell;
    p.CombOffsetFlag[0] = open ? THOST_FTDC_OF_Open : THOST_FTDC_OF_CloseToday;
    p.LimitPrice = Ctp::decimal(r.price_);

    const int insert_id = ++next_id;
    auto& stored = order_ring_[ref_num & kOrderRingMask];
    stored.ref_num = ref_num;
    stored.order_id = r.order_id_;
    stored.price = r.price_;
    stored.qty = r.qty_;
    stored.side = r.side_;
    stored.offset = r.offset_;
    stored.insert_id = insert_id;
    stored.cancel_id = 0;
    stored.fills = 0;
    stored.reported_fills = 0;
    stored.occupied = true;
    stored.accepted = false;
    stored.done = false;
    stored.cancel_sent = false;
    stored.cancel_rejected = false;
    stored.has_terminal = false;
    stored.rejected = false;
    stored.has_trade = false;
    const auto ref_len = static_cast<std::size_t>(ref_res.ptr - p.OrderRef);
    std::memcpy(stored.ref, p.OrderRef, ref_len + 1);
    stored.sys[0] = '\0';
    if (UNLIKELY(min_stored_ref_ == 0)) min_stored_ref_ = ref_num;
    max_stored_ref_ = ref_num;
    active_order_ = &stored;
    ++active_order_count_;

    int rc = 0;
    if (UNLIKELY(config.measurement != nullptr && r.trace_.t[4] != 0)) {
        if (LIKELY(mutable_trace != nullptr)) {
            rc = transport->insertObserved(p, insert_id, *mutable_trace);
            config.measurement->recordTrace(r, *mutable_trace, rc);
        } else {
            auto trace = r.trace_;
            rc = transport->insertObserved(p, insert_id, trace);
            config.measurement->recordTrace(r, trace, rc);
        }
    } else {
        Common::PerformanceTrace empty_trace{};
        rc = transport->insertObserved(p, insert_id, empty_trace);
    }
    if (UNLIKELY(rc != 0)) {
        publish(stored, Exchange::ClientResponseType::REJECTED);
        markDone(stored);
    }
}

void SimNowExecution::orderEvent(const CThostFtdcOrderField& p) {
    auto* found = findByRef(p.OrderRef);
    if (UNLIKELY(found == nullptr || p.FrontID != front || p.SessionID != session ||
                 config.instrument != p.InstrumentID)) {
        throw std::runtime_error("Unexpected order on exclusive SimNow account");
    }
    auto& o = *found;
    if (p.OrderSysID[0]) copyCStr(o.sys, p.OrderSysID);
    if (UNLIKELY(p.VolumeTraded < 0 || p.VolumeTraded > 1)) {
        throw std::runtime_error("Invalid CTP cumulative execution quantity");
    }
    o.reported_fills = std::max(o.reported_fills, p.VolumeTraded);
    if (o.done) return;
    if (UNLIKELY(p.OrderSubmitStatus == THOST_FTDC_OSS_CancelRejected && !o.cancel_rejected)) {
        publish(o, Exchange::ClientResponseType::CANCEL_REJECTED);
        o.cancel_rejected = true;
    }
    if (terminal(p.OrderStatus) || p.OrderSubmitStatus == THOST_FTDC_OSS_InsertRejected) {
        o.has_terminal = true;
        o.rejected = p.OrderSubmitStatus == THOST_FTDC_OSS_InsertRejected;
        finish(o);
        return;
    }
    if (!o.accepted &&
        (p.OrderStatus == THOST_FTDC_OST_NoTradeQueueing ||
         p.OrderStatus == THOST_FTDC_OST_PartTradedQueueing)) {
        publish(o, Exchange::ClientResponseType::ACCEPTED);
        o.accepted = true;
    }
}

void SimNowExecution::tradeEvent(const CThostFtdcTradeField& p) {
    auto* found = findByRef(p.OrderRef);
    if (UNLIKELY(found == nullptr || config.instrument != p.InstrumentID ||
                 std::strcmp(p.ExchangeID, "SHFE") != 0 || trading_day != p.TradingDay)) {
        throw std::runtime_error("Unexpected trade on exclusive SimNow account");
    }
    auto& o = *found;
    if (UNLIKELY(o.sys[0] != '\0' && std::strcmp(o.sys, p.OrderSysID) != 0)) {
        throw std::runtime_error("CTP trade order identity mismatch");
    }
    if (UNLIKELY(o.has_trade &&
                 std::strcmp(o.trade_day, p.TradingDay) == 0 &&
                 std::strcmp(o.trade_exchange, p.ExchangeID) == 0 &&
                 std::strcmp(o.trade_id, p.TradeID) == 0)) {
        return;
    }
    const auto fill_price = Ctp::price(p.Price);
    if (UNLIKELY(!p.TradeID[0] || p.Volume != 1 || o.fills != 0 || o.done ||
                 fill_price == Common::Price_INVALID ||
                 p.Direction != (o.side == Common::Side::BUY ? THOST_FTDC_D_Buy : THOST_FTDC_D_Sell) ||
                 p.OffsetFlag != (o.offset == Common::OrderOffset::OPEN ? THOST_FTDC_OF_Open
                                                                         : THOST_FTDC_OF_CloseToday))) {
        throw std::runtime_error("Invalid CTP execution");
    }
    copyCStr(o.trade_day, p.TradingDay);
    copyCStr(o.trade_exchange, p.ExchangeID);
    copyCStr(o.trade_id, p.TradeID);
    o.has_trade = true;
    o.fills += p.Volume;
    net_position.fetch_add(Common::sideToValue(o.side) * p.Volume, std::memory_order_acq_rel);
    publish(o, Exchange::ClientResponseType::FILLED, p.Volume, fill_price);
    // A trade is sufficient to close a fully filled order; late status callbacks are informational.
    markDone(o);
}

void SimNowExecution::event(const Ctp::Event& e) {
    if (LIKELY(e.kind == Kind::Order)) {
        if (const auto* p = std::get_if<CThostFtdcOrderField>(&e.payload)) orderEvent(*p);
        return;
    }
    if (LIKELY(e.kind == Kind::Trade)) {
        if (const auto* p = std::get_if<CThostFtdcTradeField>(&e.payload)) tradeEvent(*p);
        return;
    }
    if (e.kind == Kind::Disconnected) {
        control.disconnected.store(true, std::memory_order_release);
        // TODO(simnow-recovery): Reconcile private flow, orders, trades, and positions before resuming.
        throw std::runtime_error("CTP disconnected; execution status may be unknown");
    }
    if (e.kind == Kind::InsertError || e.kind == Kind::CancelError) {
        if (!e.error) return;
        const char* ref = nullptr;
        if (const auto* p = std::get_if<CThostFtdcInputOrderField>(&e.payload)) ref = p->OrderRef;
        if (const auto* p = std::get_if<CThostFtdcInputOrderActionField>(&e.payload)) ref = p->OrderRef;
        Order* found = findByRef(ref);
        if (found == nullptr) found = findByRequestId(e.kind, e.request_id);
        if (found == nullptr) throw std::runtime_error("Unmatched CTP order error");
        auto& o = *found;
        if (o.done) return;
        if (e.kind == Kind::InsertError) {
            o.rejected = true;
            o.has_terminal = true;
            finish(o);
        } else if (!o.cancel_rejected) {
            publish(o, Exchange::ClientResponseType::CANCEL_REJECTED);
            o.cancel_rejected = true;
        }
        return;
    }
    if (control.fatal.load(std::memory_order_acquire)) return;
    if (e.error) {
        if (startup_done && query_id && e.request_id == query_id && query_kind == Kind::Account) {
            query_id = 0;
            account = {NAN, NAN, NAN};
            account_valid_ = false;
            account_dirty_ = true;
            state(false);
            return;
        }
        throw std::runtime_error("CTP response error code=" + std::to_string(e.error));
    }
    if (e.kind == Kind::TraderConnected) {
        if (trader_connected) throw std::runtime_error("CTP reconnection is unsupported");
        trader_connected = true;
        request(Kind::Auth);
        return;
    }
    if (e.kind == Kind::Auth || e.kind == Kind::Login || e.kind == Kind::Settlement) {
        auto found = requests.find(e.request_id);
        if (found == requests.end() || found->second != e.kind || !e.last) return;
        requests.erase(found);
        if (e.kind == Kind::Auth) {
            request(Kind::Login);
        } else if (e.kind == Kind::Login) {
            const auto* p = std::get_if<CThostFtdcRspUserLoginField>(&e.payload);
            if (!p || !p->TradingDay[0]) throw std::runtime_error("Missing CTP login session");
            front = p->FrontID;
            session = p->SessionID;
            trading_day = p->TradingDay;
            initTemplates();
            {
                std::scoped_lock lock(control.market_state_mutex);
                control.market_state.trading_day = trading_day;
                if (!control.market_state.market_day.empty() &&
                    control.market_state.market_day != trading_day) {
                    throw std::runtime_error("Trading and market data trading days disagree");
                }
            }
            control.trading_day_yyyymmdd.store(parseTradingDayNum(p->TradingDay),
                                               std::memory_order_release);
            next_ref = p->MaxOrderRef[0] ? std::stoull(p->MaxOrderRef) : 0;
            request(Kind::Settlement);
        } else {
            queries = {Kind::Instrument, Kind::Account, Kind::Position, Kind::OrderQuery};
        }
        return;
    }
    if (e.request_id != query_id || e.kind != query_kind || !query_id) return;
    if (const auto* p = std::get_if<CThostFtdcInstrumentField>(&e.payload);
        p && config.instrument == p->InstrumentID) {
        const auto tick = Ctp::price(p->PriceTick);
        if (std::strcmp(p->ExchangeID, "SHFE") != 0 ||
            p->ProductClass != THOST_FTDC_PC_Futures || !p->IsTrading || p->VolumeMultiple <= 0 ||
            tick <= 0 || tick == Common::Price_INVALID || p->MinLimitOrderVolume > 1 ||
            p->MaxLimitOrderVolume < 1) {
            throw std::runtime_error("Configured instrument is not an eligible SHFE futures contract");
        }
        instrument = *p;
        volume_multiple_ = p->VolumeMultiple > 0 ? static_cast<double>(p->VolumeMultiple) : 1.0;
        initPriceTick(tick);
        instrument_seen = true;
    }
    if (const auto* p = std::get_if<CThostFtdcTradingAccountField>(&e.payload)) {
        if (std::strcmp(p->CurrencyID, "CNY") != 0 || !std::isfinite(p->Available) ||
            !std::isfinite(p->CurrMargin) || !std::isfinite(p->Balance)) {
            throw std::runtime_error("Invalid CTP account snapshot");
        }
        account = {p->Available, p->CurrMargin, p->Balance};
        account_valid_ = true;
        account_dirty_ = true;
        account_seen = true;
    }
    if (const auto* p = std::get_if<CThostFtdcInvestorPositionField>(&e.payload)) {
        if (p->Position != 0 || p->LongFrozen != 0 || p->ShortFrozen != 0) {
            throw std::runtime_error("SimNow startup requires an empty account");
        }
    }
    if (const auto* p = std::get_if<CThostFtdcOrderField>(&e.payload)) {
        if (!terminal(p->OrderStatus)) throw std::runtime_error("SimNow startup found an active order");
    }
    if (e.last) {
        if ((query_kind == Kind::Instrument && !instrument_seen) ||
            (query_kind == Kind::Account && !account_seen)) {
            throw std::runtime_error("Required CTP query returned no data");
        }
        if (query_kind == Kind::OrderQuery) startup_done = true;
        query_id = 0;
    }
}

void SimNowExecution::pollOrders() noexcept {
    // Advance the periodic clock divider unconditionally so 30s account refresh
    // stays active even while ready == false (e.g. during invalid-quote pauses).
    const bool clock_tick = (++poll_clock_counter_ & 1023U) == 0U;

    // Ultra-lean steady-state fast path: when active, healthy, no pending trader
    // callbacks, and between 1024-poll clock checks, return in a handful of cycles.
    if (LIKELY(startup_done && ready && !account_dirty_ && state_published &&
               query_id == 0 && queries.empty() && !clock_tick)) {
        if (LIKELY(trader_events.getNextToRead() == nullptr &&
                   !control.stopping.load(std::memory_order_acquire) &&
                   !control.fatal.load(std::memory_order_acquire) &&
                   !control.overflow.load(std::memory_order_acquire) &&
                   control.market_quote_valid.load(std::memory_order_acquire) &&
                   control.market_subscribed.load(std::memory_order_acquire))) {
            return;
        }
    }
    try {
        if (UNLIKELY(control.overflow.load(std::memory_order_acquire))) {
            control.overflow.store(false, std::memory_order_relaxed);
            fail("CTP callback queue exhausted; execution status may be unknown");
        }
        for (std::size_t batch = 0; batch < 256; ++batch) {
            const auto* pending = trader_events.getNextToRead();
            if (!pending) break;
            try { event(*pending); } catch (const std::exception& ex) { fail(ex.what()); }
            trader_events.updateReadIndex();
        }
        if (UNLIKELY(control.stopping.load(std::memory_order_acquire))) {
            state(false);
            if (active_order_ != nullptr) {
                cancel(*active_order_);
            } else if (active_order_count_ != 0) {
                for (auto& o : order_ring_) {
                    if (o.occupied && !o.done) cancel(o);
                }
            }
            if (!outstanding()) {
                std::scoped_lock lock(control.mutex);
                control.stop_done = true;
                control.changed.notify_all();
            }
            return;
        }
        if (UNLIKELY(control.fatal.load(std::memory_order_acquire))) {
            state(false);
            return;
        }

        const bool need_clock = !startup_done || query_id != 0 || !queries.empty() || clock_tick;
        if (UNLIKELY(need_clock)) {
            const auto now = Clock::now();
            if (query_id && now > query_deadline) {
                throw std::runtime_error("CTP query timed out");
            }
            if (startup_done && now >= next_account && !query_id && queries.empty()) {
                queries.push_back(Kind::Account);
                next_account = now + std::chrono::seconds(30);
            }
            if (!query_id && !queries.empty() && now >= next_query) {
                query_kind = queries.front();
                queries.pop_front();
                query_id = ++next_id;
                std::osyncstream(std::clog)
                        << "event=simnow_query stage=" << stage(query_kind)
                        << " request=" << query_id << '\n';
                if (query_kind == Kind::Account) account_seen = false;
                const auto rc = transport->request(query_kind, query_id);
                next_query = now + config.query_interval;
                query_deadline = now + std::chrono::seconds(10);
                if (rc == -2 || rc == -3) {
                    queries.push_front(query_kind);
                    query_id = 0;
                    if (startup_done) {
                        account = {NAN, NAN, NAN};
                        account_valid_ = false;
                        account_dirty_ = true;
                    }
                } else if (rc != 0) {
                    throw std::runtime_error("CTP query not submitted");
                }
            }
        }

        const bool market_ready =
                control.market_subscribed.load(std::memory_order_acquire) &&
                control.market_quote_valid.load(std::memory_order_acquire);
        const bool usable = startup_done && market_ready && account_valid_ &&
                            !control.fatal.load(std::memory_order_acquire);
        if (UNLIKELY(ready != usable || account_dirty_ || !state_published)) {
            state(usable);
        }
        if (UNLIKELY(usable && !control.active.load(std::memory_order_relaxed))) {
            {
                std::scoped_lock lock(control.mutex);
                if (!control.fatal.load(std::memory_order_acquire)) {
                    control.active.store(true, std::memory_order_release);
                }
            }
            control.changed.notify_all();
        }
    } catch (const std::exception& ex) {
        fail(ex.what());
    }
}

}  // namespace Trading
