#pragma once
// A scriptable stand-in for the real recognition client.
//
// It exists so the whole service -- validation, throttling, error mapping,
// response shaping -- can be exercised with zero network calls and zero cost,
// and so failure modes that are nearly impossible to trigger on demand against
// a live vendor (rate limiting, expired credentials, silence, timeouts) become
// one line of setup each.
//
// Thread safe: the concurrency tests drive it from many threads at once.
#include <chrono>
#include <deque>
#include <mutex>
#include <thread>
#include "asr_client.hpp"

namespace chat_im {

class FakeAsrClient : public IAsrClient {
public:
    using ptr = std::shared_ptr<FakeAsrClient>;

    AsrOutcome Recognize(const AsrRequest &req) override {
        AsrOutcome outcome;
        {
            std::lock_guard<std::mutex> lk(_mu);
            ++_calls;
            _last_request = req;
            if (!_scripted.empty()) {
                outcome = _scripted.front();
                // The last scripted outcome sticks, so a test can say "from now
                // on always fail" without queueing an unknown number of copies.
                if (_scripted.size() > 1) _scripted.pop_front();
            } else {
                outcome = AsrOutcome::Ok(_default_text, "fake-sn");
            }
        }
        // Held outside the lock so concurrent callers actually overlap.
        if (_latency.count() > 0) std::this_thread::sleep_for(_latency);
        return outcome;
    }

    bool WarmUp() override {
        std::lock_guard<std::mutex> lk(_mu);
        ++_warmups;
        return _warmup_ok;
    }

    // ------------------------------------------------------------- scripting
    void PushOutcome(const AsrOutcome &o) {
        std::lock_guard<std::mutex> lk(_mu);
        _scripted.push_back(o);
    }
    void SetDefaultText(std::string text) {
        std::lock_guard<std::mutex> lk(_mu);
        _default_text = std::move(text);
    }
    void SetLatency(std::chrono::milliseconds d) { _latency = d; }
    void SetWarmUpResult(bool ok) { _warmup_ok = ok; }

    // ------------------------------------------------------------ inspection
    int calls() const {
        std::lock_guard<std::mutex> lk(_mu);
        return _calls;
    }
    int warmups() const {
        std::lock_guard<std::mutex> lk(_mu);
        return _warmups;
    }
    AsrRequest last_request() const {
        std::lock_guard<std::mutex> lk(_mu);
        return _last_request;
    }
    void Reset() {
        std::lock_guard<std::mutex> lk(_mu);
        _calls = 0;
        _warmups = 0;
        _scripted.clear();
        _last_request = AsrRequest{};
    }

private:
    mutable std::mutex     _mu;
    std::deque<AsrOutcome> _scripted;
    std::string            _default_text = "hello world";
    AsrRequest             _last_request;
    int                    _calls = 0;
    int                    _warmups = 0;
    bool                   _warmup_ok = true;
    std::chrono::milliseconds _latency{0};
};

}  // namespace chat_im
