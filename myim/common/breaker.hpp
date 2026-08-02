#pragma once
// A circuit breaker for outbound calls to another service.
//
// The problem it solves is not "the upstream is down" -- nothing here can fix
// that. It is what the CALLER does about it. When a dependency stops answering,
// every request that needs it pays the full connect-and-timeout budget before
// giving up, and those requests are sitting on worker threads. A service whose
// own data is perfectly healthy therefore starts timing out for its own callers
// because it is patiently waiting on someone else -- the outage propagates
// backwards, one thread pool at a time.
//
// A breaker changes the cost of a known-bad dependency from "one timeout" to
// "one atomic read". The failure still happens; it just happens in nanoseconds,
// which leaves the thread free to finish the work that does not need the
// upstream at all.
//
//   Closed    normal. Consecutive failures are counted.
//   Open      the threshold was reached: calls are refused without being made.
//   HalfOpen  the cooldown has elapsed: exactly ONE probe is let through to see
//             whether the upstream came back. Success closes; failure re-opens.
//
// The single probe matters. Letting the whole backlog through the moment the
// cooldown expires is how a recovering service gets knocked over again by the
// stampede that was waiting for it.
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include "logger.hpp"

namespace chat_im {

// Steady, not system: the clock must not jump when NTP corrects the wall clock,
// or a cooldown can end up either instantaneous or effectively infinite.
inline long long steadyNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

class Breaker {
public:
    using ptr = std::shared_ptr<Breaker>;
    // Injectable so the state machine can be tested exhaustively without any
    // test ever sleeping. A cooldown tested by actually waiting for it is a
    // test nobody runs twice.
    using Clock = std::function<long long()>;

    enum class State { Closed, Open, HalfOpen };

    Breaker(std::string name, int failure_threshold, long long cooldown_ms,
            Clock clock = steadyNowMs)
        : _name(std::move(name)), _threshold(failure_threshold),
          _cooldown_ms(cooldown_ms), _clock(std::move(clock)) {}

    // May a call be attempted right now? A caller that gets false must degrade
    // WITHOUT reporting an outcome -- nothing was attempted, so there is nothing
    // to report.
    bool allow() {
        std::lock_guard<std::mutex> lock(_mutex);
        switch (_state) {
            case State::Closed:
                return true;
            case State::Open:
                if (_clock() - _opened_at < _cooldown_ms) return false;
                _state = State::HalfOpen;
                _probe_in_flight = true;
                LOG_INFO("breaker {} half-open: letting one probe through", _name);
                return true;
            case State::HalfOpen:
                // Everyone else keeps failing fast until the probe reports back.
                if (_probe_in_flight) return false;
                _probe_in_flight = true;
                return true;
        }
        return true;
    }

    void onSuccess() {
        std::lock_guard<std::mutex> lock(_mutex);
        _probe_in_flight = false;
        _failures = 0;
        if (_state != State::Closed) {
            LOG_INFO("breaker {} closed: upstream is answering again", _name);
            _state = State::Closed;
        }
    }

    void onFailure() {
        std::lock_guard<std::mutex> lock(_mutex);
        _probe_in_flight = false;
        if (_state == State::HalfOpen) {
            trip();  // the probe failed: still down, start a fresh cooldown
            return;
        }
        // CONSECUTIVE failures, reset by any success. A threshold counted over
        // all time would eventually trip on a service that has merely been
        // running for a long while.
        if (++_failures >= _threshold) trip();
    }

    State state() {
        std::lock_guard<std::mutex> lock(_mutex);
        return _state;
    }

    // For logging and tests only -- never branch on this in business code, since
    // the state can change between reading it and acting on it. allow() is the
    // one call that reads and commits atomically.
    static const char *toString(State s) {
        switch (s) {
            case State::Closed:   return "closed";
            case State::Open:     return "open";
            case State::HalfOpen: return "half-open";
        }
        return "?";
    }

private:
    void trip() {  // caller holds the lock
        _state = State::Open;
        _opened_at = _clock();
        _failures = 0;
        LOG_ERROR("breaker {} open for {}ms: refusing calls instead of waiting on them",
                  _name, _cooldown_ms);
    }

    std::mutex  _mutex;
    std::string _name;
    int         _threshold;
    long long   _cooldown_ms;
    Clock       _clock;

    State     _state = State::Closed;
    int       _failures = 0;
    long long _opened_at = 0;
    bool      _probe_in_flight = false;
};

}  // namespace chat_im
