#pragma once
// Assembly and lifecycle for the friend service.
//
//   FriendServiceImpl    business logic                      -- friend_service.hpp
//   FriendServer         owns the parts, runs and stops the process  -- here
//   FriendServerBuilder  step-by-step assembly + ordering rules      -- here
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include <brpc/server.h>

#include "friend_service.hpp"

#include "channel.hpp"
#include "etcd.hpp"
#include "logger.hpp"
#include "mysql.hpp"

namespace chat_im {

class FriendServer {
public:
    using ptr = std::shared_ptr<FriendServer>;

    FriendServer(const Registry::ptr &reg_client, const Discovery::ptr &discovery,
                 const ServiceManager::ptr &channels,
                 const std::shared_ptr<brpc::Server> &rpc, int shutdown_grace_ms)
        : _reg_client(reg_client), _discovery(discovery), _channels(channels),
          _rpc_server(rpc), _shutdown_grace_ms(shutdown_grace_ms) {}

    ~FriendServer() { shutdown(); }

    void start() {
        // Not RunUntilAskedToQuit(): the shutdown below has an ORDER, and that
        // call returns only once brpc has already stopped serving.
        while (brpc::IsAskedToQuit() == false) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        LOG_INFO("shutdown requested");
        shutdown();
    }

    // Idempotent, and called from both start() and the destructor: a shutdown
    // path that only runs on the happy path is not a shutdown path.
    void shutdown() {
        if (_stopped.exchange(true)) return;

        // Withdraw from etcd FIRST, then keep serving for a moment.
        //
        // Callers learn about the departure by watching etcd, which takes time
        // to propagate. Stopping the port first would refuse every request
        // routed in that window; this way watchers see the instance leave while
        // it is still answering normally. Waiting for the lease to expire
        // instead costs the whole TTL.
        if (_reg_client) _reg_client->unregister();
        if (_shutdown_grace_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(_shutdown_grace_ms));
        }

        if (_rpc_server) {
            _rpc_server->Stop(0);
            _rpc_server->Join();
        }
        LOG_INFO("friend service stopped");
    }

private:
    // Both etcd clients must live as long as the process. Destroying the Registry
    // stops lease renewal and the registration expires; destroying Discovery
    // stops the watcher that keeps _channels current, after which this service
    // would keep calling instances that have gone.
    Registry::ptr       _reg_client;
    Discovery::ptr      _discovery;
    ServiceManager::ptr _channels;
    std::shared_ptr<brpc::Server> _rpc_server;
    int               _shutdown_grace_ms;
    std::atomic<bool> _stopped{false};
};

class FriendServerBuilder {
public:
    // ── Startup gates, graded by what the dependency actually costs ─────────
    //
    // MySQL   -- refuse to start. It holds all four of this service's tables,
    //            and every read here fails CLOSED, so an instance that cannot
    //            reach it would register itself as healthy and then answer "you
    //            are not a member" and "no such friend request" to everyone.
    //
    // user    -- NO gate, even though not one request can be served without it
    //            (every handler resolves a session through it).
    //
    //            ★ This looks inconsistent and is deliberate. Discovery is
    //            eventually consistent: at boot the user service may simply not
    //            have been seen yet. Refusing to start would turn a few seconds
    //            of ordering into a crash loop, and would make deployment order
    //            a hard constraint between two services -- exactly the coupling
    //            microservices are meant to avoid. Instead every request fails
    //            with "temporarily unavailable" until it appears, which is the
    //            truth, and the breaker keeps that cheap.
    //
    // message -- no gate. Previews are decoration; the conversation list is
    //            returned without them.

    void make_mysql_object(const std::string &user, const std::string &pswd,
                           const std::string &host, const std::string &db, int port,
                           int pool_count, const std::string &charset) {
        _db = ODBFactory::create(user, pswd, host, db, port, pool_count, charset);
        if (!_db) {
            LOG_FATAL("failed to construct the mysql client");
            abort();
        }
        _store = std::make_shared<FriendStore>(_db);
        if (!_store->probe()) {
            LOG_FATAL("mysql is unreachable or the friend schema is missing; "
                      "refusing to start");
            abort();
        }
    }

    // Service discovery for the two upstreams, plus the breaker settings that
    // protect calls to them.
    void make_discovery_object(const std::string &reg_host, const std::string &base_service,
                              const std::string &user_service,
                              const std::string &message_service,
                              int breaker_threshold, long long breaker_cooldown_ms) {
        _channels = std::make_shared<ServiceManager>();
        // Only declared services get channels built: there is no reason to hold
        // connections to services this one never calls.
        _channels->declared(user_service);
        _channels->declared(message_service);

        auto online = [this](const std::string &name, const std::string &host) {
            _channels->onServiceOnline(name, host);
        };
        auto offline = [this](const std::string &name, const std::string &host) {
            _channels->onServiceOffline(name, host);
        };
        // Discovery's constructor performs a synchronous listing first, so by the
        // time it returns the channels for anything already registered exist --
        // the first request does not have to lose a race with the watcher.
        _discovery = std::make_shared<Discovery>(reg_host, base_service, online, offline);

        _users = std::make_shared<UserClient>(_channels, user_service, breaker_threshold,
                                             breaker_cooldown_ms);
        _messages = std::make_shared<MessageClient>(_channels, message_service,
                                                    breaker_threshold, breaker_cooldown_ms);
    }

    void make_rpc_server(uint16_t port, int32_t idle_timeout, uint8_t num_threads) {
        if (!_store) {
            LOG_FATAL("make_mysql_object must be called before make_rpc_server");
            abort();
        }
        if (!_users || !_messages) {
            LOG_FATAL("make_discovery_object must be called before make_rpc_server");
            abort();
        }

        _rpc_server = std::make_shared<brpc::Server>();
        _service = new FriendServiceImpl(_store, _users, _messages);
        if (_rpc_server->AddService(_service,
                                    brpc::ServiceOwnership::SERVER_OWNS_SERVICE) == -1) {
            LOG_FATAL("failed to register the friend service");
            abort();
        }
        brpc::ServerOptions options;
        options.idle_timeout_sec = idle_timeout;
        options.num_threads      = num_threads;
        if (_rpc_server->Start(port, &options) == -1) {
            LOG_FATAL("failed to start the rpc server on port {}", port);
            abort();
        }
        LOG_INFO("rpc server listening on {}", port);
    }

    // Always last: registering before the port is open would advertise an
    // instance that cannot yet answer.
    void make_reg_object(const std::string &reg_host, const std::string &service_name,
                         const std::string &access_host) {
        if (!_rpc_server) {
            LOG_FATAL("make_rpc_server must be called before make_reg_object");
            abort();
        }
        _reg_client = std::make_shared<Registry>(reg_host);
        if (!_reg_client->registry(service_name, access_host)) {
            LOG_FATAL("failed to register {} at {}", service_name, access_host);
            abort();
        }
    }

    FriendServer::ptr build(int shutdown_grace_ms) {
        if (!_rpc_server) { LOG_FATAL("rpc server was never built"); abort(); }
        if (!_discovery)  { LOG_FATAL("service discovery was never built"); abort(); }
        if (!_reg_client) { LOG_FATAL("registry client was never built"); abort(); }
        return std::make_shared<FriendServer>(_reg_client, _discovery, _channels,
                                              _rpc_server, shutdown_grace_ms);
    }

private:
    std::shared_ptr<odb::core::database> _db;
    FriendStore::ptr    _store;
    ServiceManager::ptr _channels;
    Discovery::ptr      _discovery;
    UserClient::ptr     _users;
    MessageClient::ptr  _messages;
    FriendServiceImpl  *_service = nullptr;  // owned by _rpc_server
    std::shared_ptr<brpc::Server> _rpc_server;
    Registry::ptr       _reg_client;
};

}  // namespace chat_im
