#include "trading/venue/simex/simex_venue_adapter.h"
#include "common/flat_level_book.h"
#include "transport/protocol.h"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <deque>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>
#include <unordered_map>

namespace Trading {
namespace {
namespace Wire = simex::transport;
namespace Venue = simex::common;
using Clock = std::chrono::steady_clock;

auto address(std::uint16_t port) -> sockaddr_in {
    sockaddr_in result{};
    result.sin_family = AF_INET;
    result.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    result.sin_port = htons(port);
    return result;
}

auto wouldBlock() -> bool { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }

auto side(Venue::Side value) -> Common::Side {
    if (value == Venue::Side::BUY) return Common::Side::BUY;
    if (value == Venue::Side::SELL) return Common::Side::SELL;
    throw std::runtime_error("Invalid simex side");
}

auto effect(Common::OrderOffset offset) -> Venue::PositionEffect {
    switch (offset) {
        case Common::OrderOffset::OPEN: return Venue::PositionEffect::OPEN;
        case Common::OrderOffset::CLOSE_TODAY: return Venue::PositionEffect::CLOSE_TODAY;
        case Common::OrderOffset::CLOSE_YESTERDAY: return Venue::PositionEffect::CLOSE_YESTERDAY;
        default: throw std::invalid_argument("Simex requires an explicit position effect");
    }
}

auto validPrice(Common::Price price) -> bool { return price > 0 && price != Common::Price_INVALID; }
auto validQty(Common::Qty qty) -> bool { return qty > 0 && qty != Common::Qty_INVALID; }

void checkHeader(const Wire::FrameHeader& header, Wire::MessageKind kind, std::size_t payload) {
    if (header.version != Wire::kProtocolVersion || header.reserved != 0 ||
        header.kind != static_cast<std::uint8_t>(kind) || header.payload_size != payload)
        throw std::runtime_error("Simex frame version, kind, or size mismatch");
}
}

auto SimexVenueConfig::fromJson(const nlohmann::json& value, Common::TickerId ticker) -> SimexVenueConfig {
    SimexVenueConfig config;
    config.host = value.value("host", std::string("127.0.0.1"));
    const auto tcp = value.value("tcp_port", 19001);
    const auto udp = value.value("udp_port", 19002);
    const auto connect_ms = value.value("connect_timeout_ms", 5000);
    const auto feed_ms = value.value("feed_timeout_ms", 5000);
    const auto capacity = value.value("buffer_capacity", 4096);
    if (config.host != "127.0.0.1" || tcp < 1 || tcp > 65535 || udp < 1 || udp > 65535 ||
        connect_ms < 1 || feed_ms < 1 || capacity < 1 || capacity > 1048576 || ticker >= Common::ME_MAX_TICKERS)
        throw std::invalid_argument("Invalid simex venue configuration");
    config.tcp_port = static_cast<std::uint16_t>(tcp);
    config.udp_port = static_cast<std::uint16_t>(udp);
    config.ticker_id = ticker;
    config.connect_timeout = std::chrono::milliseconds(connect_ms);
    config.feed_timeout = std::chrono::milliseconds(feed_ms);
    config.capacity = static_cast<std::size_t>(capacity);
    return config;
}

struct SimexVenueAdapter::Impl {
    struct Order {
        Exchange::ClientRequest request;
        Common::Qty remaining = 0;
        bool terminal = false;
        bool cancel_pending = false;
    };
    MarketDataConsumer* market;
    OrderGateway* gateway;
    SimexVenueConfig config;
    std::atomic<bool> running{false};
    bool started = false;
    int tcp = -1, udp = -1;
    bool synchronized = false, usable = false;
    std::uint64_t request_sequence = 0, response_sequence = 0, market_sequence = 0, snapshot_sequence = 0;
    std::size_t participant_response_sequence = 1;
    std::deque<Wire::WireRequest> outgoing;
    std::size_t sent = 0, received = 0;
    Wire::WireResponse incoming{};
    Clock::time_point last_packet{}, last_write{}, ahead_since{};
    std::uint64_t advertised_sequence = 0;
    std::unordered_map<Common::OrderId, Order> orders;
    std::unordered_map<Venue::MarketOrderId, simex::exchange::MarketUpdate> book;
    std::map<std::uint64_t, simex::exchange::MarketUpdate> pending;
    Common::Price last_trade = Common::Price_INVALID;
    std::int64_t net_position = 0;

    // Per-datagram depth aggregation storage. The level bound is the
    // compile-time snapshot depth, so this is deliberately not a MemPool
    // site: there is no runtime capacity to pool against.
    struct LevelAggregate {
        Common::Price price = 0;
        std::uint64_t qty = 0;
    };
    std::array<LevelAggregate, Common::DEPTH_SNAPSHOT_LEVELS> bid_levels{};
    std::array<LevelAggregate, Common::DEPTH_SNAPSHOT_LEVELS> ask_levels{};
    std::size_t bid_level_count = 0, ask_level_count = 0;

    // Incremental per-side aggregated level books keep publishBook() O(1) on
    // every UDP update instead of scanning the entire order map. Falls back to
    // the full scan only if a synthetic book exceeds 4096 distinct prices.
    Common::FlatLevelSide<Common::Price, std::uint64_t, 4096, true> bid_side_levels;
    Common::FlatLevelSide<Common::Price, std::uint64_t, 4096, false> ask_side_levels;
    bool incremental_levels_overflowed = false;

    void addAggregatedLevel(Venue::Side s, Common::Price price, std::uint64_t qty) noexcept {
        if (incremental_levels_overflowed) return;
        const bool ok = s == Venue::Side::BUY ? bid_side_levels.addQty(price, qty)
                                              : ask_side_levels.addQty(price, qty);
        if (!ok) incremental_levels_overflowed = true;
    }

    void subAggregatedLevel(Venue::Side s, Common::Price price, std::uint64_t qty) noexcept {
        if (incremental_levels_overflowed) return;
        if (s == Venue::Side::BUY) bid_side_levels.subQty(price, qty);
        else ask_side_levels.subQty(price, qty);
    }

    // Accumulate one resting order into the sorted per-side top levels. Bids
    // keep the highest prices (descending), asks the lowest (ascending). When
    // the array is full a strictly better price evicts the worst retained
    // level; a worse price is skipped. A level can only leave through
    // eviction by five strictly better prices, so an evicted price can never
    // re-enter the published top levels and its later contributions stay
    // irrelevant. Aggregation therefore matches the previous ordered-map
    // behavior exactly.
    static void aggregate(std::array<LevelAggregate, Common::DEPTH_SNAPSHOT_LEVELS>& levels,
                          std::size_t& count, bool descending,
                          Common::Price price, std::uint64_t qty) {
        const auto end = levels.begin() + static_cast<std::ptrdiff_t>(count);
        const auto found = descending
                ? std::lower_bound(levels.begin(), end, price,
                                   [](const LevelAggregate& level, Common::Price value) {
                                       return level.price > value;
                                   })
                : std::lower_bound(levels.begin(), end, price,
                                   [](const LevelAggregate& level, Common::Price value) {
                                       return level.price < value;
                                   });
        const auto index = static_cast<std::size_t>(found - levels.begin());
        if (index < count && found->price == price) {
            found->qty += qty;
            return;
        }
        if (count < levels.size()) {
            for (std::size_t shift = count; shift > index; --shift) levels[shift] = levels[shift - 1];
            levels[index] = {price, qty};
            ++count;
            return;
        }
        if (index == levels.size()) return;
        for (std::size_t shift = levels.size() - 1; shift > index; --shift) levels[shift] = levels[shift - 1];
        levels[index] = {price, qty};
    }

    Impl(MarketDataConsumer* md, OrderGateway* og, SimexVenueConfig cfg)
        : market(md), gateway(og), config(std::move(cfg)) {
        if (!market || !gateway || market->clientId() != gateway->clientId() ||
            gateway->clientId() == Common::ClientId_INVALID)
            throw std::invalid_argument("Invalid simex participant boundaries");
    }
    ~Impl() { stop(); }

    void prepare() {
        if (started) throw std::logic_error("Simex adapter requires a fresh process for each run");
        if (market->running() || gateway->running())
            throw std::logic_error("Prepare Simex before starting business workers");
        started = true;
        try {
            udp = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            tcp = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (udp < 0 || tcp < 0) throw std::runtime_error("Cannot create simex sockets");
            const auto local = address(config.udp_port);
            if (::bind(udp, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) < 0)
                throw std::runtime_error("Cannot bind simex UDP receive port");
            const auto remote = address(config.tcp_port);
            if (::connect(tcp, reinterpret_cast<const sockaddr*>(&remote), sizeof(remote)) < 0) {
                if (errno != EINPROGRESS) throw std::runtime_error("Cannot connect to simex TCP gateway");
                pollfd descriptor{tcp, POLLOUT, 0};
                if (::poll(&descriptor, 1, static_cast<int>(config.connect_timeout.count())) <= 0)
                    throw std::runtime_error("Simex TCP connection timeout");
                int error = 0;
                socklen_t length = sizeof(error);
                if (::getsockopt(tcp, SOL_SOCKET, SO_ERROR, &error, &length) < 0 || error != 0)
                    throw std::runtime_error("Simex TCP connection failed");
            }
            last_packet = Clock::now();
            gateway->setRequestHandler([this](std::size_t, const auto& request) { submit(request); });
            gateway->setPollHandler([this] { pollOrders(); });
            market->setPollHandler([this] { pollMarket(); });
            running.store(true);
            std::clog << "event=simex_connected state=waiting_for_market_data\n";
        } catch (...) { stop(); throw; }
    }

    void stop() {
        if (market->running() || gateway->running())
            throw std::logic_error("Join business workers before stopping Simex");
        running.store(false);
        gateway->setRequestHandler({});
        gateway->setPollHandler({});
        market->setPollHandler({});
        if (tcp >= 0) { ::close(tcp); tcp = -1; }
        if (udp >= 0) { ::close(udp); udp = -1; }
    }

    void reject(const Exchange::ClientRequest& request, const char* reason) {
        Exchange::ClientResponse response;
        response.type_ = request.type_ == Exchange::ClientRequestType::CANCEL
                ? Exchange::ClientResponseType::CANCEL_REJECTED : Exchange::ClientResponseType::REJECTED;
        response.client_id_ = gateway->clientId();
        response.ticker_id_ = request.ticker_id_;
        response.client_order_id_ = request.order_id_;
        response.side_ = request.side_;
        response.price_ = request.price_;
        response.exec_qty_ = 0;
        response.leaves_qty_ = request.qty_;
        response.order_type_ = request.order_type_;
        response.offset_ = request.offset_;
        gateway->publishClientResponse(participant_response_sequence++, response);
        std::clog << "event=simex_local_rejection order_id=" << request.order_id_ << " reason=" << reason << '\n';
    }

    void submit(const Exchange::ClientRequest& request) {
        const auto is_cancel = request.type_ == Exchange::ClientRequestType::CANCEL;
        if (request.client_id_ != gateway->clientId() || request.ticker_id_ != config.ticker_id ||
            request.order_id_ == Common::OrderId_INVALID ||
            (request.side_ != Common::Side::BUY && request.side_ != Common::Side::SELL) ||
            (!is_cancel && request.type_ != Exchange::ClientRequestType::NEW)) {
            reject(request, "invalid_request"); return;
        }
        if (!is_cancel && (!validQty(request.qty_) || request.qty_ > static_cast<Common::Qty>(INT32_MAX) ||
            (request.order_type_ != Common::OrderType::LIMIT && request.order_type_ != Common::OrderType::MARKET) ||
            (request.order_type_ == Common::OrderType::LIMIT && !validPrice(request.price_)))) {
            reject(request, "unsupported_order"); return;
        }
        auto found = orders.find(request.order_id_);
        if (is_cancel && (found == orders.end() || found->second.terminal || found->second.cancel_pending)) {
            reject(request, "order_not_cancelable"); return;
        }
        if (!is_cancel && found != orders.end()) { reject(request, "duplicate_order_id"); return; }
        if (!is_cancel && request.offset_ == Common::OrderOffset::OPEN) {
            const bool buy = request.side_ == Common::Side::BUY;
            bool opposite = (buy && net_position < 0) || (!buy && net_position > 0);
            for (const auto& [id, order] : orders) {
                (void)id;
                opposite = opposite || (!order.terminal && order.request.offset_ == Common::OrderOffset::OPEN &&
                                         order.request.side_ != request.side_);
            }
            if (opposite) { reject(request, "opposite_open_exposure"); return; }
        }
        const auto& original = is_cancel ? found->second.request : request;
        Wire::WireRequest wire{};
        try { wire.request.position_effect = effect(original.offset_); }
        catch (const std::invalid_argument&) { reject(request, "unsupported_offset"); return; }
        wire.header.kind = static_cast<std::uint8_t>(Wire::MessageKind::REQUEST);
        wire.header.payload_size = sizeof(wire.request);
        wire.request.type = is_cancel ? Venue::RequestType::CANCEL : Venue::RequestType::NEW;
        wire.request.client_id = request.client_id_;
        wire.request.ticker_id = 0;
        wire.request.client_order_id = request.order_id_;
        wire.request.side = original.side_ == Common::Side::BUY ? Venue::Side::BUY : Venue::Side::SELL;
        wire.request.order_type = original.order_type_ == Common::OrderType::LIMIT ? Venue::OrderType::LIMIT : Venue::OrderType::MARKET;
        wire.request.time_in_force = Venue::TimeInForce::DAY;
        wire.request.price_ticks = original.price_;
        wire.request.qty = original.qty_;
        // The venue stamps receive time from its own realtime clock.
        wire.request.rx_time = 0;
        if (outgoing.size() >= config.capacity) throw std::runtime_error("Simex outbound buffer overflow");
        if (orders.size() >= config.capacity) {
            for (auto it = orders.begin(); it != orders.end();) {
                if (it->second.terminal && !it->second.cancel_pending) it = orders.erase(it);
                else ++it;
            }
        }
        if (!is_cancel) {
            if (orders.size() >= config.capacity) throw std::runtime_error("Simex order metadata capacity exhausted");
            orders.emplace(request.order_id_, Order{request, request.qty_});
        } else found->second.cancel_pending = true;
        if (outgoing.empty()) last_write = Clock::now();
        outgoing.push_back(wire);
    }

    void response(const Wire::WireResponse& wire) {
        checkHeader(wire.header, Wire::MessageKind::RESPONSE, sizeof(wire.response));
        if (wire.header.sequence != response_sequence++) throw std::runtime_error("Simex response sequence gap");
        const auto& value = wire.response;
        if (value.client_id != gateway->clientId() || value.ticker_id != 0)
            throw std::runtime_error("Simex private response identity mismatch");
        const auto found = orders.find(value.client_order_id);
        if (found == orders.end()) throw std::runtime_error("Simex response refers to unknown order");
        auto& order = found->second;
        if (side(value.side) != order.request.side_ || value.position_effect != effect(order.request.offset_))
            throw std::runtime_error("Simex response attributes mismatch");
        Exchange::ClientResponse out;
        out.client_id_ = value.client_id;
        out.ticker_id_ = config.ticker_id;
        out.client_order_id_ = value.client_order_id;
        out.venue_order_id_ = value.market_order_id;
        out.side_ = side(value.side);
        out.price_ = value.price_ticks;
        out.exec_qty_ = value.exec_qty;
        out.leaves_qty_ = value.leaves_qty;
        out.order_type_ = order.request.order_type_;
        out.offset_ = order.request.offset_;
        switch (value.type) {
            case Venue::ResponseType::ACCEPTED: out.type_ = Exchange::ClientResponseType::ACCEPTED; break;
            case Venue::ResponseType::REJECTED: out.type_ = Exchange::ClientResponseType::REJECTED; order.terminal = true; break;
            case Venue::ResponseType::CANCELED: out.type_ = Exchange::ClientResponseType::CANCELED; order.terminal = true; order.cancel_pending = false; break;
            case Venue::ResponseType::CANCEL_REJECTED: out.type_ = Exchange::ClientResponseType::CANCEL_REJECTED; order.cancel_pending = false; break;
            case Venue::ResponseType::FILLED:
                if (order.terminal || !validQty(value.exec_qty) || !validPrice(value.price_ticks) ||
                    value.exec_qty > order.remaining || value.leaves_qty != order.remaining - value.exec_qty)
                    throw std::runtime_error("Invalid simex execution quantities");
                out.type_ = Exchange::ClientResponseType::FILLED;
                order.remaining = value.leaves_qty;
                order.terminal = value.leaves_qty == 0;
                net_position += (out.side_ == Common::Side::BUY ? 1 : -1) * static_cast<std::int64_t>(value.exec_qty);
                if (net_position < INT32_MIN || net_position > INT32_MAX)
                    throw std::runtime_error("Simex position exceeds participant representation");
                break;
            default: throw std::runtime_error("Unsupported simex response kind");
        }
        gateway->publishClientResponse(participant_response_sequence++, out);
        std::clog << "event=simex_response order_id=" << value.client_order_id
                  << " type=" << Exchange::clientResponseTypeToString(out.type_)
                  << " exec_qty=" << value.exec_qty << " leaves_qty=" << value.leaves_qty
                  << " reason=" << simex::common::reasonCodeToString(value.reason) << '\n';
    }

    void apply(const simex::exchange::MarketUpdate& update, bool snapshot = false) {
        if (update.ticker_id != 0) throw std::runtime_error("Unexpected simex instrument");
        (void)side(update.side);
        if (!validPrice(update.price_ticks) ||
            (update.type != Venue::MarketUpdateType::TRADE && update.market_order_id == Venue::INVALID_ORDER_ID))
            throw std::runtime_error("Invalid simex market price or order id");
        if (snapshot) {
            if ((update.type != Venue::MarketUpdateType::ADD && update.type != Venue::MarketUpdateType::MODIFY) ||
                !validQty(update.qty) || !book.emplace(update.market_order_id, update).second)
                throw std::runtime_error("Invalid simex snapshot order");
            addAggregatedLevel(update.side, update.price_ticks, update.qty);
        } else {
            const auto found = book.find(update.market_order_id);
            switch (update.type) {
                case Venue::MarketUpdateType::ADD:
                    if (!validQty(update.qty) || !book.emplace(update.market_order_id, update).second)
                        throw std::runtime_error("Invalid simex ADD");
                    addAggregatedLevel(update.side, update.price_ticks, update.qty);
                    break;
                case Venue::MarketUpdateType::MODIFY:
                    if (found == book.end() || !validQty(update.leaves_qty))
                        throw std::runtime_error("Invalid simex MODIFY");
                    subAggregatedLevel(found->second.side, found->second.price_ticks, found->second.qty);
                    found->second = update;
                    found->second.qty = update.leaves_qty;
                    addAggregatedLevel(found->second.side, found->second.price_ticks, found->second.qty);
                    break;
                case Venue::MarketUpdateType::CANCEL:
                    if (found == book.end()) throw std::runtime_error("Invalid simex CANCEL");
                    subAggregatedLevel(found->second.side, found->second.price_ticks, found->second.qty);
                    book.erase(found);
                    break;
                case Venue::MarketUpdateType::TRADE:
                    if (!validQty(update.qty)) throw std::runtime_error("Invalid simex TRADE");
                    last_trade = update.price_ticks;
                    break;
                default: throw std::runtime_error("Unsupported simex market kind");
            }
        }
        if (book.size() > config.capacity) throw std::runtime_error("Simex book capacity exceeded");
    }

    void publishBook() {
        bid_level_count = 0;
        ask_level_count = 0;
        if (!incremental_levels_overflowed) {
            bid_side_levels.forEachBest(
                    Common::DEPTH_SNAPSHOT_LEVELS,
                    [&](std::size_t idx, Common::Price price, std::uint64_t qty) {
                        bid_levels[idx] = {price, qty};
                        bid_level_count = idx + 1;
                    });
            ask_side_levels.forEachBest(
                    Common::DEPTH_SNAPSHOT_LEVELS,
                    [&](std::size_t idx, Common::Price price, std::uint64_t qty) {
                        ask_levels[idx] = {price, qty};
                        ask_level_count = idx + 1;
                    });
        } else {
            for (const auto& [id, order] : book) {
                (void)id;
                if (order.side == Venue::Side::BUY)
                    aggregate(bid_levels, bid_level_count, true, order.price_ticks, order.qty);
                else
                    aggregate(ask_levels, ask_level_count, false, order.price_ticks, order.qty);
            }
        }
        Exchange::MarketUpdate update;
        update.type_ = Exchange::MarketUpdateType::DEPTH_SNAPSHOT;
        update.ticker_id_ = config.ticker_id;
        auto copy = [](const std::array<LevelAggregate, Common::DEPTH_SNAPSHOT_LEVELS>& levels,
                       std::size_t count,
                       std::array<Exchange::PriceLevel, Common::DEPTH_SNAPSHOT_LEVELS>& output) {
            for (std::size_t index = 0; index < count; ++index) {
                if (levels[index].qty >= Common::Qty_INVALID) throw std::runtime_error("Simex aggregate quantity overflow");
                output[index] = {levels[index].price, static_cast<Common::Qty>(levels[index].qty)};
            }
        };
        copy(bid_levels, bid_level_count, update.depth_snapshot_.bids_);
        copy(ask_levels, ask_level_count, update.depth_snapshot_.asks_);
        update.depth_snapshot_.last_price_ = last_trade;
        // v1 has no session volume, open interest, or historical last trade.
        // TODO(simex-counterparty): Once the market-data contract is available,
        // decide which session statistics belong in snapshots and which are
        // required for Jev readiness. Keep unavailable fields unknown until then.
        update.depth_snapshot_.open_interest_ = std::numeric_limits<double>::quiet_NaN();
        // TODO(simex-counterparty): Use the counterparty's quote cadence to decide
        // whether unchanged quotes expire and when evaluations must pause.
        // Periodic snapshots currently prove transport liveness, not quote freshness.
        const bool ready = bid_level_count > 0 && ask_level_count > 0 &&
                           bid_levels[0].price < ask_levels[0].price;
        if (ready != usable) std::clog << "event=simex_market_state state=" << (ready ? "ready" : "waiting_for_market_data") << '\n';
        usable = ready;
        market->publishMarketUpdate(update);
    }

    void datagram(const std::byte* bytes, std::size_t size) {
        if (size < sizeof(Wire::FrameHeader)) throw std::runtime_error("Truncated simex datagram");
        Wire::FrameHeader header;
        std::memcpy(&header, bytes, sizeof(header));
        if (header.kind == static_cast<std::uint8_t>(Wire::MessageKind::UPDATE)) {
            checkHeader(header, Wire::MessageKind::UPDATE, sizeof(simex::exchange::MarketUpdate));
            if (size != sizeof(Wire::WireUpdate)) throw std::runtime_error("Invalid simex incremental size");
            Wire::WireUpdate wire;
            std::memcpy(&wire, bytes, sizeof(wire));
            if (!synchronized) {
                if (pending.size() >= config.capacity || !pending.emplace(header.sequence, wire.update).second)
                    throw std::runtime_error("Simex startup buffer overflow or duplicate sequence");
                return;
            }
            if (header.sequence <= snapshot_sequence) return;
            if (header.sequence != market_sequence + 1) throw std::runtime_error("Simex market sequence gap");
            apply(wire.update);
            market_sequence = header.sequence;
            publishBook();
        } else if (header.kind == static_cast<std::uint8_t>(Wire::MessageKind::SNAPSHOT)) {
            checkHeader(header, Wire::MessageKind::SNAPSHOT, size - sizeof(header));
            if (size < sizeof(Wire::WireSnapshotPrefix)) throw std::runtime_error("Truncated simex snapshot");
            Wire::WireSnapshotPrefix prefix;
            std::memcpy(&prefix, bytes, sizeof(prefix));
            if (prefix.reserved != 0 || prefix.order_count > config.capacity ||
                size != sizeof(prefix) + static_cast<std::size_t>(prefix.order_count) * sizeof(Wire::WireSnapshotOrder))
                throw std::runtime_error("Invalid simex snapshot size");
            if (synchronized) {
                // A snapshot may precede increments still queued at the publisher.
                // Do not install it, but use its watermark to detect a lost tail.
                advertised_sequence = std::max(advertised_sequence, header.sequence);
                if (advertised_sequence > market_sequence && ahead_since == Clock::time_point{}) ahead_since = Clock::now();
                return;
            }
            for (std::uint32_t i = 0; i < prefix.order_count; ++i) {
                Wire::WireSnapshotOrder order;
                std::memcpy(&order, bytes + sizeof(prefix) + i * sizeof(order), sizeof(order));
                if (order.sequence == 0 || order.sequence > header.sequence) throw std::runtime_error("Invalid snapshot order sequence");
                apply(order.update, true);
            }
            snapshot_sequence = market_sequence = header.sequence;
            for (const auto& [sequence, update] : pending) {
                if (sequence <= market_sequence) continue;
                if (sequence != market_sequence + 1) throw std::runtime_error("Simex startup sequence gap");
                apply(update);
                market_sequence = sequence;
            }
            pending.clear();
            synchronized = true;
            publishBook();
        } else throw std::runtime_error("Unknown simex datagram kind");
    }

    void pollOrders() {
        try {
            pollfd descriptor{tcp, static_cast<short>(POLLIN | (outgoing.empty() ? 0 : POLLOUT)), 0};
            const auto result = ::poll(&descriptor, 1, 1);
            if (result < 0 && !wouldBlock()) throw std::runtime_error("Simex TCP poll failed");
            if (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL))
                throw std::runtime_error("Simex transport disconnected");
            if (descriptor.revents & POLLIN) {
                for (std::size_t batch = 0; batch < 256; ++batch) {
                    const auto count = ::recv(tcp, reinterpret_cast<char*>(&incoming) + received, sizeof(incoming) - received, 0);
                    if (count == 0) throw std::runtime_error("Simex TCP disconnected; execution status may be unknown");
                    if (count < 0) { if (wouldBlock()) break; throw std::runtime_error("Simex TCP read failed"); }
                    received += static_cast<std::size_t>(count);
                    if (received == sizeof(incoming)) { response(incoming); incoming = {}; received = 0; }
                }
            }
            if (!outgoing.empty() && (descriptor.revents & POLLOUT)) {
                auto& wire = outgoing.front();
                if (sent == 0) wire.header.sequence = request_sequence;
                const auto count = ::send(tcp, reinterpret_cast<const char*>(&wire) + sent, sizeof(wire) - sent, MSG_NOSIGNAL);
                if (count < 0 && !wouldBlock()) throw std::runtime_error("Simex TCP send failed; execution status may be unknown");
                if (count > 0) { sent += static_cast<std::size_t>(count); last_write = Clock::now(); }
                if (sent == sizeof(wire)) { outgoing.pop_front(); sent = 0; ++request_sequence; }
            }
            if (!outgoing.empty() && Clock::now() - last_write > config.connect_timeout)
                throw std::runtime_error("Simex TCP send timeout; execution status may be unknown");
        } catch (const std::exception& error) {
            std::cerr << "event=simex_fatal reason=" << error.what() << std::endl;
            std::terminate();
        }
    }

    void pollMarket() {
        try {
            pollfd descriptor{udp, POLLIN, 0};
            const auto result = ::poll(&descriptor, 1, 1);
            if (result < 0 && !wouldBlock()) throw std::runtime_error("Simex UDP poll failed");
            if (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL))
                throw std::runtime_error("Simex market transport disconnected");
            if (descriptor.revents & POLLIN) {
                std::array<std::byte, 65536> bytes;
                for (std::size_t batch = 0; batch < 256; ++batch) {
                    sockaddr_in sender{};
                    socklen_t length = sizeof(sender);
                    const auto count = ::recvfrom(udp, bytes.data(), bytes.size(), MSG_TRUNC,
                                                 reinterpret_cast<sockaddr*>(&sender), &length);
                    if (count < 0) { if (wouldBlock()) break; throw std::runtime_error("Simex UDP read failed"); }
                    if (sender.sin_addr.s_addr != htonl(INADDR_LOOPBACK) || count > 65507)
                        throw std::runtime_error("Invalid simex UDP source or size");
                    datagram(bytes.data(), static_cast<std::size_t>(count));
                    last_packet = Clock::now();
                }
            }
            if (Clock::now() - last_packet > config.feed_timeout)
                throw std::runtime_error("Simex market-data transport timeout");
            if (market_sequence >= advertised_sequence) ahead_since = {};
            if (ahead_since != Clock::time_point{} && Clock::now() - ahead_since > config.feed_timeout)
                throw std::runtime_error("Simex snapshot confirms missing market increments");
        } catch (const std::exception& error) {
            std::cerr << "event=simex_fatal reason=" << error.what() << std::endl;
            std::terminate();
        }
    }
};

SimexVenueAdapter::SimexVenueAdapter(MarketDataConsumer* market, OrderGateway* orders, SimexVenueConfig config)
    : impl_(std::make_unique<Impl>(market, orders, std::move(config))) {}
SimexVenueAdapter::~SimexVenueAdapter() = default;
auto SimexVenueAdapter::prepare() -> void { impl_->prepare(); }
auto SimexVenueAdapter::stop() -> void { impl_->stop(); }
auto SimexVenueAdapter::running() const noexcept -> bool { return impl_->running.load(); }
}  // namespace Trading
