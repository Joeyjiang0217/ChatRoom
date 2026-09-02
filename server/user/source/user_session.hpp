#pragma once
// Session storage and SMS throttling, both in Redis.
//
// ── Key space ──────────────────────────────────────────────────────────────
//
//   sess:<ssid>        -> user_id     the session itself
//   uses:<uid>         -> ssid        which session that user currently holds
//   smsreq:<phone>     -> counter     codes requested in the current window
//
// Every key is prefixed and every key expires. The reference does neither: its
// three key kinds (session, login flag, verification code) share one unprefixed
// namespace in one database, so a session id colliding with a code id lets a
// four-digit code overwrite a live session -- and a stray five-minute TTL
// arrive with it. Prefixes make the three spaces disjoint by construction and
// make it possible to see what is in there.
//
// ── Why the new login evicts the old one ───────────────────────────────────
//
// The reference answers "already logged in elsewhere" and refuses the new
// login, using a flag with no expiry that is cleared only by a websocket close
// handler in the GATEWAY. Any path that does not reach that handler -- an app
// killed before the socket opens, a gateway crash, a rolling deploy -- leaves
// the flag set forever, and the user can never log in again from anywhere. A
// manual DEL in Redis is the only repair.
//
// Evicting instead makes the failure impossible rather than shorter: login
// always succeeds, and the previous device is signed out. That is also what
// users of single-session chat apps already expect.
#include <memory>
#include <string>

#include "logger.hpp"
#include "redis.hpp"

namespace chat_im {

class SessionStore {
public:
    using ptr = std::shared_ptr<SessionStore>;

    SessionStore(std::shared_ptr<sw::redis::Redis> redis, int ttl_seconds)
        : _redis(std::move(redis)), _ttl(ttl_seconds) {}

    // Issues `ssid` for `uid`, atomically dropping whatever session that user
    // held before. Returns false if the store could not be updated, in which
    // case the caller must fail the login rather than hand out a session that
    // may not be resolvable.
    //
    // A script rather than a sequence of commands: between reading the old
    // session id and replacing it, a second concurrent login would otherwise
    // interleave and leave one live session with no owner record, so a third
    // device could then log in too and the single-session property would decay
    // silently. Redis runs a script to completion with nothing in between.
    //
    // ⚠️ Not Redis Cluster safe: the script derives `sess:<old>` from a value it
    // read rather than receiving it as a key, so the cluster client cannot know
    // which slot it touches. Single-node deployment only; a cluster would need
    // the session keys hash-tagged by user id.
    bool issue(const std::string &uid, const std::string &ssid) {
        static const char *kScript = R"LUA(
            local prev = redis.call('GET', KEYS[1])
            if prev then redis.call('DEL', 'sess:' .. prev) end
            redis.call('SET', KEYS[1], ARGV[1], 'EX', ARGV[2])
            redis.call('SET', 'sess:' .. ARGV[1], ARGV[3], 'EX', ARGV[2])
            return 1
        )LUA";
        return redisTry(
            [&] {
                _redis->eval<long long>(kScript, {userKey(uid)},
                                        {ssid, std::to_string(_ttl), uid});
                return true;
            },
            "issue session for " + uid);
    }

    // Resolves a session to a user id, or "" when the session is unknown or
    // expired.
    //
    // Also extends the lifetime, but only once the session is past half its
    // TTL. Refreshing on every call would mean a write on the hottest read path
    // in the system; never refreshing would sign users out mid-conversation.
    std::string resolve(const std::string &ssid) {
        static const char *kScript = R"LUA(
            local uid = redis.call('GET', KEYS[1])
            if not uid then return false end
            local ttl = redis.call('TTL', KEYS[1])
            if ttl > 0 and ttl < tonumber(ARGV[1]) / 2 then
                redis.call('EXPIRE', KEYS[1], ARGV[1])
                redis.call('EXPIRE', 'uses:' .. uid, ARGV[1])
            end
            return uid
        )LUA";
        std::string uid;
        const bool ok = redisTry(
            [&] {
                auto v = _redis->eval<sw::redis::OptionalString>(
                    kScript, {sessionKey(ssid)}, {std::to_string(_ttl)});
                if (v) uid = *v;
                return true;
            },
            "resolve session");
        // Fail CLOSED. An unreachable Redis must deny every request, not
        // authenticate them: the alternative turns an outage into an
        // authentication bypass.
        if (!ok) return "";
        return uid;
    }

    // Idempotent: revoking an unknown or already-expired session succeeds.
    // Logging out twice, or after a session expired on its own, is not an error
    // and must not be reported as one.
    //
    // The owner record is cleared only if it still points at THIS session --
    // otherwise logging out a stale device would sign out the current one.
    bool revoke(const std::string &ssid) {
        static const char *kScript = R"LUA(
            local uid = redis.call('GET', KEYS[1])
            if not uid then return 0 end
            redis.call('DEL', KEYS[1])
            if redis.call('GET', 'uses:' .. uid) == ARGV[1] then
                redis.call('DEL', 'uses:' .. uid)
            end
            return 1
        )LUA";
        return redisTry(
            [&] {
                _redis->eval<long long>(kScript, {sessionKey(ssid)}, {ssid});
                return true;
            },
            "revoke session");
    }

    bool probe() {
        return redisTry([&] { _redis->ping(); return true; }, "probe");
    }

private:
    static std::string sessionKey(const std::string &ssid) { return "sess:" + ssid; }
    static std::string userKey(const std::string &uid) { return "uses:" + uid; }

    std::shared_ptr<sw::redis::Redis> _redis;
    int _ttl;
};

// Caps how many codes may be requested for one phone number per window.
//
// The provider throttles too, but by the time it does the message has been sent
// and paid for, and its refusal is indistinguishable from a delivery failure.
// Refusing here costs nothing and gives the caller an answer that names the
// actual reason. Without it, GetPhoneVerifyCode is an endpoint that spends
// money on demand for anyone who can reach it.
class SmsRateLimiter {
public:
    using ptr = std::shared_ptr<SmsRateLimiter>;

    SmsRateLimiter(std::shared_ptr<sw::redis::Redis> redis, int max_per_window,
                   int window_seconds)
        : _redis(std::move(redis)), _max(max_per_window), _window(window_seconds) {}

    // INCR and EXPIRE together, because two round trips can interleave such
    // that the key is incremented but never given a TTL -- after which the
    // counter is permanent and that phone number can never request a code
    // again.
    bool allow(const std::string &phone) {
        static const char *kScript = R"LUA(
            local n = redis.call('INCR', KEYS[1])
            if n == 1 then redis.call('EXPIRE', KEYS[1], ARGV[1]) end
            if n > tonumber(ARGV[2]) then return 0 end
            return 1
        )LUA";
        long long allowed = 0;
        const bool ok = redisTry(
            [&] {
                allowed = _redis->eval<long long>(
                    kScript, {"smsreq:" + phone},
                    {std::to_string(_window), std::to_string(_max)});
                return true;
            },
            "sms rate limit");
        // Fail closed again, and for a sharper reason than usual: failing open
        // would mean anyone able to disturb Redis can also make this service
        // spend money without limit.
        if (!ok) return false;
        return allowed == 1;
    }

private:
    std::shared_ptr<sw::redis::Redis> _redis;
    int _max;
    int _window;
};

}  // namespace chat_im
