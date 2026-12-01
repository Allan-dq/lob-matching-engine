#include "lob/order_book.hpp"
#include "print_trade.hpp"

#include <gtest/gtest.h>

#include <functional>
#include <limits>
#include <vector>

using namespace lob;

namespace {

// Copies the trades out of a Result, because the span is only valid until the
// next call on the book.
std::vector<Trade> trades_of(const Result& result) {
    return {result.trades.begin(), result.trades.end()};
}

// Every rule is tested on both level containers.
template <class Book>
class OrderBookTest : public ::testing::Test {};

using Books = ::testing::Types<OrderBook, ArrayOrderBook>;
TYPED_TEST_SUITE(OrderBookTest, Books);

}  // namespace

TYPED_TEST(OrderBookTest, StartsEmpty) {
    TypeParam book;
    EXPECT_TRUE(book.empty());
    EXPECT_EQ(book.order_count(), 0u);
    EXPECT_FALSE(book.best_bid().has_value());
    EXPECT_FALSE(book.best_ask().has_value());
    EXPECT_EQ(book.depth(Side::Buy, 100), 0u);
}

TYPED_TEST(OrderBookTest, RestingOrdersSetBestPricesAndDepth) {
    TypeParam book;
    const Result r = book.add_limit(1, Side::Buy, 99, 10);
    EXPECT_TRUE(r.accepted);
    EXPECT_EQ(r.filled, 0u);
    EXPECT_EQ(r.resting, 10u);
    EXPECT_TRUE(r.trades.empty());

    book.add_limit(2, Side::Buy, 98, 5);
    book.add_limit(3, Side::Buy, 99, 7);
    book.add_limit(4, Side::Sell, 101, 4);
    book.add_limit(5, Side::Sell, 103, 6);

    EXPECT_EQ(book.best_bid(), 99);
    EXPECT_EQ(book.best_ask(), 101);
    EXPECT_EQ(book.depth(Side::Buy, 99), 17u);
    EXPECT_EQ(book.depth(Side::Buy, 98), 5u);
    EXPECT_EQ(book.depth(Side::Sell, 101), 4u);
    EXPECT_EQ(book.depth(Side::Sell, 99), 0u);  // depth is per side
    EXPECT_EQ(book.level_count(Side::Buy), 2u);
    EXPECT_EQ(book.level_count(Side::Sell), 2u);
    EXPECT_EQ(book.order_count(), 5u);
    EXPECT_EQ(book.open_quantity(3), 7u);
}

TYPED_TEST(OrderBookTest, IncomingOrderTradesAtRestingPrice) {
    TypeParam book;
    book.add_limit(1, Side::Sell, 100, 10);

    // The buyer is willing to pay 105 but gets the resting price of 100.
    const Result r = book.add_limit(2, Side::Buy, 105, 10);
    EXPECT_TRUE(r.accepted);
    EXPECT_EQ(r.filled, 10u);
    EXPECT_EQ(r.resting, 0u);
    EXPECT_EQ(trades_of(r), (std::vector<Trade>{{1, 2, 100, 10}}));
    EXPECT_TRUE(book.empty());
}

TYPED_TEST(OrderBookTest, RemainderOfIncomingOrderRests) {
    TypeParam book;
    book.add_limit(1, Side::Sell, 100, 4);

    const Result r = book.add_limit(2, Side::Buy, 100, 10);
    EXPECT_EQ(r.filled, 4u);
    EXPECT_EQ(r.resting, 6u);
    EXPECT_EQ(trades_of(r), (std::vector<Trade>{{1, 2, 100, 4}}));
    EXPECT_EQ(book.best_bid(), 100);
    EXPECT_EQ(book.depth(Side::Buy, 100), 6u);
    EXPECT_FALSE(book.best_ask().has_value());
}

TYPED_TEST(OrderBookTest, RemainderOfRestingOrderStaysAtFrontOfQueue) {
    TypeParam book;
    book.add_limit(1, Side::Sell, 100, 10);
    book.add_limit(2, Side::Sell, 100, 10);

    book.add_limit(3, Side::Buy, 100, 4);
    EXPECT_EQ(book.open_quantity(1), 6u);
    EXPECT_EQ(book.depth(Side::Sell, 100), 16u);

    // Order 1 was partly filled but is still first in line.
    const Result r = book.add_limit(4, Side::Buy, 100, 8);
    EXPECT_EQ(trades_of(r), (std::vector<Trade>{{1, 4, 100, 6}, {2, 4, 100, 2}}));
}

TYPED_TEST(OrderBookTest, BetterPriceMatchesFirst) {
    TypeParam book;
    book.add_limit(1, Side::Sell, 102, 5);
    book.add_limit(2, Side::Sell, 100, 5);  // arrives later but is cheaper
    book.add_limit(3, Side::Buy, 97, 5);
    book.add_limit(4, Side::Buy, 99, 5);  // arrives later but bids higher

    EXPECT_EQ(trades_of(book.add_limit(5, Side::Buy, 102, 5)),
              (std::vector<Trade>{{2, 5, 100, 5}}));
    EXPECT_EQ(trades_of(book.add_limit(6, Side::Sell, 97, 5)),
              (std::vector<Trade>{{4, 6, 99, 5}}));
}

TYPED_TEST(OrderBookTest, SamePriceMatchesInArrivalOrder) {
    TypeParam book;
    book.add_limit(1, Side::Buy, 100, 3);
    book.add_limit(2, Side::Buy, 100, 3);
    book.add_limit(3, Side::Buy, 100, 3);

    const Result r = book.add_limit(4, Side::Sell, 100, 7);
    EXPECT_EQ(trades_of(r),
              (std::vector<Trade>{{1, 4, 100, 3}, {2, 4, 100, 3}, {3, 4, 100, 1}}));
    EXPECT_EQ(book.open_quantity(3), 2u);
}

TYPED_TEST(OrderBookTest, LimitOrderSweepsLevelsOnlyUpToItsLimit) {
    TypeParam book;
    book.add_limit(1, Side::Sell, 100, 5);
    book.add_limit(2, Side::Sell, 101, 5);
    book.add_limit(3, Side::Sell, 102, 5);

    const Result r = book.add_limit(4, Side::Buy, 101, 20);
    EXPECT_EQ(r.filled, 10u);
    EXPECT_EQ(r.resting, 10u);
    EXPECT_EQ(trades_of(r), (std::vector<Trade>{{1, 4, 100, 5}, {2, 4, 101, 5}}));
    EXPECT_EQ(book.best_bid(), 101);
    EXPECT_EQ(book.best_ask(), 102);
}

TYPED_TEST(OrderBookTest, MarketOrderSweepsAndDropsUnfilledRemainder) {
    TypeParam book;
    book.add_limit(1, Side::Buy, 100, 5);
    book.add_limit(2, Side::Buy, 98, 5);

    const Result r = book.add_market(3, Side::Sell, 12);
    EXPECT_TRUE(r.accepted);
    EXPECT_EQ(r.filled, 10u);
    EXPECT_EQ(r.resting, 0u);
    EXPECT_EQ(trades_of(r), (std::vector<Trade>{{1, 3, 100, 5}, {2, 3, 98, 5}}));
    EXPECT_TRUE(book.empty());  // the 2 unfilled lots were dropped
}

TYPED_TEST(OrderBookTest, MarketOrderOnEmptyBookTradesNothing) {
    TypeParam book;
    const Result r = book.add_market(1, Side::Buy, 5);
    EXPECT_TRUE(r.accepted);
    EXPECT_EQ(r.filled, 0u);
    EXPECT_TRUE(r.trades.empty());
    EXPECT_TRUE(book.empty());
}

TYPED_TEST(OrderBookTest, CancelRemovesOrderAndEmptyLevel) {
    TypeParam book;
    book.add_limit(1, Side::Buy, 100, 5);
    book.add_limit(2, Side::Buy, 99, 5);

    EXPECT_TRUE(book.cancel(1));
    EXPECT_EQ(book.best_bid(), 99);
    EXPECT_EQ(book.depth(Side::Buy, 100), 0u);
    EXPECT_EQ(book.level_count(Side::Buy), 1u);
    EXPECT_EQ(book.open_quantity(1), 0u);

    EXPECT_FALSE(book.cancel(1));   // already gone
    EXPECT_FALSE(book.cancel(42));  // never existed
}

TYPED_TEST(OrderBookTest, CancelInMiddleOfQueueKeepsOrderOfTheOthers) {
    TypeParam book;
    book.add_limit(1, Side::Sell, 100, 2);
    book.add_limit(2, Side::Sell, 100, 2);
    book.add_limit(3, Side::Sell, 100, 2);
    book.add_limit(4, Side::Sell, 100, 2);

    EXPECT_TRUE(book.cancel(2));
    EXPECT_TRUE(book.cancel(4));  // tail
    EXPECT_EQ(book.depth(Side::Sell, 100), 4u);

    const Result r = book.add_market(5, Side::Buy, 4);
    EXPECT_EQ(trades_of(r), (std::vector<Trade>{{1, 5, 100, 2}, {3, 5, 100, 2}}));
}

TYPED_TEST(OrderBookTest, ModifyDownKeepsQueuePosition) {
    TypeParam book;
    book.add_limit(1, Side::Buy, 100, 10);
    book.add_limit(2, Side::Buy, 100, 10);

    const Result m = book.modify(1, 100, 4);
    EXPECT_TRUE(m.accepted);
    EXPECT_EQ(m.resting, 4u);
    EXPECT_EQ(book.depth(Side::Buy, 100), 14u);

    const Result r = book.add_limit(3, Side::Sell, 100, 6);
    EXPECT_EQ(trades_of(r), (std::vector<Trade>{{1, 3, 100, 4}, {2, 3, 100, 2}}));
}

TYPED_TEST(OrderBookTest, ModifyUpMovesToBackOfQueue) {
    TypeParam book;
    book.add_limit(1, Side::Buy, 100, 5);
    book.add_limit(2, Side::Buy, 100, 5);

    EXPECT_TRUE(book.modify(1, 100, 8).accepted);
    EXPECT_EQ(book.depth(Side::Buy, 100), 13u);

    const Result r = book.add_limit(3, Side::Sell, 100, 6);
    EXPECT_EQ(trades_of(r), (std::vector<Trade>{{2, 3, 100, 5}, {1, 3, 100, 1}}));
}

TYPED_TEST(OrderBookTest, ModifyPriceCanCrossAndTrade) {
    TypeParam book;
    book.add_limit(1, Side::Sell, 101, 5);
    book.add_limit(2, Side::Buy, 99, 8);

    const Result r = book.modify(2, 101, 8);
    EXPECT_TRUE(r.accepted);
    EXPECT_EQ(r.filled, 5u);
    EXPECT_EQ(r.resting, 3u);
    EXPECT_EQ(trades_of(r), (std::vector<Trade>{{1, 2, 101, 5}}));
    EXPECT_EQ(book.best_bid(), 101);
    EXPECT_EQ(book.depth(Side::Buy, 99), 0u);
}

TYPED_TEST(OrderBookTest, RejectedRequestsLeaveTheBookUnchanged) {
    TypeParam book;
    book.add_limit(1, Side::Buy, 100, 5);

    EXPECT_FALSE(book.add_limit(1, Side::Sell, 100, 5).accepted);  // duplicate id
    EXPECT_FALSE(book.add_market(1, Side::Sell, 5).accepted);      // duplicate id
    EXPECT_FALSE(book.add_limit(2, Side::Buy, 100, 0).accepted);   // zero quantity
    EXPECT_FALSE(book.add_market(2, Side::Buy, 0).accepted);       // zero quantity
    EXPECT_FALSE(book.modify(9, 100, 5).accepted);                 // unknown id
    EXPECT_FALSE(book.modify(1, 100, 0).accepted);                 // zero quantity

    EXPECT_EQ(book.order_count(), 1u);
    EXPECT_EQ(book.open_quantity(1), 5u);
    EXPECT_EQ(book.depth(Side::Buy, 100), 5u);
}

TYPED_TEST(OrderBookTest, IdOfAFilledOrderCanBeUsedAgain) {
    TypeParam book;
    book.add_limit(1, Side::Buy, 100, 5);
    book.add_market(2, Side::Sell, 5);
    EXPECT_TRUE(book.empty());

    EXPECT_TRUE(book.add_limit(1, Side::Sell, 101, 3).accepted);
    EXPECT_EQ(book.best_ask(), 101);
}

TYPED_TEST(OrderBookTest, ImmediateOrCancelDropsTheRemainder) {
    TypeParam book;
    book.add_limit(1, Side::Sell, 100, 5);
    book.add_limit(2, Side::Sell, 102, 5);

    const Result r = book.add_limit(3, Side::Buy, 101, 8, TimeInForce::ImmediateOrCancel);
    EXPECT_TRUE(r.accepted);
    EXPECT_EQ(r.filled, 5u);
    EXPECT_EQ(r.resting, 0u);
    EXPECT_EQ(trades_of(r), (std::vector<Trade>{{1, 3, 100, 5}}));
    EXPECT_EQ(book.open_quantity(3), 0u);
    EXPECT_FALSE(book.best_bid().has_value());
    EXPECT_EQ(book.best_ask(), 102);
}

TYPED_TEST(OrderBookTest, ImmediateOrCancelThatDoesNotCrossDoesNothing) {
    TypeParam book;
    book.add_limit(1, Side::Sell, 100, 5);

    const Result r = book.add_limit(2, Side::Buy, 99, 5, TimeInForce::ImmediateOrCancel);
    EXPECT_TRUE(r.accepted);
    EXPECT_EQ(r.filled, 0u);
    EXPECT_TRUE(r.trades.empty());
    EXPECT_EQ(book.order_count(), 1u);
}

TYPED_TEST(OrderBookTest, FillOrKillTradesInFullAcrossLevels) {
    TypeParam book;
    book.add_limit(1, Side::Buy, 100, 4);
    book.add_limit(2, Side::Buy, 99, 4);
    book.add_limit(3, Side::Buy, 98, 4);

    const Result r = book.add_limit(4, Side::Sell, 99, 8, TimeInForce::FillOrKill);
    EXPECT_TRUE(r.accepted);
    EXPECT_EQ(r.filled, 8u);
    EXPECT_EQ(trades_of(r), (std::vector<Trade>{{1, 4, 100, 4}, {2, 4, 99, 4}}));
    EXPECT_EQ(book.best_bid(), 98);
}

TYPED_TEST(OrderBookTest, FillOrKillIsKilledWhenCrossingQuantityIsShort) {
    TypeParam book;
    book.add_limit(1, Side::Sell, 100, 4);
    book.add_limit(2, Side::Sell, 101, 3);
    book.add_limit(3, Side::Sell, 102, 50);  // enough quantity, but beyond the limit price

    const Result r = book.add_limit(4, Side::Buy, 101, 8, TimeInForce::FillOrKill);
    EXPECT_TRUE(r.accepted);
    EXPECT_EQ(r.filled, 0u);
    EXPECT_EQ(r.resting, 0u);
    EXPECT_TRUE(r.trades.empty());
    // The book is exactly as before.
    EXPECT_EQ(book.order_count(), 3u);
    EXPECT_EQ(book.depth(Side::Sell, 100), 4u);
    EXPECT_EQ(book.depth(Side::Sell, 101), 3u);
    EXPECT_EQ(book.open_quantity(4), 0u);

    // One more unit at a crossing price and the same order fills.
    book.add_limit(5, Side::Sell, 101, 1);
    EXPECT_EQ(book.add_limit(4, Side::Buy, 101, 8, TimeInForce::FillOrKill).filled, 8u);
}

TYPED_TEST(OrderBookTest, BestPriceIsFoundAcrossGapsBetweenLevels) {
    TypeParam book;
    book.add_limit(1, Side::Buy, 1000, 1);
    book.add_limit(2, Side::Buy, 400, 1);
    book.add_limit(3, Side::Buy, 700, 1);
    book.add_limit(4, Side::Sell, 5000, 1);
    book.add_limit(5, Side::Sell, 9000, 1);
    EXPECT_EQ(book.level_count(Side::Buy), 3u);

    book.cancel(1);
    EXPECT_EQ(book.best_bid(), 700);
    book.cancel(3);
    EXPECT_EQ(book.best_bid(), 400);
    book.cancel(4);
    EXPECT_EQ(book.best_ask(), 9000);
    book.cancel(2);
    EXPECT_FALSE(book.best_bid().has_value());
}

TYPED_TEST(OrderBookTest, ReduceKeepsQueuePositionAndRemovesAtZero) {
    TypeParam book;
    book.add_limit(1, Side::Buy, 100, 10);
    book.add_limit(2, Side::Buy, 100, 10);

    EXPECT_TRUE(book.reduce(1, 4));
    EXPECT_EQ(book.open_quantity(1), 6u);
    EXPECT_EQ(book.depth(Side::Buy, 100), 16u);
    // Order 1 is still first: a sell of 7 takes its 6, then 1 from order 2.
    const Result r = book.add_limit(3, Side::Sell, 100, 7);
    EXPECT_EQ(trades_of(r), (std::vector<Trade>{{1, 3, 100, 6}, {2, 3, 100, 1}}));

    EXPECT_FALSE(book.reduce(2, 0));
    EXPECT_FALSE(book.reduce(2, 10));  // only 9 left
    EXPECT_FALSE(book.reduce(42, 1));
    EXPECT_EQ(book.open_quantity(2), 9u);

    EXPECT_TRUE(book.reduce(2, 9));
    EXPECT_TRUE(book.empty());
    EXPECT_FALSE(book.best_bid().has_value());
}

TYPED_TEST(OrderBookTest, InsertRestsWithoutMatching) {
    TypeParam book;
    book.add_limit(1, Side::Sell, 100, 5);

    EXPECT_TRUE(book.insert(2, Side::Buy, 101, 5));  // would have traded as a limit order
    EXPECT_EQ(book.order_count(), 2u);
    EXPECT_EQ(book.best_bid(), 101);
    EXPECT_EQ(book.best_ask(), 100);

    EXPECT_FALSE(book.insert(2, Side::Buy, 99, 5));  // id in use
    EXPECT_FALSE(book.insert(3, Side::Buy, 99, 0));
    EXPECT_EQ(book.order_count(), 2u);
}

TYPED_TEST(OrderBookTest, FindDescribesARestingOrder) {
    TypeParam book;
    book.add_limit(1, Side::Sell, 105, 5);
    book.add_limit(2, Side::Sell, 105, 7);

    EXPECT_FALSE(book.find(3).has_value());
    const auto first = book.find(1);
    const auto second = book.find(2);
    ASSERT_TRUE(first && second);
    EXPECT_EQ(first->side, Side::Sell);
    EXPECT_EQ(first->price, 105);
    EXPECT_EQ(first->quantity, 5u);
    EXPECT_TRUE(first->front_of_queue);
    EXPECT_FALSE(second->front_of_queue);

    book.cancel(1);
    EXPECT_TRUE(book.find(2)->front_of_queue);
}

TEST(ArrayOrderBook, GrowsInBothDirectionsAndKeepsItsOrders) {
    ArrayOrderBook book;
    book.add_limit(1, Side::Buy, 0, 3);
    book.add_limit(2, Side::Buy, -200000, 4);  // far below the first price
    book.add_limit(3, Side::Buy, 300000, 5);   // far above it
    book.add_limit(4, Side::Sell, 1000000, 6);
    book.add_limit(5, Side::Sell, 600000, 7);

    EXPECT_EQ(book.best_bid(), 300000);
    EXPECT_EQ(book.best_ask(), 600000);
    EXPECT_EQ(book.depth(Side::Buy, 0), 3u);
    EXPECT_EQ(book.depth(Side::Buy, -200000), 4u);
    EXPECT_EQ(book.depth(Side::Buy, 300000), 5u);
    EXPECT_EQ(book.depth(Side::Buy, 12345), 0u);
    EXPECT_EQ(book.level_count(Side::Buy), 3u);

    // A sell through all three bids trades them best price first.
    const Result r = book.add_market(6, Side::Sell, 12);
    EXPECT_EQ(trades_of(r), (std::vector<Trade>{{3, 6, 300000, 5}, {1, 6, 0, 3}, {2, 6, -200000, 4}}));
    EXPECT_FALSE(book.best_bid().has_value());
}

TEST(ArrayOrderBook, RejectsRestingPricesBeyondItsRange) {
    const Price far = static_cast<Price>(ArrayLevels<std::less<>>::max_span);
    ArrayOrderBook book;
    book.add_limit(1, Side::Buy, 100, 5);
    book.add_limit(2, Side::Sell, 200, 5);

    // Too far from the bids already in the array to rest.
    EXPECT_FALSE(book.add_limit(3, Side::Buy, 100 - far, 5).accepted);
    EXPECT_FALSE(book.modify(1, 100 - far, 5).accepted);
    EXPECT_EQ(book.open_quantity(1), 5u);  // the rejected modify left the order alone
    EXPECT_EQ(book.order_count(), 2u);

    // An order that cannot rest is not limited by the range of its own side.
    const Result r = book.add_limit(4, Side::Buy, 100 + far, 5, TimeInForce::ImmediateOrCancel);
    EXPECT_TRUE(r.accepted);
    EXPECT_EQ(r.filled, 5u);

    // The same prices are fine for the map-based book.
    OrderBook unbounded;
    unbounded.add_limit(1, Side::Buy, 100, 5);
    EXPECT_TRUE(unbounded.add_limit(3, Side::Buy, 100 - far, 5).accepted);
}

TEST(ArrayOrderBook, HandlesTheExtremePrices) {
    ArrayOrderBook book;
    EXPECT_TRUE(book.add_limit(1, Side::Buy, std::numeric_limits<Price>::min(), 1).accepted);
    EXPECT_TRUE(book.add_limit(2, Side::Sell, std::numeric_limits<Price>::max(), 1).accepted);
    EXPECT_EQ(book.best_bid(), std::numeric_limits<Price>::min());
    EXPECT_EQ(book.best_ask(), std::numeric_limits<Price>::max());
}
