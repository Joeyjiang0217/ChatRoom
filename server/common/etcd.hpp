#pragma once
// Service registration and discovery: a wrapper over etcd-cpp-apiv3.
//   Registry  -- used by service PROVIDERS: writes "service/instance -> host:port"
//                into etcd and keeps the lease alive.
//   Discovery -- used by service CALLERS: pulls the existing node list first,
//                then watches for incremental come-up/go-down events.
// The two halves are duals: a server only needs Registry, a client only needs
// Discovery.
#include <etcd/Client.hpp>
#include <etcd/KeepAlive.hpp>
#include <etcd/Response.hpp>
#include <etcd/Value.hpp>
#include <etcd/Watcher.hpp>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include "logger.hpp"

namespace chat_im {

// Lease lifetime, and how often the keeper re-checks it. The TTL is what bounds
// how long a crashed process keeps being discovered; the verify interval is what
// bounds how long a SILENTLY deregistered but healthy process keeps being
// invisible. The incident that motivated the latter lasted forty-five minutes.
inline constexpr int kLeaseTtlSeconds    = 3;
inline constexpr int kCheckEverySeconds  = 1;
inline constexpr int kVerifyEverySeconds = 10;

// ------------------------------------------------------- service registration
class Registry {
public:
    using ptr = std::shared_ptr<Registry>;

    // ttl is the lease lifetime in seconds. KeepAlive renews it in the
    // background; if this process crashes or exits, renewal stops, the lease
    // expires and etcd deletes the key automatically. That is how "the service
    // went away" gets detected -- a lease doubles as a health check.
    //
    // ── ★★ Why this class has a background thread ─────────────────────────
    //
    // Because the lease also doubles as a way to be REMOVED while perfectly
    // healthy, and the first version of this class had no defence against it.
    //
    // Observed 2026-09-01 on the containerised stack: the message service
    // registered at 15:43:28, served correctly, and at 16:28:55 its key
    // disappeared from etcd. The process had not crashed (zero restarts, no
    // OOM), the port was still listening, so the container health check -- which
    // probes the TCP port -- stayed green, and nothing logged an error. Every
    // caller got 503 "no available instance of /service/message_service" for
    // forty-five minutes until the container was restarted by hand.
    //
    // Two defects made that possible, and both are fixed here:
    //
    //   1. `Client::leasekeepalive(ttl)` returns a KeepAlive with NO error
    //      handler, so when renewal fails the exception is stored and silently
    //      dropped. etcd deletes the key one TTL later. We now pass a handler.
    //
    //   2. Nothing ever re-registered. A registration was treated as a
    //      one-shot event at startup, so any transient loss was permanent. It
    //      is now an invariant this class maintains for its whole lifetime.
    //
    // ⚠️ The handler alone is not enough, and that is the important part. We
    // have no evidence the library reported anything at all in the incident
    // above -- no handler was installed, so nothing could have been logged
    // either way. A fix that only listens for a reported failure would be
    // trusting the very thing that just failed silently. So the loop below also
    // ASKS ETCD, periodically, whether the key is still there, and re-asserts
    // it when the answer is not a clear yes. Re-asserting is a `put` with the
    // current lease: idempotent when all is well, self-healing when it is not.
    //
    // ★ The one trace the incident did leave is worth remembering: the process
    // logged "service offline" for its OWN key, because its Discovery watcher
    // saw the deletion. It had the information and did nothing with it.
    explicit Registry(const std::string &host, int ttl = kLeaseTtlSeconds)
        : _host(host), _ttl(ttl > 0 ? ttl : kLeaseTtlSeconds),
          _client(std::make_shared<etcd::Client>(host)) {
        // Throws if etcd cannot be reached, exactly as the original did: a
        // service that cannot register has no business reporting a clean start.
        _newLease();
    }

    ~Registry() {
        // Order matters. Stopping the loop first means the handler and the
        // repair path become no-ops before anything they touch is torn down.
        _stop.store(true);
        _cv.notify_all();
        if (_keeper.joinable()) _keeper.join();
        std::lock_guard<std::mutex> lk(_mtx);
        if (_keepalive) _keepalive->Cancel();  // RAII: stop renewing on destruction
    }

    // `key` looks like /service/file_service/instance-1,
    // `val` looks like 127.0.0.1:10002.
    //
    // Also starts the keeper thread, which from here on treats "this key exists
    // in etcd with this value" as an invariant to maintain rather than a fact
    // established once.
    bool registry(const std::string &key, const std::string &val) {
        {
            std::lock_guard<std::mutex> lk(_mtx);
            _key = key;
            _val = val;
        }
        if (_put() == false) {
            std::lock_guard<std::mutex> lk(_mtx);
            _key.clear();
            return false;
        }
        LOG_INFO("service registered: {} -> {}", key, val);
        if (_keeper.joinable() == false) {
            _keeper = std::thread([this] { _keeperLoop(); });
        }
        return true;
    }

    // Withdraw the registration explicitly, for a planned shutdown.
    //
    // The lease already handles the UNplanned case: stop renewing and etcd
    // removes the key within the TTL. But a TTL is a detection delay, and
    // during it callers keep discovering an instance that is going away. When
    // the shutdown is deliberate there is no reason to make anyone wait for a
    // timeout to learn something we already know -- deleting the key is
    // instantaneous, and every watcher hears about it in one round trip.
    //
    // Idempotent, and safe to call on a Registry that never registered.
    bool unregister() {
        // ⚠️ Stop the keeper BEFORE deleting the key, or it races us and puts
        // back the registration we are trying to withdraw.
        _stop.store(true);
        _cv.notify_all();
        if (_keeper.joinable()) _keeper.join();

        std::string key;
        {
            std::lock_guard<std::mutex> lk(_mtx);
            if (_key.empty()) return true;
            key = _key;
            _key.clear();
        }
        try {
            auto resp = _client->rm(key).get();
            if (resp.is_ok() == false) {
                // Worth a log, not worth failing a shutdown over: the lease
                // expiring is a perfectly good fallback.
                LOG_WARN("could not withdraw {} from etcd: {}", key, resp.error_message());
                return false;
            }
        } catch (const std::exception &e) {
            LOG_WARN("could not withdraw {} from etcd: {}", key, e.what());
            return false;
        }
        LOG_INFO("service withdrawn: {}", key);
        return true;
    }

private:
    // Grant a fresh lease and start renewing it, WITH an error handler.
    void _newLease() {
        auto ka = std::make_shared<etcd::KeepAlive>(
            *_client,
            [this](std::exception_ptr eptr) { _onRenewalFailed(eptr); },
            _ttl);
        std::lock_guard<std::mutex> lk(_mtx);
        _keepalive = ka;
        _lease_id = ka->Lease();
    }

    // Called by the library, on ITS thread, when renewal fails. Must not throw
    // and must not block: all it does is record the fact and wake the keeper.
    void _onRenewalFailed(std::exception_ptr eptr) {
        if (_stop.load()) return;
        std::string what = "no detail";
        try {
            if (eptr) std::rethrow_exception(eptr);
        } catch (const std::exception &e) {
            what = e.what();
        } catch (...) {
        }
        int64_t lease;
        {
            // _lease_id is rewritten by _newLease() on another thread; reading
            // it unlocked would be a race even though it only feeds a log line.
            std::lock_guard<std::mutex> lk(_mtx);
            lease = _lease_id;
        }
        LOG_ERROR("etcd lease renewal failed (lease {}): {}; re-registering", lease, what);
        _lost.store(true);
        _cv.notify_all();
    }

    // Write the key with the current lease. Idempotent.
    bool _put() {
        std::string key, val;
        int64_t lease;
        {
            std::lock_guard<std::mutex> lk(_mtx);
            key = _key;
            val = _val;
            lease = _lease_id;
        }
        if (key.empty()) return true;
        try {
            auto resp = _client->put(key, val, lease).get();
            if (resp.is_ok() == false) {
                LOG_ERROR("service registration failed for {}: {}", key, resp.error_message());
                return false;
            }
        } catch (const std::exception &e) {
            LOG_ERROR("service registration failed for {}: {}", key, e.what());
            return false;
        }
        return true;
    }

    // Re-establish the registration: try the existing lease first, and only
    // grant a new one if that fails -- a deleted key under a live lease is the
    // cheaper and more common case.
    void _reassert() {
        if (_put()) {
            _lost.store(false);
            return;
        }
        try {
            _newLease();
        } catch (const std::exception &e) {
            LOG_ERROR("could not obtain a new etcd lease: {}; will retry", e.what());
            return;  // stay lost; the loop will come back
        }
        if (_put()) {
            std::string key;
            int64_t lease;
            {
                std::lock_guard<std::mutex> lk(_mtx);
                key = _key;
                lease = _lease_id;
            }
            LOG_WARN("re-registered {} under a new lease {}", key, lease);
            _lost.store(false);
        }
    }

    // Is the key still in etcd with our value? Anything other than a clear
    // "yes" returns false, because the caller's response to false is to
    // re-assert -- and re-asserting when it was not necessary costs one small
    // write, while failing to re-assert when it was costs a silent outage.
    bool _confirmed() {
        std::string key, val;
        {
            std::lock_guard<std::mutex> lk(_mtx);
            key = _key;
            val = _val;
        }
        if (key.empty()) return true;
        try {
            auto resp = _client->get(key).get();
            if (resp.is_ok() == false) return false;
            return resp.value().as_string() == val;
        } catch (const std::exception &) {
            return false;
        }
    }

    void _keeperLoop() {
        int elapsed = 0;
        while (_stop.load() == false) {
            {
                std::unique_lock<std::mutex> lk(_cv_mtx);
                _cv.wait_for(lk, std::chrono::seconds(kCheckEverySeconds),
                             [this] { return _stop.load() || _lost.load(); });
            }
            if (_stop.load()) break;
            elapsed += kCheckEverySeconds;

            bool lost = _lost.load();

            // (a) Cheap and local: does the library itself know renewal broke?
            // Check() rethrows the stored async exception, if there is one.
            if (lost == false) {
                std::shared_ptr<etcd::KeepAlive> ka;
                {
                    std::lock_guard<std::mutex> lk(_mtx);
                    ka = _keepalive;
                }
                try {
                    if (ka) ka->Check();
                } catch (const std::exception &e) {
                    LOG_ERROR("etcd keep-alive is no longer valid: {}; re-registering", e.what());
                    lost = true;
                } catch (...) {
                    LOG_ERROR("etcd keep-alive is no longer valid; re-registering");
                    lost = true;
                }
            }

            // (b) Authoritative, and the part that actually closes the hole:
            // ask etcd whether the key is still there.
            if (lost == false && elapsed >= kVerifyEverySeconds) {
                elapsed = 0;
                if (_confirmed() == false) {
                    std::string key;
                    {
                        std::lock_guard<std::mutex> lk(_mtx);
                        key = _key;
                    }
                    LOG_ERROR("registration for {} is gone from etcd; re-registering", key);
                    lost = true;
                }
            }

            if (lost && _stop.load() == false) _reassert();
        }
    }

    std::string _host;
    int _ttl;
    // Declaration order IS initialization order: _keepalive depends on _client,
    // so reordering these members would read from an uninitialized one.
    std::shared_ptr<etcd::Client> _client;
    std::shared_ptr<etcd::KeepAlive> _keepalive;  // guarded by _mtx
    int64_t _lease_id = 0;
    std::string _key;  // what to maintain, and what to withdraw on shutdown
    std::string _val;

    std::mutex _mtx;  // guards _keepalive / _lease_id / _key / _val
    std::mutex _cv_mtx;
    std::condition_variable _cv;
    std::atomic<bool> _lost{false};
    std::atomic<bool> _stop{false};
    std::thread _keeper;
};

// ----------------------------------------------------------- service discovery
class Discovery {
public:
    using ptr = std::shared_ptr<Discovery>;
    // Callback arguments are (key, value), i.e. (instance path, host:port).
    using NotifyCallback = std::function<void(std::string, std::string)>;

    Discovery(const std::string &host, const std::string &basedir,
              const NotifyCallback &put_cb, const NotifyCallback &del_cb)
        : _client(std::make_shared<etcd::Client>(host)), _put_cb(put_cb), _del_cb(del_cb) {
        // Step 1: full pull. Services may have registered BEFORE this client
        // started; watching only for increments would miss those nodes.
        auto resp = _client->ls(basedir).get();
        if (resp.is_ok() == false) {
            LOG_ERROR("failed to list services: {}", resp.error_message());
        } else {
            for (size_t i = 0; i < resp.keys().size(); ++i) {
                if (_put_cb) _put_cb(resp.key(i), resp.value(i).as_string());
            }
        }
        // Step 2: watch for increments. Later come-up/go-down events arrive via
        // the watcher callback (recursive = true watches the whole subtree).
        _watcher = std::make_shared<etcd::Watcher>(
            *_client.get(), basedir,
            std::bind(&Discovery::_onEvent, this, std::placeholders::_1), true);
    }

    ~Discovery() {
        if (_watcher) {
            _watcher->Cancel();
            // Drain the watch task after cancelling. Without the Wait() the
            // library tears the stream down while it is still in flight and
            // reports that the watcher "does not exit normally".
            _watcher->Wait();
        }
    }

private:
    // This callback runs on the etcd client's BACKGROUND thread, not on a
    // business thread -- so any shared state it mutates must be lock protected
    // (see the mutex in channel.hpp).
    void _onEvent(const etcd::Response &resp) {
        if (resp.is_ok() == false) {
            LOG_ERROR("received a failed watch event: {}", resp.error_message());
            return;
        }
        for (const auto &ev : resp.events()) {
            if (ev.event_type() == etcd::Event::EventType::PUT) {
                if (_put_cb) _put_cb(ev.kv().key(), ev.kv().as_string());
                LOG_DEBUG("service online: {} - {}", ev.kv().key(), ev.kv().as_string());
            } else if (ev.event_type() == etcd::Event::EventType::DELETE_) {
                if (_del_cb) _del_cb(ev.prev_kv().key(), ev.prev_kv().as_string());
                LOG_DEBUG("service offline: {} - {}", ev.prev_kv().key(),
                          ev.prev_kv().as_string());
            }
        }
    }

    std::shared_ptr<etcd::Client> _client;
    NotifyCallback _put_cb;
    NotifyCallback _del_cb;
    std::shared_ptr<etcd::Watcher> _watcher;
};

}  // namespace chat_im
