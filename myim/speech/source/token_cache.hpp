#pragma once
// Credential cache with single-flight refresh.
//
// This exists because the vendor SDK's own token handling is broken in three
// ways at once (see third/README.md): its expiry check is dead code so a
// process never refreshes, the expiry field is read uninitialized, and every
// access is unsynchronized. The SDK is vendored verbatim and never patched, so
// the fix lives here instead -- all token access is funnelled through this
// class, which serializes it and drives refresh off an upstream signal rather
// than a local clock.
//
// Kept free of any SDK dependency (it takes a fetch callback) so the logic that
// matters -- refresh exactly once under concurrency, retry exactly once -- can
// be unit tested without a network or an account.
#include <functional>
#include <mutex>
#include <string>

namespace chat_im {

class TokenCache {
public:
    // `fetch` performs the actual (blocking) credential request. It is always
    // invoked with the lock held, so it never runs concurrently with itself.
    explicit TokenCache(std::function<std::string()> fetch) : _fetch(std::move(fetch)) {}

    // Returns a COPY. Callers must never hold a reference into the cache: the
    // whole point is that no request thread touches the shared string while
    // another one replaces it.
    std::string Get() {
        std::lock_guard<std::mutex> lk(_mu);
        if (_token.empty()) _token = _fetch();
        return _token;
    }

    // Replaces the token, but only if nobody else already did.
    //
    // `stale` is the value the caller was using when the upstream rejected it.
    // Under load every in-flight request gets rejected at once; without this
    // check each of them would fetch a new credential, producing a stampede of
    // identical requests. Comparing against the value we set out with is the
    // classic double-checked pattern: the first thread through refreshes, the
    // rest observe that the token already moved on and simply proceed.
    bool Refresh(const std::string &stale) {
        std::lock_guard<std::mutex> lk(_mu);
        if (!_token.empty() && _token != stale) return true;  // somebody beat us to it
        _token.clear();
        _token = _fetch();
        ++_fetches;
        return !_token.empty();
    }

    // Test/observability hook: how many times the fetch callback actually ran.
    int fetches() const {
        std::lock_guard<std::mutex> lk(_mu);
        return _fetches;
    }

private:
    mutable std::mutex           _mu;
    std::function<std::string()> _fetch;
    std::string                  _token;
    int                          _fetches = 0;
};

// Runs `call`, and if the upstream says the credential is stale, refreshes it
// and calls exactly ONE more time.
//
// "Exactly one" is load-bearing: a second rejection means the configured keys
// are wrong, not that the token expired, and looping on that would hammer the
// credential endpoint forever. Retrying here is also only safe BECAUSE an
// authentication failure means the upstream never processed the request -- the
// same reasoning does not extend to timeouts, which is why those are not
// retried anywhere in this service.
//
// `call(token)` -> reply, `is_auth_failure(reply)` -> bool, `refresh(token)` -> bool.
template <typename CallFn, typename AuthCheckFn, typename RefreshFn, typename TokenFn>
auto CallWithCredentialRetry(TokenFn token, CallFn call, AuthCheckFn is_auth_failure,
                             RefreshFn refresh) -> decltype(call(std::string())) {
    const std::string first_token = token();
    auto reply = call(first_token);
    if (!is_auth_failure(reply)) return reply;
    if (!refresh(first_token)) return reply;
    return call(token());
}

}  // namespace chat_im
