// Replays a Nasdaq TotalView-ITCH 5.0 file through the order book.
//
//   lob_itch_replay FILE [--book map|array] [--symbol SYM]... [--parse-only]
//
// FILE is an uncompressed ITCH file, or "-" to read standard input, e.g.
//   gunzip -c 12302019.NASDAQ_ITCH50.gz | lob_itch_replay -
//
// --symbol limits the replay to the named stocks (repeatable).
// --parse-only decodes every message but keeps no book, to show how much of
// the running time is reading and decoding.

#include "lob/itch_replay.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

using namespace lob;
using namespace lob::itch;

namespace {

Symbol to_symbol(std::string_view name) {
    Symbol s;
    s.fill(' ');
    std::copy_n(name.begin(), std::min(name.size(), s.size()), s.begin());
    return s;
}

std::string to_string(const Symbol& s) {
    std::string name(s.begin(), s.end());
    name.erase(name.find_last_not_of(' ') + 1);
    return name;
}

// Decodes and counts, nothing else.
struct ParseOnly {
    std::uint64_t book_messages = 0, other_messages = 0, checksum = 0;
    void add(const AddOrder& m) { ++book_messages; checksum += m.shares; }
    void executed(const Executed& m) { ++book_messages; checksum += m.shares; }
    void cancelled(const Cancelled& m) { ++book_messages; checksum += m.shares; }
    void deleted(const Deleted& m) { ++book_messages; checksum += m.reference; }
    void replaced(const Replaced& m) { ++book_messages; checksum += m.shares; }
    void directory(const Directory&) { ++other_messages; }
    void other(char) { ++other_messages; }
    void malformed(char) { ++other_messages; }
};

// Passes on the messages of the chosen stocks; all of them if none is chosen.
// Stocks are recognized by the directory messages at the start of the file.
template <class Next>
struct Filter {
    Next& next;
    std::vector<Symbol> wanted;
    std::vector<bool> pass = std::vector<bool>(std::size_t{1} << 16, false);
    std::uint64_t skipped = 0;

    bool keep(Locate locate) {
        if (wanted.empty() || pass[locate])
            return true;
        ++skipped;
        return false;
    }
    void add(const AddOrder& m) { if (keep(m.locate)) next.add(m); }
    void executed(const Executed& m) { if (keep(m.locate)) next.executed(m); }
    void cancelled(const Cancelled& m) { if (keep(m.locate)) next.cancelled(m); }
    void deleted(const Deleted& m) { if (keep(m.locate)) next.deleted(m); }
    void replaced(const Replaced& m) { if (keep(m.locate)) next.replaced(m); }
    void directory(const Directory& m) {
        pass[m.locate] = std::find(wanted.begin(), wanted.end(), m.stock) != wanted.end();
        next.directory(m);
    }
    void other(char type) { next.other(type); }
    void malformed(char type) { next.malformed(type); }
};

double percent(std::uint64_t part, std::uint64_t whole) {
    return whole == 0 ? 0.0 : 100.0 * static_cast<double>(part) / static_cast<double>(whole);
}

template <class Book>
int replay(std::FILE* stream, const std::vector<Symbol>& wanted, const char* book_name) {
    Replayer<Book> replayer;
    Filter<Replayer<Book>> filter{replayer, wanted};
    bool truncated = false;

    const auto start = std::chrono::steady_clock::now();
    const std::uint64_t messages = read_all(stream, filter, truncated);
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    const ReplayStats& s = replayer.stats();
    const std::uint64_t book_messages = s.adds + s.executions + s.cancels + s.deletes + s.replaces;
    std::size_t stocks = 0, crossed = 0, levels = 0;
    for (std::size_t i = 0; i < replayer.book_count(); ++i) {
        const Book& book = replayer.book(static_cast<Locate>(i));
        if (book.empty())
            continue;
        ++stocks;
        levels += book.level_count(Side::Buy) + book.level_count(Side::Sell);
        if (book.best_bid() && book.best_ask() && *book.best_bid() >= *book.best_ask())
            ++crossed;
    }

    std::printf("Book: %s\n", book_name);
    std::printf("Messages read            %14llu%s\n", static_cast<unsigned long long>(messages),
                truncated ? "  (file ends in the middle of a message)" : "");
    std::printf("  skipped (other stocks) %14llu\n", static_cast<unsigned long long>(filter.skipped));
    std::printf("  applied to a book      %14llu\n", static_cast<unsigned long long>(book_messages));
    std::printf("    new orders           %14llu\n", static_cast<unsigned long long>(s.adds));
    std::printf("    executions           %14llu\n", static_cast<unsigned long long>(s.executions));
    std::printf("    partial cancels      %14llu\n", static_cast<unsigned long long>(s.cancels));
    std::printf("    deletes              %14llu\n", static_cast<unsigned long long>(s.deletes));
    std::printf("    replaces             %14llu\n", static_cast<unsigned long long>(s.replaces));
    std::printf("  not book messages      %14llu\n", static_cast<unsigned long long>(s.other));
    std::printf("Could not be applied\n");
    std::printf("  malformed              %14llu\n", static_cast<unsigned long long>(s.malformed));
    std::printf("  new order rejected     %14llu\n", static_cast<unsigned long long>(s.rejected_adds));
    std::printf("  order not on the book  %14llu\n", static_cast<unsigned long long>(s.unknown_orders));
    std::printf("  more shares than open  %14llu\n", static_cast<unsigned long long>(s.excess_quantity));
    std::printf("Observed\n");
    std::printf("  executed shares        %14llu\n", static_cast<unsigned long long>(s.executed_shares));
    std::printf("  executions at the best price of their side   %14llu  (%.4f%%)\n",
                static_cast<unsigned long long>(s.executions_at_best),
                percent(s.executions_at_best, s.executions));
    std::printf("  ...and first in the queue at that price      %14llu  (%.4f%%)\n",
                static_cast<unsigned long long>(s.executions_at_front),
                percent(s.executions_at_front, s.executions));
    std::printf("  new orders priced at or through the other side %12llu  (%.4f%%)\n",
                static_cast<unsigned long long>(s.adds_at_crossing_price),
                percent(s.adds_at_crossing_price, s.adds + s.replaces));
    std::printf("  most orders resting at once %10llu\n", static_cast<unsigned long long>(s.max_resting));
    std::printf("  at the end: %llu orders on %zu price levels in %zu stocks, %zu books locked or crossed\n",
                static_cast<unsigned long long>(s.resting), levels, stocks, crossed);
    std::printf("Time %.2f s, %.2f million messages/s read, %.2f million book messages/s\n", seconds,
                static_cast<double>(messages) / seconds / 1e6,
                static_cast<double>(book_messages) / seconds / 1e6);
    return truncated || s.malformed > 0 ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    const char* path = nullptr;
    std::string_view book = "map";
    std::vector<Symbol> wanted;
    bool parse_only = false;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--parse-only")
            parse_only = true;
        else if (arg == "--book" && i + 1 < argc)
            book = argv[++i];
        else if (arg == "--symbol" && i + 1 < argc)
            wanted.push_back(to_symbol(argv[++i]));
        else if (path == nullptr && (arg == "-" || arg.substr(0, 2) != "--"))
            path = argv[i];
        else {
            std::fprintf(stderr, "unexpected argument %s\n", argv[i]);
            return 2;
        }
    }
    if (path == nullptr || (book != "map" && book != "array")) {
        std::fprintf(stderr,
                     "usage: lob_itch_replay FILE|- [--book map|array] [--symbol SYM]... [--parse-only]\n");
        return 2;
    }

    std::FILE* stream = std::strcmp(path, "-") == 0 ? stdin : std::fopen(path, "rb");
    if (stream == nullptr) {
        std::perror(path);
        return 2;
    }
    for (const Symbol& s : wanted)
        std::printf("Stock: %s\n", to_string(s).c_str());

    if (parse_only) {
        ParseOnly counter;
        bool truncated = false;
        const auto start = std::chrono::steady_clock::now();
        const std::uint64_t messages = read_all(stream, counter, truncated);
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::printf("Parse only: %llu messages (%llu book messages) in %.2f s, %.2f million messages/s, "
                    "checksum %llu\n",
                    static_cast<unsigned long long>(messages),
                    static_cast<unsigned long long>(counter.book_messages), seconds,
                    static_cast<double>(messages) / seconds / 1e6,
                    static_cast<unsigned long long>(counter.checksum));
        return truncated ? 1 : 0;
    }
    return book == "map" ? replay<OrderBook>(stream, wanted, "std::map levels")
                         : replay<ArrayOrderBook>(stream, wanted, "tick-array levels");
}
