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
#include <functional>
#include <memory>
#include <string>
#include "logger.hpp"

namespace chat_im {

// ------------------------------------------------------- service registration
class Registry {
public:
    using ptr = std::shared_ptr<Registry>;

    // ttl is the lease lifetime in seconds. KeepAlive renews it in the
    // background; if this process crashes or exits, renewal stops, the lease
    // expires and etcd deletes the key automatically. That is how "the service
    // went away" gets detected -- a lease doubles as a health check.
    explicit Registry(const std::string &host, int ttl = 3)
        : _client(std::make_shared<etcd::Client>(host)),
          _keepalive(_client->leasekeepalive(ttl).get()),
          _lease_id(_keepalive->Lease()) {}

    ~Registry() {
        if (_keepalive) _keepalive->Cancel();  // RAII: stop renewing on destruction
    }

    // `key` looks like /service/file_service/instance-1,
    // `val` looks like 127.0.0.1:10002.
    bool registry(const std::string &key, const std::string &val) {
        auto resp = _client->put(key, val, _lease_id).get();
        if (resp.is_ok() == false) {
            LOG_ERROR("service registration failed for {}: {}", key, resp.error_message());
            return false;
        }
        _key = key;
        LOG_INFO("service registered: {} -> {}", key, val);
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
        if (_key.empty()) return true;
        const std::string key = _key;
        _key.clear();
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
    // Declaration order IS initialization order: _keepalive depends on _client
    // and _lease_id depends on _keepalive, so reordering these members would
    // read from an uninitialized one.
    std::shared_ptr<etcd::Client> _client;
    std::shared_ptr<etcd::KeepAlive> _keepalive;
    int64_t _lease_id;
    std::string _key;  // what to withdraw on a planned shutdown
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
