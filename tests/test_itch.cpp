#include "lob/itch_replay.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <string_view>
#include <vector>

using namespace lob;
using namespace lob::itch;

namespace {

// Builds ITCH messages byte by byte, the way the specification lays them out.
class Feed {
  public:
    void add(Locate locate, OrderId reference, char side, std::uint32_t shares,
             std::string_view stock, std::uint32_t price, bool with_mpid = false) {
        begin(with_mpid ? 'F' : 'A', locate);
        put(reference, 8);
        bytes_.push_back(static_cast<unsigned char>(side));
        put(shares, 4);
        symbol(stock);
        put(price, 4);
        if (with_mpid)
            put(0x4142'4344, 4);  // attribution
        end();
    }
    void executed(Locate locate, OrderId reference, std::uint32_t shares, bool with_price = false) {
        begin(with_price ? 'C' : 'E', locate);
        put(reference, 8);
        put(shares, 4);
        put(777, 8);  // match number
        if (with_price) {
            bytes_.push_back('Y');
            put(123'4500, 4);
        }
        end();
    }
    void cancelled(Locate locate, OrderId reference, std::uint32_t shares) {
        begin('X', locate);
        put(reference, 8);
        put(shares, 4);
        end();
    }
    void deleted(Locate locate, OrderId reference) {
        begin('D', locate);
        put(reference, 8);
        end();
    }
    void replaced(Locate locate, OrderId original, OrderId reference, std::uint32_t shares,
                  std::uint32_t price) {
        begin('U', locate);
        put(original, 8);
        put(reference, 8);
        put(shares, 4);
        put(price, 4);
        end();
    }
    void directory(Locate locate, std::string_view stock) {
        begin('R', locate);
        symbol(stock);
        for (int i = 0; i < 20; ++i)  // the rest of the 39-byte message
            bytes_.push_back(' ');
        end();
    }
    void system_event() {
        begin('S', 0);
        bytes_.push_back('O');
        end();
    }
    void raw(std::vector<unsigned char> message) {
        put(message.size(), 2);
        bytes_.insert(bytes_.end(), message.begin(), message.end());
    }
    void cut_last_bytes(std::size_t count) { bytes_.resize(bytes_.size() - count); }

    // Runs the bytes through read_all, from a real stream.
    template <class Handler>
    std::uint64_t read_into(Handler& handler, bool& truncated) const {
        std::FILE* file = std::tmpfile();
        std::fwrite(bytes_.data(), 1, bytes_.size(), file);
        std::rewind(file);
        const std::uint64_t messages = read_all(file, handler, truncated);
        std::fclose(file);
        return messages;
    }

  private:
    void begin(char type, Locate locate) {
        start_ = bytes_.size();
        put(0, 2);  // length, filled in by end()
        bytes_.push_back(static_cast<unsigned char>(type));
        put(locate, 2);
        put(0, 2);                       // tracking number
        put(34'200'000'000'000ULL, 6);   // 09:30:00 in nanoseconds
    }
    void end() {
        const std::size_t length = bytes_.size() - start_ - 2;
        bytes_[start_] = static_cast<unsigned char>(length >> 8);
        bytes_[start_ + 1] = static_cast<unsigned char>(length);
    }
    void put(std::uint64_t value, int count) {
        for (int i = count - 1; i >= 0; --i)
            bytes_.push_back(static_cast<unsigned char>(value >> (8 * i)));
    }
    void symbol(std::string_view stock) {
        for (std::size_t i = 0; i < 8; ++i)
            bytes_.push_back(static_cast<unsigned char>(i < stock.size() ? stock[i] : ' '));
    }

    std::vector<unsigned char> bytes_;
    std::size_t start_ = 0;
};

template <class Book>
class ItchReplayTest : public ::testing::Test {};

using Books = ::testing::Types<OrderBook, ArrayOrderBook>;
TYPED_TEST_SUITE(ItchReplayTest, Books);

}  // namespace

TEST(Itch, MessageLengthsMatchTheSpecification) {
    // The lengths the decoder insists on, from the ITCH 5.0 specification.
    struct Lengths {
        std::vector<std::size_t> seen;
        void add(const AddOrder&) {}
        void executed(const Executed&) {}
        void cancelled(const Cancelled&) {}
        void deleted(const Deleted&) {}
        void replaced(const Replaced&) {}
        void directory(const Directory&) {}
        void other(char) {}
        void malformed(char) { ADD_FAILURE() << "a well-formed message was called malformed"; }
    } handler;
    Feed feed;
    feed.add(1, 1, 'B', 100, "TEST", 10'0000);
    feed.add(1, 2, 'S', 100, "TEST", 10'0100, true);
    feed.executed(1, 1, 10);
    feed.executed(1, 1, 10, true);
    feed.cancelled(1, 1, 10);
    feed.replaced(1, 1, 3, 50, 10'0000);
    feed.deleted(1, 3);
    feed.directory(1, "TEST");
    bool truncated = false;
    EXPECT_EQ(feed.read_into(handler, truncated), 8u);
    EXPECT_FALSE(truncated);
}

TEST(Itch, DecodesEveryFieldOfAnAddOrder) {
    struct Capture {
        std::vector<AddOrder> adds;
        void add(const AddOrder& m) { adds.push_back(m); }
        void executed(const Executed&) {}
        void cancelled(const Cancelled&) {}
        void deleted(const Deleted&) {}
        void replaced(const Replaced&) {}
        void directory(const Directory&) {}
        void other(char) {}
        void malformed(char) {}
    } capture;
    Feed feed;
    feed.add(4242, 0x0102030405060708ULL, 'S', 0x01020304, "AAPL", 0x0A0B0C0D);
    bool truncated = false;
    feed.read_into(capture, truncated);

    ASSERT_EQ(capture.adds.size(), 1u);
    const AddOrder& m = capture.adds[0];
    EXPECT_EQ(m.locate, 4242);
    EXPECT_EQ(m.timestamp, 34'200'000'000'000ULL);
    EXPECT_EQ(m.reference, 0x0102030405060708ULL);
    EXPECT_EQ(m.side, Side::Sell);
    EXPECT_EQ(m.shares, 0x01020304u);
    EXPECT_EQ(std::string_view(m.stock.data(), m.stock.size()), "AAPL    ");
    EXPECT_EQ(m.price, 0x0A0B0C0D);
}

TEST(Itch, ReportsShortAndTruncatedMessages) {
    Replayer<OrderBook> replayer;
    Feed feed;
    feed.add(1, 1, 'B', 100, "TEST", 10'0000);
    feed.raw({'A', 0, 1, 0, 0});  // an add order that is far too short
    feed.add(1, 2, 'B', 100, "TEST", 10'0000);
    feed.cut_last_bytes(5);       // the file ends inside the last message

    bool truncated = false;
    EXPECT_EQ(feed.read_into(replayer, truncated), 2u);
    EXPECT_TRUE(truncated);
    EXPECT_EQ(replayer.stats().malformed, 1u);
    EXPECT_EQ(replayer.stats().adds, 1u);
}

TYPED_TEST(ItchReplayTest, RebuildsTheBookFromTheFeed) {
    Replayer<TypeParam> replayer;
    Feed feed;
    feed.system_event();
    feed.directory(7, "TEST");
    feed.add(7, 1, 'B', 100, "TEST", 10'0000);
    feed.add(7, 2, 'B', 200, "TEST", 10'0000);
    feed.add(7, 3, 'B', 300, "TEST", 9'9900);
    feed.add(7, 4, 'S', 400, "TEST", 10'0200, true);
    feed.add(9, 5, 'S', 500, "OTHER", 10'0000);  // another stock, its own book

    feed.executed(7, 1, 40);         // best bid, first in the queue
    feed.cancelled(7, 2, 50);
    feed.executed(7, 2, 150, true);  // best bid, but order 1 is ahead of it
    feed.executed(7, 1, 60);         // the rest of order 1
    feed.replaced(7, 3, 6, 250, 10'0100);
    feed.deleted(7, 4);

    bool truncated = false;
    EXPECT_EQ(feed.read_into(replayer, truncated), 13u);

    const TypeParam& book = replayer.book(7);
    EXPECT_EQ(book.order_count(), 1u);
    EXPECT_EQ(book.best_bid(), 10'0100);
    EXPECT_EQ(book.open_quantity(6), 250u);
    EXPECT_FALSE(book.best_ask().has_value());
    EXPECT_EQ(replayer.book(9).best_ask(), 10'0000);
    EXPECT_EQ(std::string_view(replayer.symbol(9).data(), 8), "OTHER   ");

    const ReplayStats& s = replayer.stats();
    EXPECT_EQ(s.adds, 5u);
    EXPECT_EQ(s.executions, 3u);
    EXPECT_EQ(s.cancels, 1u);
    EXPECT_EQ(s.replaces, 1u);
    EXPECT_EQ(s.deletes, 1u);
    EXPECT_EQ(s.other, 2u);
    EXPECT_EQ(s.executed_shares, 250u);
    EXPECT_EQ(s.executions_at_best, 3u);
    EXPECT_EQ(s.executions_at_front, 2u);
    EXPECT_EQ(s.resting, 2u);
    EXPECT_EQ(s.max_resting, 5u);
    EXPECT_EQ(s.rejected_adds + s.unknown_orders + s.excess_quantity + s.malformed, 0u);
}

TYPED_TEST(ItchReplayTest, CountsWhatItCannotApply) {
    Replayer<TypeParam> replayer;
    Feed feed;
    feed.add(7, 1, 'B', 100, "TEST", 10'0000);
    feed.add(7, 1, 'B', 100, "TEST", 10'0000);  // the same reference again
    feed.executed(7, 99, 10);                   // no such order
    feed.cancelled(7, 99, 10);
    feed.deleted(7, 99);
    feed.replaced(7, 99, 100, 10, 10'0000);
    feed.executed(7, 1, 101);                   // more than the order has
    feed.executed(8, 1, 10);                    // right reference, wrong stock

    bool truncated = false;
    feed.read_into(replayer, truncated);
    const ReplayStats& s = replayer.stats();
    EXPECT_EQ(s.rejected_adds, 1u);
    EXPECT_EQ(s.unknown_orders, 5u);
    EXPECT_EQ(s.excess_quantity, 1u);
    EXPECT_EQ(s.executed_shares, 0u);
    EXPECT_EQ(s.resting, 1u);
    EXPECT_EQ(replayer.book(7).open_quantity(1), 100u);
}

TYPED_TEST(ItchReplayTest, InsertsOrdersAtCrossingPricesWithoutMatching) {
    Replayer<TypeParam> replayer;
    Feed feed;
    feed.add(7, 1, 'S', 100, "TEST", 10'0000);
    feed.add(7, 2, 'B', 100, "TEST", 10'0100);  // through the ask: stays, as in the feed

    bool truncated = false;
    feed.read_into(replayer, truncated);
    EXPECT_EQ(replayer.stats().adds_at_crossing_price, 1u);
    EXPECT_EQ(replayer.book(7).order_count(), 2u);
    EXPECT_EQ(replayer.book(7).best_bid(), 10'0100);
    EXPECT_EQ(replayer.book(7).best_ask(), 10'0000);
}
