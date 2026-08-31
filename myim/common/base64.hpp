#pragma once
// Base64, RFC 4648 with padding.
//
// Hand-rolled rather than taken from OpenSSL's EVP_EncodeBlock/EVP_DecodeBlock:
// the decoder there reports a length that still counts the padding bytes, so
// every caller has to subtract the '=' characters itself, and forgetting is
// silent. It is thirty lines; owning them is cheaper than owning that bug.
//
// Used by password hashing (salt and digest) and by the SMS client (the
// signature of an outbound provider request).
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

namespace chat_im {
namespace detail {

inline const char *b64Alphabet() {
    return "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
}

inline std::string b64Encode(const unsigned char *data, size_t len) {
    static const char *tbl = b64Alphabet();
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        const uint32_t a = data[i];
        const uint32_t b = (i + 1 < len) ? data[i + 1] : 0;
        const uint32_t c = (i + 2 < len) ? data[i + 2] : 0;
        const uint32_t triple = (a << 16) | (b << 8) | c;
        out.push_back(tbl[(triple >> 18) & 0x3F]);
        out.push_back(tbl[(triple >> 12) & 0x3F]);
        out.push_back(i + 1 < len ? tbl[(triple >> 6) & 0x3F] : '=');
        out.push_back(i + 2 < len ? tbl[triple & 0x3F] : '=');
    }
    return out;
}

// Returns false on any character outside the alphabet or a truncated group.
// Callers treat a decode failure as "this stored hash is unusable", which must
// fail the login rather than pass it.
inline bool b64Decode(const std::string &in, std::vector<unsigned char> &out) {
    if (in.size() % 4 != 0 || in.empty()) return false;
    static const char *tbl = b64Alphabet();
    int rev[256];
    for (int i = 0; i < 256; ++i) rev[i] = -1;
    for (int i = 0; i < 64; ++i) rev[static_cast<unsigned char>(tbl[i])] = i;

    out.clear();
    out.reserve(in.size() / 4 * 3);
    for (size_t i = 0; i < in.size(); i += 4) {
        int v[4];
        int pad = 0;
        for (int k = 0; k < 4; ++k) {
            const char ch = in[i + k];
            if (ch == '=') {
                // Padding is only ever legal in the final group, and only in
                // its last two positions.
                if (i + 4 != in.size() || k < 2) return false;
                v[k] = 0;
                ++pad;
            } else {
                v[k] = rev[static_cast<unsigned char>(ch)];
                if (v[k] < 0) return false;
                if (pad != 0) return false;  // data after padding
            }
        }
        const uint32_t triple = (uint32_t(v[0]) << 18) | (uint32_t(v[1]) << 12) |
                                (uint32_t(v[2]) << 6) | uint32_t(v[3]);
        out.push_back(static_cast<unsigned char>((triple >> 16) & 0xFF));
        if (pad < 2) out.push_back(static_cast<unsigned char>((triple >> 8) & 0xFF));
        if (pad < 1) out.push_back(static_cast<unsigned char>(triple & 0xFF));
    }
    return true;
}

}  // namespace detail
}  // namespace chat_im
