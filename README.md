# lob-matching-engine

A single-instrument limit order book with a price-time-priority matching engine, in C++20.
The library has no dependencies beyond the standard library; the tests use GoogleTest.

The matching core, two interchangeable containers for the price levels, a benchmark on
synthetic order flow and a replay of a full day of Nasdaq order data are in place.

## What it does

| Request | Behaviour |
|---|---|
| `add_limit(id, side, price, quantity)` | Trades against the opposite side while the price crosses, best price first and oldest order first within a price. Any remainder rests on the book. |
| `add_limit(..., TimeInForce::ImmediateOrCancel)` | Same matching, but the remainder is dropped instead of resting. |
| `add_limit(..., TimeInForce::FillOrKill)` | Trades only if the whole quantity can trade on arrival. If it cannot, nothing trades and the book is unchanged. |
| `add_market(id, side, quantity)` | Trades at any price until filled or the opposite side is empty. The unfilled remainder is dropped. |
| `cancel(id)` | Removes a resting order. |
| `reduce(id, quantity)` | Takes quantity off a resting order, which keeps its place in the queue. |
| `insert(id, side, price, quantity)` | Rests an order without matching. Only for rebuilding a book from a market-data feed (see the replay below). |
| `modify(id, new_price, new_quantity)` | Same price and a smaller quantity keeps the order's place in the queue. A new price or a larger quantity is a cancel and re-entry at the back of the queue, and can trade. |

Every trade is at the resting order's price. Requests with a zero quantity, an id that is
already on the book, or (for `modify`) an unknown id are rejected and leave the book unchanged.

```cpp
#include "lob/order_book.hpp"

lob::OrderBook book;
book.add_limit(1, lob::Side::Sell, 101, 5);   // rests
book.add_limit(2, lob::Side::Sell, 100, 5);   // rests, better price
auto r = book.add_limit(3, lob::Side::Buy, 101, 8);
// r.trades: {maker 2, taker 3, price 100, qty 5}, {maker 1, taker 3, price 101, qty 3}
// r.filled == 8, r.resting == 0, book.best_ask() == 101 with 2 left
```

## Design

- **Prices are integer ticks**, never floating point, so price comparison is exact.
- **Price levels** sit behind a small interface with two implementations
  (`include/lob/levels.hpp`), and the book is a template over it:
  - `OrderBook` keeps them in a `std::map` per side (bids sorted high to low, asks low to
    high). Finding or creating a level is O(log L) in the number of levels, and any price
    is allowed.
  - `ArrayOrderBook` keeps them in one array per side indexed by price tick. Finding or
    creating a level is O(1) and neighbouring prices share cache lines. The cost: memory
    grows with the price range covered, not with the number of levels, the range is capped
    (about 4 million ticks per side; orders that would rest outside it are rejected), and
    when the best level empties the next one is found by walking the array.
- **Fill-or-kill** first adds up the level totals at crossing prices, without touching any
  order, and only then matches. Each level stores its total quantity for this.
- **The queue at each price** is a doubly linked list threaded through one `std::vector` of
  orders. Orders refer to their neighbours by index, not pointer, so there is no heap
  allocation per order and the vector can grow without invalidating links. Slots of filled
  and cancelled orders are reused through a free list.
- **Cancel is O(1)** after the id lookup: an `unordered_map` from order id to slot finds the
  order, and the list links remove it from the middle of its queue without a scan.
- **Trades are returned as a `std::span`** over a buffer the book reuses, so matching does
  not allocate once the buffer has grown.

Out of scope for now: multiple instruments, stop and iceberg orders, self-trade prevention,
and thread safety (one book, one thread).

## Benchmark

`bench/bench_order_book.cpp` generates an order flow from a seed and replays the same
requests against both books: about half new resting orders, 38% cancels of orders still on
the book, 5% market orders and 5% immediate-or-cancel orders priced through the touch,
with roughly 10,000 orders resting. Generating the flow is not timed. Two flows differ only
in how far from the mid price resting orders are placed: "tight" ends with 68 price levels,
"wide" with about 2,500.

```bash
cmake -S . -B build && cmake --build build
./build/lob_bench            # options: --ops, --prefill, --repeats, --seed
```

Apple M1 Pro, Apple clang 21, `-O3`, one thread, 2,000,000 timed requests, best of 7 runs
(full output in `bench/results/m1pro.txt`):

| Flow | Levels in | ns per request | Million requests/s |
|---|---|---|---|
| tight (68 levels) | `std::map` | 64.2 | 15.6 |
| tight (68 levels) | tick array | 52.1 | 19.2 |
| wide (2,500 levels) | `std::map` | 96.9 | 10.3 |
| wide (2,500 levels) | tick array | 57.1 | 17.5 |

The array is about 1.2 times as fast as the map when the book has few levels and about 1.7
times as fast when it has thousands. The map gets slower with more levels, as its
O(log L) lookups predict, and the array barely changes; the cause was not profiled.
Repeated runs moved these figures by a few percent.

What these numbers are not:

- They are for a synthetic flow on one laptop, measured in-process. There is no network,
  no parsing and no other thread; they say nothing about a trading system end to end.
- Per-request latency percentiles are printed by the benchmark, but on this machine the
  clock advances in steps of 41 ns, which is about the cost of one request, so only the
  tail is informative: in the saved run 99% of requests finished within 167 to 250 ns and
  99.9% within 250 to 375 ns, depending on flow and book, and the 99.9% figure moved
  between runs. The largest single values (tens of microseconds) are
  consistent with the operating system interrupting the process and were not investigated.

## Replay of Nasdaq data

`tools/itch_replay.cpp` reads a Nasdaq TotalView-ITCH 5.0 file (`include/lob/itch.hpp` is
the decoder) and rebuilds one book per stock. The feed is the exchange's output: matching
has already happened, and each message says what became of a visible order. So the replay
does not run the matching logic. New orders are inserted as they are, and executions,
partial cancels, deletes and replaces are applied to the orders they name. This checks the
book-keeping against real data, and it measures how often the exchange's own executions
follow the price and time priority that the matching logic here implements.

Nasdaq publishes sample files at <https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/>. No data is
included in this repository.

```bash
gunzip -c 12302019.NASDAQ_ITCH50.gz > 12302019.NASDAQ_ITCH50     # 3.5 GB -> 8.3 GB
./build/lob_itch_replay 12302019.NASDAQ_ITCH50                   # all stocks, std::map levels
./build/lob_itch_replay 12302019.NASDAQ_ITCH50 --symbol AAPL --book array
```

The file for 30 December 2019, all stocks (output in
`bench/results/itch_12302019_m1pro.txt`):

| | |
|---|---|
| Messages in the file | 268,744,780 |
| Messages that change a book | 263,241,937 (118.6 M new orders, 114.4 M deletes, 21.6 M replaces, 5.8 M executions, 2.8 M partial cancels) |
| Messages the book could not apply | 0 (no unknown order, no execution or cancel larger than the open quantity, no rejected order) |
| Orders left when the file ends | 0 |
| Most orders resting at once | 1,924,078 |
| Executions of an order at the best price of its side | 5,822,468 of 5,822,741 (99.995%) |
| ...that was also first in the queue at that price | 5,729,527 (98.40%) |
| New orders priced at or through the opposite best price | 2,630 (0.002%) |
| Time, Apple M1 Pro, one thread | 98.5 s, 2.7 million messages/s (decoding alone: 2.8 s) |

What this shows and what it does not:

- Every one of the 263 million book messages named an order the book had, with enough
  quantity, and the books were empty at the end of the day. A wrong field offset in the
  decoder or a book-keeping error in `insert`, `reduce` or `cancel` would show up here.
- The executions that were not at the best price or not first in the queue (about 1.6%)
  were not investigated. The feed only shows displayed orders, and auctions do not trade
  in queue order, so some are expected; how many is not established here.
- It is not a test of the matching logic, which the feed does not exercise.
- Throughput is about a fifth of the synthetic benchmark's. The replay keeps up to 1.9
  million orders in one book per stock, against 10,000 orders in one book. Running
  the synthetic benchmark with 2,000,000 resting orders (`--prefill 2000000`) gives 3.4 to
  4.3 million requests/s, close to the replay, which points at memory access rather than
  the feed as the reason; this was not profiled.
- The tick-array book is a poor fit for raw ITCH prices. Prices are in units of 1/10,000
  dollar, so its range of about 4 million ticks is 419 dollars, and it is anchored at the
  first prices it sees. For AAPL it rejected 26 orders outside that range and used
  about 228 MB against 20 MB for the map; for SPY it rejected 485,971 orders. An all-stock
  replay with it would not fit in memory. The map-based book has no such limit.

## Tests

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

- `tests/test_order_book.cpp`: one test per rule (price priority, time priority, partial
  fills on either side, sweeping levels, market orders, immediate-or-cancel, fill-or-kill,
  cancel from the middle of a queue, both kinds of modify, rejects). Each rule runs against
  both level containers; a few more tests cover what only the array does (growing, its
  price range).
- `tests/test_randomized.cpp`: a differential test. Seeded streams of 20,000 random
  requests drive each book and a deliberately naive reference book
  (`tests/reference_book.hpp`: one vector, linear scans). After every request the trades must
  be identical, the book must not be crossed, and the visible state must match.
- `tests/test_itch.cpp`: the ITCH decoder and the replay, on messages built byte by byte
  in the test, including short and truncated messages.
- A short run of the benchmark is part of the test suite; it fails if the two books trade
  different quantities on the same flow.

`-DLOB_SANITIZE=ON` builds with AddressSanitizer and UndefinedBehaviorSanitizer; CI runs the
tests both ways on Linux and macOS.

## License

MIT
