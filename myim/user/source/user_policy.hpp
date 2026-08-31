#pragma once
// Input validation for the user service: pure functions over strings, no
// storage, no network, no clock.
//
// They live apart from the handlers so the whole rule set is testable without
// MySQL, Redis, Elasticsearch or a broker running. That matters more here than
// in the other services: this is where every hostile string in the system
// arrives first.
//
// The primitives these rules are built from -- UTF-8 validation, code-point
// length, control-character and session-id shape checks -- live in
// common/text_policy.hpp, because the friend service needs the same ones. What
// stays here is what is specific to identity: what a username may be, how long
// a nickname may be, what a phone number looks like.
//
// Two decisions worth stating, because the obvious alternatives are what the
// reference implementation does:
//
//   1. Lengths are counted in CODE POINTS, not bytes (see text_policy.hpp).
//
//   2. Encoding is validated explicitly. A malformed UTF-8 byte sequence gets
//      as far as the driver and fails there with errno 1366, an error that
//      names the connection charset and gives the client nothing to act on.
#include <cstddef>
#include <string>

#include "message_limits.hpp"
#include "text_policy.hpp"
#include "token.hpp"
#include "utils.hpp"

namespace chat_im {

// Column capacities, in code points. These mirror odb/user.hxx; the two must
// agree, and the unit tests assert on the boundaries so a change to one without
// the other is caught here rather than by MySQL at run time.
inline constexpr size_t kMinUsernameLen    = 3;
inline constexpr size_t kMaxUsernameLen    = 32;
inline constexpr size_t kMinPasswordLen    = 8;
inline constexpr size_t kMaxPasswordBytes  = 128;
inline constexpr size_t kMinNicknameLen    = 1;
inline constexpr size_t kMaxNicknameLen    = 32;
inline constexpr size_t kMaxDescriptionLen = 255;
inline constexpr size_t kPhoneLen          = 11;
inline constexpr size_t kMaxSearchKeyword  = 64;
inline constexpr int    kMaxSearchSize     = 50;

// The login identifier. Immutable once chosen, ASCII only, and deliberately
// narrow: it is compared, indexed and used to look an account up, so every
// character class that admits two spellings of the same name is an
// impersonation route. Unicode display names belong in the nickname, which is
// exactly why the two are separate fields here.
//
// ⚠️ Uniqueness is enforced by a MySQL unique index under a case-insensitive
// collation, so "Alice" and "alice" are the same account, not two.
inline bool validUsername(const std::string &s) {
    if (s.size() < kMinUsernameLen || s.size() > kMaxUsernameLen) return false;
    for (char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    // A username made only of digits would be ambiguous with a user id in
    // anything that accepts either.
    bool has_alpha = false;
    for (char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) { has_alpha = true; break; }
    }
    return has_alpha;
}

// Length only -- no required mixture of character classes.
//
// That is a deliberate departure from the reference, and from habit. Composition
// rules push people toward "Passw0rd!" and forbid genuinely strong passphrases;
// current NIST guidance is to drop them and check length. It also removes the
// per-character whitelist the reference gets wrong: it tests `c > 'a' && c < 'z'`
// with strict inequalities, so the letters a and z, A and Z, and the digits 0
// and 9 are all rejected as illegal password characters.
//
// The upper bound is in BYTES and exists to bound work, not to constrain the
// user: PBKDF2 cost is proportional to input length, so an unbounded password
// is a cheap way to make this service do expensive things.
inline bool validPassword(const std::string &s) {
    if (s.size() < kMinPasswordLen || s.size() > kMaxPasswordBytes) return false;
    if (utf8Length(s) < 0) return false;
    // A NUL would terminate the string early for any C API it later reaches,
    // silently shortening the secret being hashed.
    for (char c : s) {
        if (c == '\0') return false;
    }
    return true;
}

// The display name. Free-form and mutable, so it carries neither a uniqueness
// requirement nor an ASCII restriction -- emoji and Chinese are the point of
// utf8mb4.
inline bool validNickname(const std::string &s) {
    const long len = utf8Length(s);
    if (len < 0) return false;
    if (static_cast<size_t>(len) < kMinNicknameLen ||
        static_cast<size_t>(len) > kMaxNicknameLen) {
        return false;
    }
    if (hasControlChars(s)) return false;
    // Otherwise " alice" and "alice " render identically in most clients while
    // being different rows.
    if (hasEdgeWhitespace(s)) return false;
    return true;
}

// May be empty: not having a signature is a normal state.
//
// The bound exists because the reference stores this in a TEXT column with no
// limit at all and then re-sends the whole value to Elasticsearch on every
// unrelated profile edit -- a 60 KB signature becomes 60 KB of traffic each
// time the user changes their avatar.
inline bool validDescription(const std::string &s) {
    const long len = utf8Length(s);
    if (len < 0) return false;
    if (static_cast<size_t>(len) > kMaxDescriptionLen) return false;
    return !hasControlChars(s);
}

// Mainland Chinese mobile number, which is what the SMS provider accepts.
inline bool validPhone(const std::string &s) {
    if (s.size() != kPhoneLen) return false;
    if (s[0] != '1') return false;
    if (s[1] < '3' || s[1] > '9') return false;
    for (size_t i = 1; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
    }
    return true;
}

// An avatar id is minted by the file service, so it is checked against that
// service's id format rather than against a length. Reusing validFileId keeps
// one definition of what an id looks like: an id that this service would accept
// but the file service would not is an id that resolves to nothing.
//
// Empty is valid and means "no avatar".
inline bool validAvatarId(const std::string &s) {
    return s.empty() || validFileId(s);
}

inline bool validSearchKeyword(const std::string &s) {
    const long len = utf8Length(s);
    if (len < 0) return false;
    if (len == 0 || static_cast<size_t>(len) > kMaxSearchKeyword) return false;
    return !hasControlChars(s);
}

// Callers must ask for a bound, and may not ask for an unbounded one.
// Elasticsearch silently applies a default of 10 when size is omitted -- no
// error, no warning, just a truncated answer that looks complete.
inline bool validSearchSize(int size) { return size > 0 && size <= kMaxSearchSize; }

// User ids are minted here by uuid() and stored in VARCHAR(64) columns shared
// with every other service.
inline bool validUserId(const std::string &s) {
    return !s.empty() && s.size() <= kMaxIdLen && validFileId(s);
}

}  // namespace chat_im
