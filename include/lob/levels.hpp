#pragma once

#include "lob/types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <vector>

namespace lob {

// Position of an order in the book's order storage.
using Slot = std::uint32_t;
inline constexpr Slot npos = std::numeric_limits<Slot>::max();

// The queue of resting orders at one price.
struct Level {
    Quantity total = 0;
    Slot head = npos;  // oldest order, matched first
    Slot tail = npos;  // newest order
};

// The two containers below hold the price levels of one side of the book and
// have the same interface, so the book can be built on either.
//
// Better(a, b) is true when price a has priority over price b:
// std::greater<> for bids, std::less<> for asks.
//
//   empty(), size()       number of levels
//   can_hold(price)       whether a level at this price can be stored
//   best_price(), best()  the level with priority; the side must not be empty
//   find(price)           the level at a price, or nullptr
//   get_or_create(price)  the level at a price; the caller must add an order
//                         to a newly created level before any other call
//   erase(price)          removes a level that has no orders left
//   erase_best()          same, for the best level
//   scan(visit)           calls visit(price, level) from the best price
//                         outwards until it returns false

// Levels in a balanced tree: O(log L) to find or create a level, any price.
template <class Better>
class MapLevels {
  public:
    bool empty() const { return levels_.empty(); }
    std::size_t size() const { return levels_.size(); }
    bool can_hold(Price) const { return true; }

    Price best_price() const { return levels_.begin()->first; }
    Level& best() { return levels_.begin()->second; }

    Level* find(Price price) {
        const auto it = levels_.find(price);
        return it == levels_.end() ? nullptr : &it->second;
    }
    const Level* find(Price price) const {
        const auto it = levels_.find(price);
        return it == levels_.end() ? nullptr : &it->second;
    }

    Level& get_or_create(Price price) { return levels_[price]; }
    void erase(Price price) { levels_.erase(price); }
    void erase_best() { levels_.erase(levels_.begin()); }

    template <class Visit>
    void scan(Visit visit) const {
        for (const auto& [price, level] : levels_)
            if (!visit(price, level))
                return;
    }

  private:
    std::map<Price, Level, Better> levels_;
};

// Levels in one contiguous array indexed by price tick: O(1) to find or
// create a level, and neighbouring prices share cache lines.
//
// The array covers every tick between the lowest and the highest price seen
// so far, so memory grows with the price range, not with the number of
// levels, and the range is capped at max_span ticks. When the best level
// empties, the next one is found by walking the array.
template <class Better>
class ArrayLevels {
  public:
    static constexpr std::size_t initial_span = 1024;
    static constexpr std::size_t max_span = std::size_t{1} << 22;  // 64 MB of levels

    bool empty() const { return count_ == 0; }
    std::size_t size() const { return count_; }

    bool can_hold(Price price) const {
        if (levels_.empty())
            return true;
        const Price low = std::min(price, base_);
        const Price high = std::max(price, last());
        return distance(low, high) < max_span;
    }

    Price best_price() const { return price_at(best_); }
    Level& best() { return levels_[best_]; }

    Level* find(Price price) {
        if (!covers(price))
            return nullptr;
        Level& level = levels_[index_of(price)];
        return level.head == npos ? nullptr : &level;
    }
    const Level* find(Price price) const {
        if (!covers(price))
            return nullptr;
        const Level& level = levels_[index_of(price)];
        return level.head == npos ? nullptr : &level;
    }

    Level& get_or_create(Price price) {
        if (!covers(price))
            grow(price);
        const std::size_t index = index_of(price);
        Level& level = levels_[index];
        if (level.head == npos) {  // no orders here yet: a new level
            if (count_ == 0 || Better()(price, best_price()))
                best_ = index;
            ++count_;
        }
        return level;
    }

    void erase(Price price) {
        --count_;
        if (index_of(price) != best_ || count_ == 0)
            return;
        // Another level exists and it is on the worse side of the old best.
        do {
            best_ = higher_is_better() ? best_ - 1 : best_ + 1;
        } while (levels_[best_].head == npos);
    }
    void erase_best() { erase(best_price()); }

    template <class Visit>
    void scan(Visit visit) const {
        std::size_t index = best_;
        for (std::size_t seen = 0; seen < count_;) {
            const Level& level = levels_[index];
            if (level.head != npos) {
                if (!visit(price_at(index), level))
                    return;
                ++seen;
            }
            index = higher_is_better() ? index - 1 : index + 1;
        }
    }

  private:
    static bool higher_is_better() { return Better()(Price{1}, Price{0}); }

    // high - low for high >= low, without signed overflow.
    static std::uint64_t distance(Price low, Price high) {
        return static_cast<std::uint64_t>(high) - static_cast<std::uint64_t>(low);
    }

    Price last() const { return price_at(levels_.size() - 1); }
    Price price_at(std::size_t index) const { return base_ + static_cast<Price>(index); }
    std::size_t index_of(Price price) const {
        return static_cast<std::size_t>(distance(base_, price));
    }
    bool covers(Price price) const {
        return !levels_.empty() && price >= base_ && price <= last();
    }

    // Extends the array to cover `price`, with spare room on the side that
    // grew so that a trending price does not grow the array on every tick.
    void grow(Price price) {
        constexpr Price lowest = std::numeric_limits<Price>::min();
        constexpr Price highest = std::numeric_limits<Price>::max();
        const auto down = [](Price from, std::uint64_t by) {
            return distance(lowest, from) < by ? lowest : from - static_cast<Price>(by);
        };
        const auto up = [](Price from, std::uint64_t by) {
            return distance(from, highest) < by ? highest : from + static_cast<Price>(by);
        };

        if (levels_.empty()) {
            base_ = down(price, initial_span / 2);
            levels_.resize(static_cast<std::size_t>(distance(base_, up(base_, initial_span - 1))) + 1);
            return;
        }

        Price low = std::min(price, base_);
        Price high = std::max(price, last());
        const std::uint64_t spare =
            std::min<std::uint64_t>(distance(low, high) + 1, max_span - 1 - distance(low, high));
        if (price < base_)
            low = down(low, spare);
        else
            high = up(high, spare);

        std::vector<Level> bigger(static_cast<std::size_t>(distance(low, high)) + 1);
        const std::size_t shift = static_cast<std::size_t>(distance(low, base_));
        std::copy(levels_.begin(), levels_.end(),
                  bigger.begin() + static_cast<std::ptrdiff_t>(shift));
        levels_.swap(bigger);
        base_ = low;
        best_ += shift;
    }

    std::vector<Level> levels_;
    Price base_ = 0;         // price of levels_[0]
    std::size_t best_ = 0;   // index of the best level; meaningful if count_ > 0
    std::size_t count_ = 0;  // levels that have orders
};

}  // namespace lob
