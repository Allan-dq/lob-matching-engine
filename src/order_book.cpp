#include "lob/order_book.hpp"

#include <algorithm>

namespace lob {

template <template <class> class Levels>
BasicOrderBook<Levels>::BasicOrderBook(std::size_t expected_orders) {
    orders_.reserve(expected_orders);
    index_.reserve(expected_orders);
}

template <template <class> class Levels>
Result BasicOrderBook<Levels>::add_limit(OrderId id, Side side, Price price, Quantity quantity,
                                         TimeInForce time_in_force) {
    trades_.clear();
    if (quantity == 0 || index_.contains(id))
        return {};

    if (side == Side::Buy)
        return add(asks_, bids_, id, side, price, quantity, time_in_force,
                   [price](Price ask) { return ask <= price; });
    return add(bids_, asks_, id, side, price, quantity, time_in_force,
               [price](Price bid) { return bid >= price; });
}

template <template <class> class Levels>
Result BasicOrderBook<Levels>::add_market(OrderId id, Side side, Quantity quantity) {
    trades_.clear();
    if (quantity == 0 || index_.contains(id))
        return {};

    const auto any_price = [](Price) { return true; };
    const Quantity remaining = side == Side::Buy ? match(asks_, id, quantity, any_price)
                                                 : match(bids_, id, quantity, any_price);
    return {true, quantity - remaining, 0, trades_};
}

template <template <class> class Levels>
bool BasicOrderBook<Levels>::cancel(OrderId id) {
    const auto it = index_.find(id);
    if (it == index_.end())
        return false;

    const Slot slot = it->second;
    if (orders_[slot].side == Side::Buy)
        remove(bids_, slot);
    else
        remove(asks_, slot);
    return true;
}

template <template <class> class Levels>
bool BasicOrderBook<Levels>::reduce(OrderId id, Quantity quantity) {
    const auto it = index_.find(id);
    if (it == index_.end() || quantity == 0)
        return false;

    Order& order = orders_[it->second];
    if (quantity > order.quantity)
        return false;
    if (quantity == order.quantity)
        return cancel(id);

    Level& level = order.side == Side::Buy ? *bids_.find(order.price)
                                           : *asks_.find(order.price);
    level.total -= quantity;
    order.quantity -= quantity;
    return true;
}

template <template <class> class Levels>
bool BasicOrderBook<Levels>::insert(OrderId id, Side side, Price price, Quantity quantity) {
    if (quantity == 0 || index_.contains(id))
        return false;

    if (side == Side::Buy) {
        if (!bids_.can_hold(price))
            return false;
        rest(bids_, id, side, price, quantity);
    } else {
        if (!asks_.can_hold(price))
            return false;
        rest(asks_, id, side, price, quantity);
    }
    return true;
}

template <template <class> class Levels>
Result BasicOrderBook<Levels>::modify(OrderId id, Price new_price, Quantity new_quantity) {
    trades_.clear();
    const auto it = index_.find(id);
    if (it == index_.end() || new_quantity == 0)
        return {};

    Order& order = orders_[it->second];
    if (new_price == order.price && new_quantity <= order.quantity) {
        Level& level = order.side == Side::Buy ? *bids_.find(order.price)
                                               : *asks_.find(order.price);
        level.total -= order.quantity - new_quantity;
        order.quantity = new_quantity;
        return {true, 0, new_quantity, trades_};
    }

    const Side side = order.side;  // copy before cancel() recycles the slot
    if (!(side == Side::Buy ? bids_.can_hold(new_price) : asks_.can_hold(new_price)))
        return {};
    cancel(id);
    return add_limit(id, side, new_price, new_quantity);
}

template <template <class> class Levels>
std::optional<Price> BasicOrderBook<Levels>::best_bid() const {
    if (bids_.empty())
        return std::nullopt;
    return bids_.best_price();
}

template <template <class> class Levels>
std::optional<Price> BasicOrderBook<Levels>::best_ask() const {
    if (asks_.empty())
        return std::nullopt;
    return asks_.best_price();
}

template <template <class> class Levels>
Quantity BasicOrderBook<Levels>::depth(Side side, Price price) const {
    const Level* level = side == Side::Buy ? bids_.find(price) : asks_.find(price);
    return level == nullptr ? 0 : level->total;
}

template <template <class> class Levels>
Quantity BasicOrderBook<Levels>::open_quantity(OrderId id) const {
    const auto it = index_.find(id);
    return it == index_.end() ? 0 : orders_[it->second].quantity;
}

template <template <class> class Levels>
std::optional<OrderView> BasicOrderBook<Levels>::find(OrderId id) const {
    const auto it = index_.find(id);
    if (it == index_.end())
        return std::nullopt;
    const Order& order = orders_[it->second];
    return OrderView{order.side, order.price, order.quantity, order.prev == npos};
}

template <template <class> class Levels>
std::size_t BasicOrderBook<Levels>::level_count(Side side) const {
    return side == Side::Buy ? bids_.size() : asks_.size();
}

// The part of add_limit that is the same for both sides: `opposite` is the
// side the order trades against, `own` the side it would rest on.
template <template <class> class Levels>
template <class Opposite, class Own, class Crosses>
Result BasicOrderBook<Levels>::add(Opposite& opposite, Own& own, OrderId id, Side side,
                                   Price price, Quantity quantity, TimeInForce time_in_force,
                                   Crosses crosses) {
    const bool may_rest = time_in_force == TimeInForce::GoodTillCancel;
    if (may_rest && !own.can_hold(price))
        return {};
    if (time_in_force == TimeInForce::FillOrKill && !can_fill(opposite, quantity, crosses))
        return {true, 0, 0, trades_};

    const Quantity remaining = match(opposite, id, quantity, crosses);
    const Quantity resting = may_rest ? remaining : 0;
    if (resting > 0)
        rest(own, id, side, price, resting);
    return {true, quantity - remaining, resting, trades_};
}

// Whether `quantity` can trade in full against `levels` at crossing prices.
// Reads the level totals only; the book is not changed.
template <template <class> class Levels>
template <class Side_, class Crosses>
bool BasicOrderBook<Levels>::can_fill(const Side_& levels, Quantity quantity,
                                      Crosses crosses) const {
    Quantity missing = quantity;
    levels.scan([&](Price price, const Level& level) {
        if (!crosses(price))
            return false;
        missing -= std::min(missing, level.total);
        return missing > 0;
    });
    return missing == 0;
}

// Fills `quantity` against `levels`, best price first and oldest order first
// within a price, for as long as crosses(level price) holds. Returns the
// quantity that could not be filled.
template <template <class> class Levels>
template <class Side_, class Crosses>
Quantity BasicOrderBook<Levels>::match(Side_& levels, OrderId taker_id, Quantity quantity,
                                       Crosses crosses) {
    Quantity remaining = quantity;
    while (remaining > 0 && !levels.empty()) {
        if (!crosses(levels.best_price()))
            break;

        Level& level = levels.best();
        while (remaining > 0 && level.head != npos) {
            const Slot slot = level.head;
            Order& maker = orders_[slot];
            const Quantity fill = std::min(remaining, maker.quantity);
            trades_.push_back({maker.id, taker_id, maker.price, fill});
            remaining -= fill;
            maker.quantity -= fill;
            level.total -= fill;

            if (maker.quantity == 0) {
                level.head = maker.next;
                if (level.head != npos)
                    orders_[level.head].prev = npos;
                else
                    level.tail = npos;
                index_.erase(maker.id);
                release(slot);
            }
        }
        if (level.head == npos)
            levels.erase_best();
    }
    return remaining;
}

// Appends a new order to the back of the queue at `price`.
template <template <class> class Levels>
template <class Side_>
void BasicOrderBook<Levels>::rest(Side_& levels, OrderId id, Side side, Price price,
                                  Quantity quantity) {
    const Slot slot = allocate();
    Level& level = levels.get_or_create(price);
    orders_[slot] = Order{id, price, quantity, side, level.tail, npos};
    if (level.tail != npos)
        orders_[level.tail].next = slot;
    else
        level.head = slot;
    level.tail = slot;
    level.total += quantity;
    index_.emplace(id, slot);
}

// Unlinks a resting order from its queue and drops the level if it is now empty.
template <template <class> class Levels>
template <class Side_>
void BasicOrderBook<Levels>::remove(Side_& levels, Slot slot) {
    const Order& order = orders_[slot];
    Level& level = *levels.find(order.price);

    if (order.prev != npos)
        orders_[order.prev].next = order.next;
    else
        level.head = order.next;
    if (order.next != npos)
        orders_[order.next].prev = order.prev;
    else
        level.tail = order.prev;

    level.total -= order.quantity;
    if (level.head == npos)
        levels.erase(order.price);
    index_.erase(order.id);
    release(slot);
}

template <template <class> class Levels>
Slot BasicOrderBook<Levels>::allocate() {
    if (!free_slots_.empty()) {
        const Slot slot = free_slots_.back();
        free_slots_.pop_back();
        return slot;
    }
    orders_.emplace_back();
    return static_cast<Slot>(orders_.size() - 1);
}

template <template <class> class Levels>
void BasicOrderBook<Levels>::release(Slot slot) {
    free_slots_.push_back(slot);
}

template class BasicOrderBook<MapLevels>;
template class BasicOrderBook<ArrayLevels>;

}  // namespace lob
