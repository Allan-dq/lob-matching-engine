#pragma once

#include "lob/levels.hpp"
#include "lob/types.hpp"

#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace lob {

// Outcome of add_limit, add_market and modify.
struct Result {
    bool accepted = false;  // false: request rejected, book unchanged
    Quantity filled = 0;    // quantity executed immediately
    Quantity resting = 0;   // quantity left on the book under this order id
    // Executions in match order. The span points into a buffer owned by the
    // book and is valid until the next non-const call on the same book.
    std::span<const Trade> trades;
};

// What the book knows about one resting order.
struct OrderView {
    Side side;
    Price price;
    Quantity quantity;    // open quantity
    bool front_of_queue;  // true if it is the oldest order at its price
};

// Single-instrument limit order book with price-time priority.
//
// Levels is the container for the price levels of each side: MapLevels or
// ArrayLevels (see levels.hpp). Use the aliases OrderBook and ArrayOrderBook.
//
// Not thread-safe: one book is meant to be driven by one thread.
template <template <class> class Levels>
class BasicOrderBook {
  public:
    // expected_orders pre-allocates storage for that many resting orders.
    explicit BasicOrderBook(std::size_t expected_orders = 0);

    // Matches against the opposite side while the price crosses. What is left
    // then rests on the book (GoodTillCancel) or is dropped
    // (ImmediateOrCancel). A FillOrKill order trades only if all of it can
    // trade on arrival; if not, it is accepted and does nothing.
    // Rejected if quantity is zero, if id is already on the book, or if the
    // order could rest at a price the level container cannot hold.
    Result add_limit(OrderId id, Side side, Price price, Quantity quantity,
                     TimeInForce time_in_force = TimeInForce::GoodTillCancel);

    // Matches against the opposite side at any price. The unfilled remainder
    // is dropped, never rested. Rejected if quantity is zero or id is on the book.
    Result add_market(OrderId id, Side side, Quantity quantity);

    // Removes a resting order. Returns false if id is not on the book.
    bool cancel(OrderId id);

    // Takes `quantity` off a resting order, which keeps its place in the
    // queue, and removes the order when nothing is left. Returns false, and
    // changes nothing, if id is not on the book or quantity is zero or more
    // than the order's open quantity.
    bool reduce(OrderId id, Quantity quantity);

    // Rests an order without matching it. This is for rebuilding a book from
    // a market-data feed, where the exchange has already done the matching;
    // unlike every other request it can leave the book crossed. Returns
    // false under the conditions that make add_limit reject an order.
    bool insert(OrderId id, Side side, Price price, Quantity quantity);

    // Sets the price and open quantity of a resting order.
    // Same price and a smaller or equal quantity: the order keeps its place in
    // the queue. Anything else is a cancel followed by add_limit, so the order
    // goes to the back of the queue and may trade if the new price crosses.
    // Rejected if id is not on the book, if new_quantity is zero, or if the
    // level container cannot hold new_price.
    Result modify(OrderId id, Price new_price, Quantity new_quantity);

    std::optional<Price> best_bid() const;
    std::optional<Price> best_ask() const;
    Quantity depth(Side side, Price price) const;  // total resting quantity at a price
    Quantity open_quantity(OrderId id) const;      // 0 if id is not on the book
    std::optional<OrderView> find(OrderId id) const;
    std::size_t level_count(Side side) const;
    std::size_t order_count() const { return index_.size(); }
    bool empty() const { return index_.empty(); }

  private:
    // Orders live in one vector and refer to each other by position (slot),
    // so the queue at each price is a doubly linked list without per-order
    // heap allocation.
    struct Order {
        OrderId id = 0;
        Price price = 0;
        Quantity quantity = 0;
        Side side = Side::Buy;
        Slot prev = npos;  // towards the front of the queue
        Slot next = npos;  // towards the back of the queue
    };

    using Bids = Levels<std::greater<>>;  // a higher bid has priority
    using Asks = Levels<std::less<>>;     // a lower ask has priority

    template <class Opposite, class Own, class Crosses>
    Result add(Opposite& opposite, Own& own, OrderId id, Side side, Price price,
               Quantity quantity, TimeInForce time_in_force, Crosses crosses);

    template <class Side_, class Crosses>
    bool can_fill(const Side_& levels, Quantity quantity, Crosses crosses) const;

    template <class Side_, class Crosses>
    Quantity match(Side_& levels, OrderId taker_id, Quantity quantity, Crosses crosses);

    template <class Side_>
    void rest(Side_& levels, OrderId id, Side side, Price price, Quantity quantity);

    template <class Side_>
    void remove(Side_& levels, Slot slot);

    Slot allocate();
    void release(Slot slot);

    Bids bids_;
    Asks asks_;
    std::vector<Order> orders_;
    std::vector<Slot> free_slots_;
    std::unordered_map<OrderId, Slot> index_;
    std::vector<Trade> trades_;
};

// Both are compiled in the library (src/order_book.cpp).
extern template class BasicOrderBook<MapLevels>;
extern template class BasicOrderBook<ArrayLevels>;

using OrderBook = BasicOrderBook<MapLevels>;         // levels in a std::map
using ArrayOrderBook = BasicOrderBook<ArrayLevels>;  // levels in a tick-indexed array

}  // namespace lob
