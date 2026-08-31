#pragma once
// Password hashing.
//
// Passwords are stored as a salted, deliberately slow hash -- never in clear
// text, and never in a form a database dump can be reversed from. The reference
// implementation this project is modelled on stores the password verbatim in a
// VARCHAR and compares it with `!=`, which also means a leaked backup is a
// leaked credential set and every "wrong password" log line publishes the
// attempt (see notes/microservices/13-user-diff.md).
//
// PBKDF2-HMAC-SHA256 via OpenSSL is used rather than Argon2id. Argon2 resists
// GPU cracking better and would be the choice with a free hand, but OpenSSL is
// already linked into every target here, and a password stretched over ~120k
// iterations with a random salt is not the weak point in this system.
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <cstdint>
#include <string>
#include <vector>

#include "base64.hpp"
#include "logger.hpp"

namespace chat_im {

// Cost. Raise this over time; stored hashes carry the value they were made
// with, so old rows keep verifying and can be re-hashed on next login.
inline constexpr int    kPbkdf2Iterations = 120000;
inline constexpr size_t kPbkdf2SaltLen    = 16;
inline constexpr size_t kPbkdf2HashLen    = 32;

namespace detail {

inline bool pbkdf2(const std::string &plain, const unsigned char *salt, size_t salt_len,
                   int iterations, unsigned char *out, size_t out_len) {
    return PKCS5_PBKDF2_HMAC(plain.data(), static_cast<int>(plain.size()), salt,
                             static_cast<int>(salt_len), iterations, EVP_sha256(),
                             static_cast<int>(out_len), out) == 1;
}

}  // namespace detail

// Encoded form: pbkdf2-sha256$<iterations>$<salt_b64>$<hash_b64>
//
// Self-describing on purpose. The algorithm and cost travel with the hash, so
// raising the iteration count or moving to another algorithm later needs no
// schema change and no flag day -- old rows still verify against the parameters
// they were created with.
//
// Returns an empty string if the CSPRNG or the KDF fails. An empty return must
// never be persisted: verifyPassword() rejects it, so storing it would lock the
// account out rather than open it, but the caller should still treat it as an
// error.
inline std::string hashPassword(const std::string &plain,
                                int iterations = kPbkdf2Iterations) {
    unsigned char salt[kPbkdf2SaltLen];
    if (RAND_bytes(salt, sizeof(salt)) != 1) {
        LOG_ERROR("RAND_bytes failed while hashing a password");
        return "";
    }
    unsigned char hash[kPbkdf2HashLen];
    if (!detail::pbkdf2(plain, salt, sizeof(salt), iterations, hash, sizeof(hash))) {
        LOG_ERROR("PBKDF2 failed while hashing a password");
        return "";
    }
    return "pbkdf2-sha256$" + std::to_string(iterations) + "$" +
           detail::b64Encode(salt, sizeof(salt)) + "$" +
           detail::b64Encode(hash, sizeof(hash));
}

// ⚠️ Every failure mode returns false, including an empty or malformed
// `encoded`.
//
// That is the whole point of this function rather than a comparison at the call
// site. Accounts created by phone registration have no password at all, and the
// reference implementation's login reduces to `"" != ""` for those rows -- so
// submitting an empty password logs you in as any phone-registered user whose
// id you can name. Here a row with no stored hash simply has no password that
// can ever match.
inline bool verifyPassword(const std::string &plain, const std::string &encoded) {
    if (encoded.empty()) return false;

    const std::string prefix = "pbkdf2-sha256$";
    if (encoded.compare(0, prefix.size(), prefix) != 0) return false;

    const size_t p1 = encoded.find('$', prefix.size());
    if (p1 == std::string::npos) return false;
    const size_t p2 = encoded.find('$', p1 + 1);
    if (p2 == std::string::npos) return false;

    int iterations = 0;
    try {
        const std::string iter_str = encoded.substr(prefix.size(), p1 - prefix.size());
        if (iter_str.empty()) return false;
        iterations = std::stoi(iter_str);
    } catch (const std::exception &) {
        return false;
    }
    // An attacker-supplied hash string with iterations=0 would otherwise turn
    // verification into a cheap operation, and a huge value into a denial of
    // service against this process.
    if (iterations <= 0 || iterations > 10 * kPbkdf2Iterations) return false;

    std::vector<unsigned char> salt, expected;
    if (!detail::b64Decode(encoded.substr(p1 + 1, p2 - p1 - 1), salt)) return false;
    if (!detail::b64Decode(encoded.substr(p2 + 1), expected)) return false;
    if (salt.empty() || expected.size() != kPbkdf2HashLen) return false;

    unsigned char actual[kPbkdf2HashLen];
    if (!detail::pbkdf2(plain, salt.data(), salt.size(), iterations, actual,
                        sizeof(actual))) {
        return false;
    }
    // Constant time: a byte-by-byte comparison leaks how long a common prefix
    // is, which is enough to recover a hash one byte at a time given retries.
    return CRYPTO_memcmp(actual, expected.data(), sizeof(actual)) == 0;
}

// True when `encoded` was produced with parameters weaker than the ones in use
// now, so the caller should re-hash and store the result.
//
// This is what makes the cost above raisable in practice. Raising
// kPbkdf2Iterations alone changes nothing for existing accounts -- they keep
// verifying against the value they were created with, forever, because nobody
// knows their password except during a successful login. That moment is the
// only opportunity to upgrade them, and taking it is the difference between a
// cost setting and a cost setting that is actually in force.
//
// Returns false for anything unparseable: a value that cannot be read cannot be
// meaningfully upgraded, and verifyPassword has already refused it anyway.
inline bool passwordNeedsRehash(const std::string &encoded,
                                int iterations = kPbkdf2Iterations) {
    const std::string prefix = "pbkdf2-sha256$";
    if (encoded.compare(0, prefix.size(), prefix) != 0) {
        // A different algorithm entirely: it should be migrated, and the only
        // way is to re-hash.
        return true;
    }
    const size_t p1 = encoded.find('$', prefix.size());
    if (p1 == std::string::npos) return false;
    try {
        return std::stoi(encoded.substr(prefix.size(), p1 - prefix.size())) < iterations;
    } catch (const std::exception &) {
        return false;
    }
}

}  // namespace chat_im
