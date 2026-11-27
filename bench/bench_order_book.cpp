// Throughput and latency of the order book on a synthetic order flow.
//
// The flow is generated once from a seed and replayed against each book, so
// every book sees exactly the same requests. Generation is not timed.
//
//   lob_bench [--ops N] [--prefill N] [--repeats N] [--seed N]

#include "lob/order_book.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using namespace lob;

namespace {

using Clock = std::chrono::steady_clock;

struct Op {
    enum class Kind : std::uint8_t { Limit, Market, Cancel };
    Kind kind;
    Side side;
    TimeInForce time_in_force;
    OrderId id;
    Price price;
    Quantity quantity;
};

struct Scenario {
    std::string_view name;
    // Resting orders are placed this many ticks behind the mid price on
    // average. A larger value spreads the same orders over more price levels.
    double mean_distance;
};

struct Flow {
    std::vector<Op> ops;      // prefill requests first, then the timed ones
    std::size_t prefill = 0;  // number of leading requests that are not timed
    std::size_t limits = 0, cancels = 0, markets = 0, immediates = 0;  // timed requests by kind
    std::size_t levels = 0;   // price levels on the book when the flow ends
    std::size_t orders = 0;   // resting orders when the flow ends
};

// Builds the flow by running a book alongside, so that cancels always name an
// order that is still resting and new orders are priced around the current mid.
Flow generate(const Scenario& scenario, std::uint64_t seed, std::size_t prefill, std::size_t timed) {
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> percent(0, 99);
    std::bernoulli_distribution coin(0.5);
    std::geometric_distribution<Price> distance(1.0 / (scenario.mean_distance + 1.0));
    std::uniform_int_distribution<Quantity> passive_quantity(1, 100);
    std::uniform_int_distribution<Quantity> taker_quantity(1, 200);
    std::uniform_int_distribution<Price> through(0, 2);

    Flow flow;
    flow.prefill = prefill;
    flow.ops.reserve(prefill + timed);

    OrderBook shadow(prefill * 2);
    std::vector<OrderId> resting;  // ids that may still be on the book
    Price mid = 1'000'000;
    OrderId next_id = 1;

    const auto add_passive = [&] {
        const Side side = coin(rng) ? Side::Buy : Side::Sell;
        // A buy at or below mid and a sell above it never cross.
        const Price price = side == Side::Buy ? mid - distance(rng) : mid + 1 + distance(rng);
        const Op op{Op::Kind::Limit, side, TimeInForce::GoodTillCancel, next_id++, price,
                    passive_quantity(rng)};
        shadow.add_limit(op.id, op.side, op.price, op.quantity);
        resting.push_back(op.id);
        return op;
    };

    // Picks a random order that is still on the book; 0 if it finds none.
    const auto pick_resting = [&]() -> OrderId {
        for (int attempt = 0; attempt < 16 && !resting.empty(); ++attempt) {
            const std::size_t i = std::uniform_int_distribution<std::size_t>(0, resting.size() - 1)(rng);
            const OrderId id = resting[i];
            resting[i] = resting.back();
            resting.pop_back();
            if (shadow.open_quantity(id) > 0)
                return id;
        }
        return 0;
    };

    for (std::size_t i = 0; i < prefill + timed; ++i) {
        const bool is_timed = i >= prefill;
        const int roll = percent(rng);
        Op op{};

        if (!is_timed || shadow.order_count() < prefill / 2 || roll < 50) {
            op = add_passive();
            flow.limits += is_timed;
        } else if (roll < 90) {
            const OrderId id = pick_resting();
            if (id == 0) {
                op = add_passive();
                flow.limits += is_timed;
            } else {
                op = {Op::Kind::Cancel, Side::Buy, TimeInForce::GoodTillCancel, id, 0, 0};
                shadow.cancel(id);
                ++flow.cancels;
            }
        } else if (roll < 95) {
            op = {Op::Kind::Market, coin(rng) ? Side::Buy : Side::Sell, TimeInForce::GoodTillCancel,
                  next_id++, 0, taker_quantity(rng)};
            shadow.add_market(op.id, op.side, op.quantity);
            ++flow.markets;
        } else {
            // A limit order priced up to two ticks through the far touch.
            const Side side = coin(rng) ? Side::Buy : Side::Sell;
            const Price touch = side == Side::Buy ? shadow.best_ask().value_or(mid + 1)
                                                  : shadow.best_bid().value_or(mid);
            const Price price = side == Side::Buy ? touch + through(rng) : touch - through(rng);
            op = {Op::Kind::Limit, side, TimeInForce::ImmediateOrCancel, next_id++, price,
                  taker_quantity(rng)};
            shadow.add_limit(op.id, op.side, op.price, op.quantity, op.time_in_force);
            ++flow.immediates;
        }

        flow.ops.push_back(op);
        if (shadow.best_bid() && shadow.best_ask())
            mid = (*shadow.best_bid() + *shadow.best_ask()) / 2;
    }

    flow.levels = shadow.level_count(Side::Buy) + shadow.level_count(Side::Sell);
    flow.orders = shadow.order_count();
    return flow;
}

// Applies one request and returns the quantity it traded, which the callers
// add up so that the work cannot be optimized away and runs can be compared.
template <class Book>
Quantity apply(Book& book, const Op& op) {
    switch (op.kind) {
    case Op::Kind::Limit:
        return book.add_limit(op.id, op.side, op.price, op.quantity, op.time_in_force).filled;
    case Op::Kind::Market:
        return book.add_market(op.id, op.side, op.quantity).filled;
    case Op::Kind::Cancel:
        return book.cancel(op.id) ? 1 : 0;
    }
    return 0;
}

std::int64_t nanoseconds(Clock::duration d) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
}

struct Measurement {
    double best_ns_per_op = 0;    // fastest of the repeats
    double median_ns_per_op = 0;  // median of the repeats
    std::int64_t p50 = 0, p99 = 0, p999 = 0, worst = 0;  // per-request latency, ns
    Quantity checksum = 0;
};

template <class Book>
Measurement measure(const Flow& flow, int repeats) {
    const auto first = flow.ops.begin() + static_cast<std::ptrdiff_t>(flow.prefill);
    const double timed = static_cast<double>(flow.ops.end() - first);
    Measurement result;

    // Throughput: one clock reading before and one after the whole timed part.
    std::vector<double> per_op;
    for (int repeat = 0; repeat < repeats; ++repeat) {
        Book book(flow.prefill * 2);
        for (auto op = flow.ops.begin(); op != first; ++op)
            apply(book, *op);

        Quantity checksum = 0;
        const auto start = Clock::now();
        for (auto op = first; op != flow.ops.end(); ++op)
            checksum += apply(book, *op);
        const auto stop = Clock::now();

        per_op.push_back(static_cast<double>(nanoseconds(stop - start)) / timed);
        result.checksum = checksum;
    }
    std::sort(per_op.begin(), per_op.end());
    result.best_ns_per_op = per_op.front();
    result.median_ns_per_op = per_op[per_op.size() / 2];

    // Latency: a clock reading around every request, in a separate run because
    // the readings themselves slow the loop down.
    std::vector<std::int64_t> latency;
    latency.reserve(static_cast<std::size_t>(timed));
    Book book(flow.prefill * 2);
    for (auto op = flow.ops.begin(); op != first; ++op)
        apply(book, *op);
    Quantity checksum = 0;
    for (auto op = first; op != flow.ops.end(); ++op) {
        const auto start = Clock::now();
        checksum += apply(book, *op);
        latency.push_back(nanoseconds(Clock::now() - start));
    }
    if (checksum != result.checksum)
        std::abort();  // the two runs must have done the same work
    std::sort(latency.begin(), latency.end());
    const auto at = [&](double quantile) {
        return latency[static_cast<std::size_t>(quantile * static_cast<double>(latency.size() - 1))];
    };
    result.p50 = at(0.50);
    result.p99 = at(0.99);
    result.p999 = at(0.999);
    result.worst = latency.back();
    return result;
}

// Smallest step the clock can show, and what two back-to-back readings cost.
void describe_clock() {
    std::vector<std::int64_t> gaps;
    for (int i = 0; i < 200000; ++i) {
        const auto a = Clock::now();
        const auto b = Clock::now();
        gaps.push_back(nanoseconds(b - a));
    }
    std::sort(gaps.begin(), gaps.end());
    const auto tick = std::upper_bound(gaps.begin(), gaps.end(), 0);
    std::printf("Clock: smallest step %lld ns, median cost of a pair of readings %lld ns.\n",
                tick == gaps.end() ? 0LL : static_cast<long long>(*tick),
                static_cast<long long>(gaps[gaps.size() / 2]));
}

void report(std::string_view scenario, std::string_view book, const Measurement& m) {
    std::printf("| %-5s | %-12s | %7.1f | %7.2f | %7.1f | %5lld | %5lld | %6lld | %9lld |\n",
                std::string(scenario).c_str(), std::string(book).c_str(), m.best_ns_per_op,
                1000.0 / m.best_ns_per_op, m.median_ns_per_op, static_cast<long long>(m.p50),
                static_cast<long long>(m.p99), static_cast<long long>(m.p999),
                static_cast<long long>(m.worst));
}

}  // namespace

int main(int argc, char** argv) {
    std::size_t timed = 2'000'000;
    std::size_t prefill = 20'000;
    std::uint64_t seed = 42;
    int repeats = 7;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string_view flag = argv[i];
        const unsigned long long value = std::strtoull(argv[i + 1], nullptr, 10);
        if (flag == "--ops")
            timed = value;
        else if (flag == "--prefill")
            prefill = value;
        else if (flag == "--seed")
            seed = value;
        else if (flag == "--repeats")
            repeats = static_cast<int>(value);
        else {
            std::fprintf(stderr, "unknown option %s\n", argv[i]);
            return 2;
        }
    }
    if (timed == 0 || repeats < 1) {
        std::fprintf(stderr, "--ops and --repeats must be positive\n");
        return 2;
    }

    const Scenario scenarios[] = {{"tight", 4.0}, {"wide", 400.0}};

    std::printf("%zu timed requests per run after %zu resting orders, seed %llu, %d throughput runs.\n",
                timed, prefill, static_cast<unsigned long long>(seed), repeats);
    describe_clock();
    std::printf("\n| flow  | levels in    | ns/req  | M req/s | ns/req  | p50   | p99   | p99.9  | max       |\n"
                "|       |              | (best)  | (best)  | (median)| ns    | ns    | ns     | ns        |\n"
                "|-------|--------------|---------|---------|---------|-------|-------|--------|-----------|\n");

    std::vector<std::string> notes;
    for (const Scenario& scenario : scenarios) {
        const Flow flow = generate(scenario, seed, prefill, timed);
        const Measurement map = measure<OrderBook>(flow, repeats);
        const Measurement array = measure<ArrayOrderBook>(flow, repeats);
        if (map.checksum != array.checksum) {
            std::fprintf(stderr, "the two books traded different quantities\n");
            return 1;
        }
        report(scenario.name, "std::map", map);
        report(scenario.name, "tick array", array);

        char note[256];
        std::snprintf(note, sizeof note,
                      "%s: %.0f%% new resting orders, %.0f%% cancels, %.0f%% market orders, "
                      "%.0f%% immediate-or-cancel; ends with %zu orders on %zu price levels.",
                      std::string(scenario.name).c_str(),
                      100.0 * static_cast<double>(flow.limits) / static_cast<double>(timed),
                      100.0 * static_cast<double>(flow.cancels) / static_cast<double>(timed),
                      100.0 * static_cast<double>(flow.markets) / static_cast<double>(timed),
                      100.0 * static_cast<double>(flow.immediates) / static_cast<double>(timed),
                      flow.orders, flow.levels);
        notes.emplace_back(note);
    }
    std::printf("\n");
    for (const std::string& note : notes)
        std::printf("%s\n", note.c_str());
    return 0;
}
