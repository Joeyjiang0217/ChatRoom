#pragma once
// Opaque, unguessable tokens -- session ids and anything else a client presents
// as proof rather than as a name.
//
// ⚠️ Deliberately NOT utils.hpp's uuid().
//
// That function is right for what it is used for elsewhere: naming a message,
// a file or a request, where the only requirement is that two ids do not
// collide. It is built from std::mt19937 plus a process-wide counter, and both
// halves are fatal for a credential. mt19937 is not a CSPRNG -- its internal
// state is recoverable from enough observed output, after which every future id
// is predictable -- and the counter means ids minted close together differ only
// in their last few digits, so knowing one narrows the search for its
// neighbours to almost nothing.
//
// The reference implementation uses its uuid() for session ids. A session id
// generated that way is a password that the server hands out and then invites
// everyone to guess.
#include <openssl/rand.h>

#include <cstddef>
#include <string>

#include "logger.hpp"

namespace chat_im {

// 24 bytes = 192 bits of entropy, rendered as 48 lowercase hex characters --
// short enough for a VARCHAR(64) column and a log line, far beyond brute force.
inline constexpr size_t kTokenBytes = 24;

// Returns an empty string if the system CSPRNG fails. Callers must treat that
// as an error and refuse to issue a session: silently falling back to a weaker
// source is how a system ends up with guessable credentials it believes are
// strong.
inline std::string secureToken(size_t bytes = kTokenBytes) {
    std::string raw(bytes, '\0');
    if (RAND_bytes(reinterpret_cast<unsigned char *>(&raw[0]),
                   static_cast<int>(bytes)) != 1) {
        LOG_ERROR("RAND_bytes failed; refusing to issue a token");
        return "";
    }
    static const char *hex = "0123456789abcdef";
    std::string out;
    out.reserve(bytes * 2);
    for (unsigned char c : raw) {
        out.push_back(hex[c >> 4]);
        out.push_back(hex[c & 0x0F]);
    }
    return out;
}

}  // namespace chat_im
