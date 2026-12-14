#pragma once
#include "ctp_transport.h"
#include "simnow_control.h"
#include "trading/order_gw/order_gateway.h"
#include "trading/strategy/jev_decision.h"
#include <atomic>
#include <cmath>
#include <cstdint>
#include <deque>
#include <map>
#include <vector>

namespace Trading {
// Mutable execution state belongs to the OrderGateway worker, or its owner after join.
class SimNowExecution {
  public:
    using StateSink = std::function<void(bool, AccountState, double)>;
    SimNowExecution(OrderGateway* gateway, const SimNowConfig& config,
                    Ctp::Transport* transport, SimNowControl& control, StateSink sink);
    void enqueue(const Ctp::Event& event) noexcept;
    void handleRequest(const Exchange::ClientRequest& request) noexcept;
    void handleRequestMutable(Exchange::ClientRequest& request) noexcept;
    void pollOrders() noexcept;
    void state(bool enabled);
    bool outstanding() const noexcept { return active_order_count_ != 0; }
    int position() const noexcept { return net_position.load(std::memory_order_acquire); }

  private:
    using Clock = std::chrono::steady_clock;
    using Kind = Ctp::Kind;

    static constexpr std::size_t kOrderRingSize = 4096;
    static constexpr std::size_t kOrderRingMask = kOrderRingSize - 1;

    struct Order {
        std::uint64_t ref_num = 0;
        Common::OrderId order_id = Common::OrderId_INVALID;
        Common::Price price = Common::Price_INVALID;
        Common::Qty qty = 0;
        Common::Side side = Common::Side::INVALID;
        Common::OrderOffset offset = Common::OrderOffset::INVALID;
        int insert_id = 0, cancel_id = 0, fills = 0, reported_fills = 0;
        bool occupied = false, accepted = false, done = false, cancel_sent = false;
        bool cancel_rejected = false, has_terminal = false, rejected = false, has_trade = false;
        TThostFtdcOrderRefType ref{};
        TThostFtdcOrderSysIDType sys{};
        TThostFtdcDateType trade_day{};
        TThostFtdcExchangeIDType trade_exchange{};
        TThostFtdcTradeIDType trade_id{};
    };

    OrderGateway* gateway;
    const SimNowConfig& config;
    Ctp::Transport* transport;
    SimNowControl& control;
    StateSink state_sink;
    Common::LFQueue<Ctp::Event> trader_events;
    std::atomic<int> net_position{0};
    bool ready = false, trader_connected = false;
    bool instrument_seen = false, account_seen = false, startup_done = false;
    int next_id = 0, query_id = 0, front = 0, session = 0;
    std::uint64_t next_ref = 0;
    std::string trading_day;
    Kind query_kind = Kind::Instrument;
    std::deque<Kind> queries;
    std::map<int, Kind> requests;
    Clock::time_point next_query{}, query_deadline{}, next_account{};
    CThostFtdcInstrumentField instrument{};
    AccountState account{};
    AccountState published_account{NAN, NAN, NAN};
    bool state_published = false;
    bool account_valid_ = false;
    bool account_dirty_ = true;

    // Pre-allocated O(1) ring replacing std::map<std::string, Order> and per-order std::set.
    std::vector<Order> order_ring_;
    Order* active_order_ = nullptr;
    std::size_t active_order_count_ = 0;
    std::uint64_t min_stored_ref_ = 0;
    std::uint64_t max_stored_ref_ = 0;

    // Reusable pre-populated CTP structs (single-threaded gateway worker) and Lemire tick constants.
    CThostFtdcInputOrderField working_order_{};
    CThostFtdcInputOrderActionField working_cancel_{};
    Common::Price price_tick_ = Common::Price_INVALID;
    std::uint64_t price_tick_inv_ = 0;
    std::uint64_t price_tick_max_q_ = 0;
    unsigned int price_tick_shift_ = 0;
    double volume_multiple_ = 1.0;
    std::uint32_t poll_clock_counter_ = 0;

    void initTemplates();
    void initPriceTick(Common::Price tick) noexcept;
    [[nodiscard]] bool isOnPriceTick(Common::Price price) const noexcept;
    void markDone(Order& o) noexcept;
    [[nodiscard]] Order* findByRef(const char* ref_str) noexcept;
    [[nodiscard]] Order* findByOrderId(Common::OrderId id) noexcept;
    [[nodiscard]] Order* findByRequestId(Kind kind, int req_id) noexcept;
    [[gnu::noinline, gnu::cold]] void rejectRequest(const Exchange::ClientRequest& r);
    void fail(const std::string& reason);
    void request(Kind kind);
    void publish(Order& o, Exchange::ClientResponseType type, int qty = 0,
                 Common::Price price = Common::Price_INVALID);
    void finish(Order& o);
    void cancel(Order& o, const Exchange::ClientRequest* observed = nullptr);
    void submit(const Exchange::ClientRequest& r, Common::PerformanceTrace* mutable_trace = nullptr);
    void orderEvent(const CThostFtdcOrderField& p);
    void tradeEvent(const CThostFtdcTradeField& p);
    void event(const Ctp::Event& e);
};
}  // namespace Trading
