#pragma once

// Rebuilds one order book per stock from ITCH messages and counts what does
// not fit the book's rules.
//
// The feed is the exchange's output: matching has already happened, and the
// messages say what became of each visible order. So new orders are inserted
// without matching, and executions, cancels, deletes and replaces are applied
// to the orders they name. What this checks is the book-keeping (every
// message must name an order the book has, with enough quantity) and how
// often the exchange's executions follow price priority and time priority
// among the visible orders.

#include "lob/itch.hpp"
#include "lob/order_book.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lob::itch {

struct ReplayStats {
    std::uint64_t adds = 0, executions = 0, cancels = 0, deletes = 0, replaces = 0;
    std::uint64_t other = 0;      // messages that do not change the visible book
    std::uint64_t malformed = 0;  // known type, too short

    // Messages the book could not apply.
    std::uint64_t rejected_adds = 0;   // duplicate reference, zero shares or price out of range
    std::uint64_t unknown_orders = 0;  // names an order the book does not have
    std::uint64_t excess_quantity = 0; // takes more shares than the order has left

    // Observations about the feed, not errors.
    std::uint64_t adds_at_crossing_price = 0;  // new order at or through the other side's best
    std::uint64_t executions_at_best = 0;      // the executed order was at its side's best price
    std::uint64_t executions_at_front = 0;     // ...and was the oldest order at that price

    std::uint64_t resting = 0;      // orders on all books now
    std::uint64_t max_resting = 0;  // the most there ever were
    std::uint64_t executed_shares = 0;
};

template <class Book>
class Replayer {
  public:
    Replayer() : books_(std::size_t{1} << 16), symbols_(std::size_t{1} << 16) {}

    const ReplayStats& stats() const { return stats_; }
    const Book& book(Locate locate) const { return books_[locate]; }
    const Symbol& symbol(Locate locate) const { return symbols_[locate]; }
    std::size_t book_count() const { return books_.size(); }

    void add(const AddOrder& m) {
        ++stats_.adds;
        symbols_[m.locate] = m.stock;
        insert(m.locate, m.reference, m.side, m.price, m.shares);
    }

    void executed(const Executed& m) {
        ++stats_.executions;
        Book& book = books_[m.locate];
        const auto order = book.find(m.reference);
        if (!order) {
            ++stats_.unknown_orders;
            return;
        }
        const auto best = order->side == Side::Buy ? book.best_bid() : book.best_ask();
        if (best && *best == order->price) {
            ++stats_.executions_at_best;
            stats_.executions_at_front += order->front_of_queue;
        }
        if (take(book, m.reference, m.shares, order->quantity))
            stats_.executed_shares += m.shares;
    }

    void cancelled(const Cancelled& m) {
        ++stats_.cancels;
        Book& book = books_[m.locate];
        const auto order = book.find(m.reference);
        if (!order) {
            ++stats_.unknown_orders;
            return;
        }
        take(book, m.reference, m.shares, order->quantity);
    }

    void deleted(const Deleted& m) {
        ++stats_.deletes;
        if (books_[m.locate].cancel(m.reference))
            --stats_.resting;
        else
            ++stats_.unknown_orders;
    }

    void replaced(const Replaced& m) {
        ++stats_.replaces;
        Book& book = books_[m.locate];
        const auto original = book.find(m.original);
        if (!original) {
            ++stats_.unknown_orders;
            return;
        }
        book.cancel(m.original);
        --stats_.resting;
        insert(m.locate, m.reference, original->side, m.price, m.shares);
    }

    void directory(const Directory& m) {
        ++stats_.other;
        symbols_[m.locate] = m.stock;
    }
    void other(char) { ++stats_.other; }
    void malformed(char) { ++stats_.malformed; }

  private:
    void insert(Locate locate, OrderId reference, Side side, Price price, Quantity shares) {
        Book& book = books_[locate];
        const auto opposite = side == Side::Buy ? book.best_ask() : book.best_bid();
        if (opposite && (side == Side::Buy ? price >= *opposite : price <= *opposite))
            ++stats_.adds_at_crossing_price;

        if (!book.insert(reference, side, price, shares)) {
            ++stats_.rejected_adds;
            return;
        }
        if (++stats_.resting > stats_.max_resting)
            stats_.max_resting = stats_.resting;
    }

    // Takes shares off an order that has `open` shares left.
    bool take(Book& book, OrderId reference, Quantity shares, Quantity open) {
        if (shares > open) {
            ++stats_.excess_quantity;
            return false;
        }
        if (!book.reduce(reference, shares))
            return false;  // zero shares
        if (shares == open)
            --stats_.resting;
        return true;
    }

    std::vector<Book> books_;  // indexed by stock locate
    std::vector<Symbol> symbols_;
    ReplayStats stats_;
};

}  // namespace lob::itch
