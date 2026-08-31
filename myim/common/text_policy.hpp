#pragma once
// Pure text and identifier rules shared by more than one service.
//
// These started life inside user/source/user_policy.hpp, which is where every
// hostile string in the system arrives first. They moved here when the friend
// service needed the same three questions answered -- is this well-formed UTF-8,
// how long is it in characters, and does it look like a session id -- because
// the alternative was a second copy that would answer them slightly differently
// after the first edit.
//
// Nothing here touches storage, the network or the clock, so all of it is
// testable without a single service running.
#include <cstddef>
#include <string>

#include "token.hpp"

namespace chat_im {

// Number of code points, or -1 if `s` is not well-formed UTF-8.
//
// ★ Code points, not bytes, because that is what MySQL's VARCHAR(n) counts under
// utf8mb4. Counting bytes would reject legitimate Chinese input at a third of
// the column's real capacity; counting nothing lets MySQL truncate silently, or
// reject the row with a driver error naming a column instead of a field.
//
// Rejects overlong encodings, surrogate halves and anything above U+10FFFF as
// well as truncated sequences: all of them are ways to smuggle a byte sequence
// past a naive length check and have it mean something else downstream.
inline long utf8Length(const std::string &s) {
    long count = 0;
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t extra = 0;
        unsigned int cp = 0;
        if (c < 0x80) { extra = 0; cp = c; }
        else if ((c & 0xE0) == 0xC0) { extra = 1; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { extra = 2; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { extra = 3; cp = c & 0x07; }
        else return -1;  // continuation byte or 5/6-byte form: not valid UTF-8

        if (i + extra >= s.size()) return -1;  // truncated
        for (size_t k = 1; k <= extra; ++k) {
            const unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) return -1;
            cp = (cp << 6) | (cc & 0x3F);
        }
        // Overlong encodings encode a small code point in more bytes than
        // needed, so "../" can be written in a form that a byte comparison
        // misses but a decoder still resolves.
        if (extra == 1 && cp < 0x80) return -1;
        if (extra == 2 && cp < 0x800) return -1;
        if (extra == 3 && cp < 0x10000) return -1;
        if (cp > 0x10FFFF) return -1;
        if (cp >= 0xD800 && cp <= 0xDFFF) return -1;  // UTF-16 surrogate half

        i += extra + 1;
        ++count;
    }
    return count;
}

// C0 and C1 control characters, plus DEL. A newline in a display name breaks log
// parsing and lets one user's name forge a second log line; a NUL truncates the
// value for anything that later treats it as a C string.
inline bool hasControlChars(const std::string &s) {
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x20 || c == 0x7F) return true;
        // C1 range U+0080..U+009F, encoded as 0xC2 0x80..0x9F.
        if (c == 0xC2 && i + 1 < s.size()) {
            const unsigned char n = static_cast<unsigned char>(s[i + 1]);
            if (n >= 0x80 && n <= 0x9F) return true;
        }
        ++i;
    }
    return false;
}

// Leading or trailing whitespace, which makes " team" and "team " render
// identically in most clients while being different rows.
inline bool hasEdgeWhitespace(const std::string &s) {
    if (s.empty()) return false;
    auto space = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
    };
    return space(s.front()) || space(s.back());
}

// Session ids are minted by secureToken(): 48 lowercase hex characters.
//
// Checking the shape before touching a session store keeps malformed input out
// of the key space entirely; in a service that resolves sessions by RPC (the
// friend service) it also means an obviously bogus id costs no round trip.
inline bool validSessionId(const std::string &s) {
    if (s.size() != kTokenBytes * 2) return false;
    for (char c : s) {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!hex) return false;
    }
    return true;
}

}  // namespace chat_im
