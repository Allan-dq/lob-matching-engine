#pragma once

// Reader for Nasdaq TotalView-ITCH 5.0 files.
//
// A file is a sequence of messages, each preceded by its length as a 2-byte
// big-endian integer. All integers inside a message are big-endian. Every
// message starts with: type (1 byte), stock locate (2), tracking number (2),
// timestamp in nanoseconds since midnight (6).
//
// Only the messages that change the visible order book are decoded; the
// others are passed to the handler by type so they can be counted.

#include "lob/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace lob::itch {

using Locate = std::uint16_t;        // Nasdaq's number for a stock on that day
using Symbol = std::array<char, 8>;  // left-justified, padded with spaces

struct AddOrder {  // types 'A' and 'F'
    Locate locate;
    std::uint64_t timestamp;
    OrderId reference;
    Side side;
    Quantity shares;
    Symbol stock;
    Price price;  // in units of 1/10,000 dollar
};

struct Executed {  // types 'E' and 'C': a resting order traded
    Locate locate;
    std::uint64_t timestamp;
    OrderId reference;
    Quantity shares;
};

struct Cancelled {  // type 'X': part of a resting order was cancelled
    Locate locate;
    OrderId reference;
    Quantity shares;
};

struct Deleted {  // type 'D': a resting order was removed
    Locate locate;
    OrderId reference;
};

struct Replaced {  // type 'U': an order was replaced by a new one, same side
    Locate locate;
    OrderId original;
    OrderId reference;
    Quantity shares;
    Price price;
};

struct Directory {  // type 'R': which stock a locate number stands for
    Locate locate;
    Symbol stock;
};

inline std::uint64_t big_endian(const unsigned char* bytes, int count) {
    std::uint64_t value = 0;
    for (int i = 0; i < count; ++i)
        value = value << 8 | bytes[i];
    return value;
}

// Decodes one message and calls the matching member of `handler`:
// add, executed, cancelled, deleted, replaced, directory, other(type) or
// malformed(type) for a known type that is shorter than it should be.
template <class Handler>
void dispatch(const unsigned char* m, std::size_t length, Handler& handler) {
    if (length == 0)
        return;
    const char type = static_cast<char>(m[0]);
    const auto too_short = [&](std::size_t expected) {
        if (length >= expected)
            return false;
        handler.malformed(type);
        return true;
    };
    const auto locate = [&] { return static_cast<Locate>(big_endian(m + 1, 2)); };
    const auto symbol = [&](std::size_t offset) {
        Symbol s;
        for (std::size_t i = 0; i < s.size(); ++i)
            s[i] = static_cast<char>(m[offset + i]);
        return s;
    };

    switch (type) {
    case 'A':
    case 'F':
        if (!too_short(36))
            handler.add(AddOrder{locate(), big_endian(m + 5, 6), big_endian(m + 11, 8),
                                 m[19] == 'B' ? Side::Buy : Side::Sell, big_endian(m + 20, 4),
                                 symbol(24), static_cast<Price>(big_endian(m + 32, 4))});
        break;
    case 'E':
    case 'C':
        if (!too_short(type == 'E' ? 31 : 36))
            handler.executed(Executed{locate(), big_endian(m + 5, 6), big_endian(m + 11, 8),
                                      big_endian(m + 19, 4)});
        break;
    case 'X':
        if (!too_short(23))
            handler.cancelled(Cancelled{locate(), big_endian(m + 11, 8), big_endian(m + 19, 4)});
        break;
    case 'D':
        if (!too_short(19))
            handler.deleted(Deleted{locate(), big_endian(m + 11, 8)});
        break;
    case 'U':
        if (!too_short(35))
            handler.replaced(Replaced{locate(), big_endian(m + 11, 8), big_endian(m + 19, 8),
                                      big_endian(m + 27, 4),
                                      static_cast<Price>(big_endian(m + 31, 4))});
        break;
    case 'R':
        if (!too_short(19))
            handler.directory(Directory{locate(), symbol(11)});
        break;
    default:
        handler.other(type);
    }
}

// Reads length-prefixed messages from a stream and dispatches each one.
// Returns the number of messages read. A message cut off by the end of the
// stream is not dispatched and sets `truncated`.
template <class Handler>
std::uint64_t read_all(std::FILE* stream, Handler& handler, bool& truncated) {
    std::vector<unsigned char> buffer(std::size_t{1} << 22);
    std::size_t begin = 0;  // first unread byte
    std::size_t end = 0;    // one past the last byte read from the stream
    std::uint64_t messages = 0;
    truncated = false;

    for (;;) {
        // Dispatch every complete message in the buffer.
        while (end - begin >= 2) {
            const std::size_t length = static_cast<std::size_t>(big_endian(&buffer[begin], 2));
            if (end - begin < 2 + length)
                break;
            dispatch(&buffer[begin + 2], length, handler);
            ++messages;
            begin += 2 + length;
        }
        // Move the incomplete tail to the front and read more.
        const std::size_t tail = end - begin;
        for (std::size_t i = 0; i < tail; ++i)
            buffer[i] = buffer[begin + i];
        begin = 0;
        end = tail;
        const std::size_t got = std::fread(&buffer[end], 1, buffer.size() - end, stream);
        if (got == 0) {
            truncated = tail != 0;
            return messages;
        }
        end += got;
    }
}

}  // namespace lob::itch
