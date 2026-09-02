#pragma once
// Protects the upstream quota. Wraps ANY IAsrClient.
//
// Why a decorator instead of putting this inside the real client: the throttle
// itself has to be testable, and testing a throttle by actually saturating a
// metered third-party API is not an option. Wrapping a fake gives a test that
// is free, deterministic and fast. The shape of this class was chosen by that
// requirement, not by a wish to use a pattern.
//
// Why TWO gates and not one -- Little's Law: in-flight ~= QPS x latency. Pin
// only one of them and the other drifts with upstream latency:
//   * semaphore of 4 alone, with 300ms calls -> ~13 QPS
//   * 4 tokens/s alone, with 5s calls        -> 20 requests in flight
// The upstream publishes a single number ("5") without saying which dimension
// it means, so both are bounded and the question never has to be answered.
//
// Why reject instead of queue: queuing converts a rejection into a timeout. The
// user waits ten seconds to be told no instead of a fraction of a second, the
// queue holds memory, and everything in it stampedes the moment the upstream
// recovers. Failing fast propagates backpressure honestly.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include "asr_client.hpp"
#include "logger.hpp"

namespace chat_im {

// Bounds the RATE of outgoing calls. Refill is computed lazily on access, so no
// background thread is needed.
class TokenBucket {
public:
    TokenBucket(double qps, double burst)
        : _qps(qps), _capacity(burst), _tokens(burst),
          _last(std::chrono::steady_clock::now()) {}

    bool TryTake() {
        std::lock_guard<std::mutex> lk(_mu);
        _refill();
        if (_tokens < 1.0) return false;
        _tokens -= 1.0;
        return true;
    }

    // Milliseconds until a token is available. The bucket knows this exactly,
    // which is strictly better than making the caller guess a backoff.
    int32_t NextTokenInMs() {
        std::lock_guard<std::mutex> lk(_mu);
        _refill();
        if (_tokens >= 1.0) return 0;
        if (_qps <= 0.0) return -1;  // never
        return static_cast<int32_t>(std::ceil((1.0 - _tokens) / _qps * 1000.0));
    }

private:
    void _refill() {
        const auto now = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>(now - _last).count();
        _tokens = std::min(_capacity, _tokens + elapsed * _qps);
        _last = now;
    }

    std::mutex _mu;
    double     _qps;
    double     _capacity;
    double     _tokens;
    std::chrono::steady_clock::time_point _last;
};

// Bounds the number of calls IN FLIGHT. Try-acquire only -- nothing ever waits,
// so no condition variable is needed and a plain atomic suffices.
class InflightGuard {
public:
    InflightGuard(std::atomic<int> &counter, int limit) : _counter(counter) {
        int cur = _counter.load(std::memory_order_relaxed);
        while (cur < limit) {
            if (_counter.compare_exchange_weak(cur, cur + 1, std::memory_order_acq_rel,
                                               std::memory_order_relaxed)) {
                _acquired = true;
                return;
            }
        }
    }
    ~InflightGuard() {
        if (_acquired) _counter.fetch_sub(1, std::memory_order_acq_rel);
    }
    InflightGuard(const InflightGuard &) = delete;
    InflightGuard &operator=(const InflightGuard &) = delete;

    bool acquired() const { return _acquired; }

private:
    std::atomic<int> &_counter;
    bool _acquired = false;
};

class ThrottledAsrClient : public IAsrClient {
public:
    using ptr = std::shared_ptr<ThrottledAsrClient>;

    ThrottledAsrClient(IAsrClient::ptr inner, int max_inflight, double qps)
        : _inner(std::move(inner)), _max_inflight(max_inflight), _bucket(qps, qps) {}

    AsrOutcome Recognize(const AsrRequest &req) override {
        // ORDER MATTERS. The semaphore is released automatically by the guard's
        // destructor, a consumed token is gone for good. Taking the token first
        // would leak one on every request the semaphore then rejects, and under
        // load those leaks compound until the effective rate collapses far
        // below the configured one. Reversible gate first, irreversible last.
        InflightGuard guard(_inflight, _max_inflight);
        if (!guard.acquired()) {
            return _reject(req, "too many concurrent recognition requests");
        }
        if (!_bucket.TryTake()) {
            return _reject(req, "recognition request rate limit reached");
        }
        return _inner->Recognize(req);
    }

    bool WarmUp() override { return _inner->WarmUp(); }

    // Rejections are a tuning signal in BOTH directions: many local rejections
    // while the upstream never complains means the gate is too tight and quota
    // is being wasted; upstream rate-limit errors mean it is too loose (or the
    // instance count changed).
    int64_t rejected() const { return _rejected.load(std::memory_order_relaxed); }

private:
    AsrOutcome _reject(const AsrRequest &req, const char *why) {
        _rejected.fetch_add(1, std::memory_order_relaxed);
        AsrOutcome o = AsrOutcome::Fail(UPSTREAM_RATE_LIMITED, why);
        o.retry_after_ms = _bucket.NextTokenInMs();
        LOG_WARN("{} throttled: {} (inflight={}/{}, total rejected={})", req.request_id, why,
                 _inflight.load(std::memory_order_relaxed), _max_inflight, rejected());
        return o;
    }

    IAsrClient::ptr      _inner;
    std::atomic<int>     _inflight{0};
    int                  _max_inflight;
    TokenBucket          _bucket;
    std::atomic<int64_t> _rejected{0};
};

}  // namespace chat_im
