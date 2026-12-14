#include "order_manager.h"

#include <algorithm>
#include <cstdlib>

#include "trade_engine.h"

namespace Trading {

auto OrderManager::onOrderUpdate(const Exchange::ClientResponse& response)
        -> void {
    if (response.ticker_id_ >= orders_.size()) {
        return;
    }

    auto& order = orders_.at(response.ticker_id_).at(
            Common::sideToIndex(response.side_));
    // A late cancel rejection must not change a newer order on the same side.
    if (order.order_id_ != response.client_order_id_) return;
    switch (response.type_) {
        case Exchange::ClientResponseType::ACCEPTED:
            order.order_state_ = OMOrderState::LIVE;
            break;
        case Exchange::ClientResponseType::FILLED:
            order.qty_ = response.leaves_qty_;
            if (order.qty_ == 0) {
                order.order_state_ = OMOrderState::DEAD;
            }
            break;
        case Exchange::ClientResponseType::CANCELED:
        case Exchange::ClientResponseType::REJECTED:
            order.order_state_ = OMOrderState::DEAD;
            break;
        case Exchange::ClientResponseType::CANCEL_REJECTED:
            if (order.order_state_ == OMOrderState::PENDING_CANCEL) order.order_state_ = OMOrderState::LIVE;
            break;
        case Exchange::ClientResponseType::INVALID:
            break;
    }
}

auto OrderManager::moveOrders(Common::TickerId ticker_id,
                                                            Common::Price bid_price,
                                                            Common::Price ask_price, Common::Qty clip)
        -> void {
    auto& bid_order = orders_.at(ticker_id).at(Common::sideToIndex(Common::Side::BUY));
    auto& ask_order = orders_.at(ticker_id).at(Common::sideToIndex(Common::Side::SELL));
    moveOrder(bid_order, ticker_id, bid_price, Common::Side::BUY, clip,
                        Common::OrderOffset::OPEN);
    moveOrder(ask_order, ticker_id, ask_price, Common::Side::SELL, clip,
                        Common::OrderOffset::OPEN);
}

auto OrderManager::moveOpenOrder(Common::TickerId ticker_id,
                                                                  Common::Price price, Common::Side side,
                                                                  Common::Qty qty) -> void {
    auto& order = orders_.at(ticker_id).at(Common::sideToIndex(side));
    moveOrder(order, ticker_id, price, side, qty, Common::OrderOffset::OPEN);
}

auto OrderManager::moveCloseOrder(Common::TickerId ticker_id,
                                                                    Common::Price price, Common::Side side,
                                                                    Common::Qty qty) -> void {
    if (risk_manager_ == nullptr) {
        return;
    }
    const auto offset = risk_manager_->resolveCloseOffset(ticker_id, qty);
    if (offset == Common::OrderOffset::INVALID) {
        return;
    }
    const auto available_qty = risk_manager_->closeableQty(ticker_id, offset);
    const auto order_qty = std::min(qty, available_qty);
    if (order_qty == 0 ||
            risk_manager_->checkPreTradeRisk(ticker_id, side, offset, order_qty) !=
            RiskCheckResult::ALLOWED) {
        return;
    }
    auto& order = orders_.at(ticker_id).at(Common::sideToIndex(side));
    moveOrder(order, ticker_id, price, side, order_qty, offset);
}

auto OrderManager::moveOrder(OMOrder& order, Common::TickerId ticker_id,
                                                          Common::Price price, Common::Side side,
                                                          Common::Qty qty, Common::OrderOffset offset)
        -> void {
    switch (order.order_state_) {
        case OMOrderState::LIVE:
            if (order.price_ != price || order.qty_ != qty || order.offset_ != offset) {
                cancelOrder(order);
            }
            break;
        case OMOrderState::INVALID:
        case OMOrderState::DEAD:
            if (price != Common::Price_INVALID && qty > 0) {
                newOrder(order, ticker_id, price, side, qty, offset);
            }
            break;
        case OMOrderState::PENDING_NEW:
        case OMOrderState::PENDING_CANCEL:
            break;
    }
}

auto OrderManager::newOrder(OMOrder& order, Common::TickerId ticker_id,
                                                        Common::Price price, Common::Side side,
                                                        Common::Qty qty, Common::OrderOffset offset)
        -> void {
    if (trade_engine_ == nullptr || risk_manager_ == nullptr ||
            risk_manager_->checkPreTradeRisk(ticker_id, side, offset, qty) !=
                    RiskCheckResult::ALLOWED) {
        return;
    }

    const auto order_id = next_order_id_;
    trade_engine_->sendOrderRequest(Exchange::ClientRequestType::NEW, client_id_,
                                    ticker_id, order_id, side, price, qty,
                                    Common::OrderType::LIMIT, offset);

    order.ticker_id_ = ticker_id;
    order.order_id_ = order_id;
    order.side_ = side;
    order.price_ = price;
    order.qty_ = qty;
    order.order_type_ = Common::OrderType::LIMIT;
    order.offset_ = offset;
    order.order_state_ = OMOrderState::PENDING_NEW;
    ++next_order_id_;
}

auto OrderManager::cancelOrder(OMOrder& order) -> void {
    if (trade_engine_ == nullptr || order.order_state_ != OMOrderState::LIVE) {
        return;
    }

    trade_engine_->sendOrderRequest(Exchange::ClientRequestType::CANCEL, client_id_,
                                    order.ticker_id_, order.order_id_, order.side_,
                                    order.price_, order.qty_, order.order_type_,
                                    order.offset_);
    order.order_state_ = OMOrderState::PENDING_CANCEL;
}

}  // namespace Trading
