#pragma once
// Assembly and lifecycle for the gateway.
//
// ── ★ How this differs from every other server in this project ────────────
//
//   1. It is NOT a brpc server. There is no generated service base class to
//      implement, so there is no Impl/Server/Builder triple -- only a Server and
//      a Builder. What it exposes are two client-facing ports.
//   2. It does NOT register itself with etcd. Nothing discovers a gateway: its
//      address is the one address clients are configured with. It is a pure
//      CONSUMER of service discovery, and the withdraw-before-stop dance the
//      other services perform has nothing to withdraw here.
//   3. It is the only stateful process in the set -- the connection registry --
//      and that state is not replicated, which is why the deployment note in
//      notes/microservices/17-gateway-diff.md matters more than it does anywhere else.
//
// ── Startup gates ─────────────────────────────────────────────────────────
//
// There are none, on purpose, and this is the strongest case in the project for
// having none. The gateway depends on six services; refusing to start until all
// six are visible would make it the last thing that can come up and the first
// thing a single missing service takes down. Discovery is eventually consistent:
// a service that is not there yet produces a 503 on the routes that need it,
// while the other twenty-something keep working. A crash loop produces nothing.
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include <brpc/server.h>

#include "channel.hpp"
#include "connection_registry.hpp"
#include "etcd.hpp"
#include "gateway_upstream.hpp"
#include "http_gateway.hpp"
#include "logger.hpp"
#include "ws_gateway.hpp"

namespace chat_im {

class GatewayServer {
public:
    using ptr = std::shared_ptr<GatewayServer>;

    GatewayServer(const Discovery::ptr &discovery, const ServiceManager::ptr &channels,
                  const ConnectionRegistry::ptr &registry, const WsGateway::ptr &ws,
                  const HttpGateway::ptr &http, std::string http_host, int http_port,
                  uint16_t ws_port)
        : _discovery(discovery), _channels(channels), _registry(registry), _ws(ws),
          _http(http), _http_host(std::move(http_host)), _http_port(http_port),
          _ws_port(ws_port) {}

    ~GatewayServer() { shutdown(); }

    void start() {
        // The WebSocket port is opened before the HTTP port. A client that gets
        // an HTTP response telling it something happened, and then finds no
        // socket to receive the event on, has a worse experience than one that
        // connects a socket a moment early.
        _ws->listen(_ws_port);
        _ws_thread = std::thread([this] { _ws->run(); });
        _http_thread = std::thread([this] {
            if (!_http->listen(_http_host, _http_port)) {
                LOG_FATAL("failed to listen on {}:{}", _http_host, _http_port);
                abort();
            }
        });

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

        // HTTP first. New requests stop arriving before the sockets that would
        // carry their notifications are taken away, so no client is left holding
        // a successful response to an event it will never be told about.
        if (_http) _http->stop();
        if (_http_thread.joinable()) _http_thread.join();

        if (_ws) _ws->stop();
        if (_ws_thread.joinable()) _ws_thread.join();

        LOG_INFO("gateway stopped");
    }

private:
    // Discovery must outlive everything that calls through _channels: destroying
    // it stops the watcher, after which the gateway would keep dialling
    // instances that have gone.
    Discovery::ptr          _discovery;
    ServiceManager::ptr     _channels;
    ConnectionRegistry::ptr _registry;
    WsGateway::ptr          _ws;
    HttpGateway::ptr        _http;
    std::string             _http_host;
    int                     _http_port;
    uint16_t                _ws_port;

    std::thread       _ws_thread;
    std::thread       _http_thread;
    std::atomic<bool> _stopped{false};
};

class GatewayServerBuilder {
public:
    struct ServiceNames {
        std::string user;
        std::string friends;
        std::string message;
        std::string transmit;
        std::string file;
        std::string speech;
    };

    // Service discovery for all six, plus the breaker and timeout settings that
    // protect calls to them.
    //
    // ⚠️ Every service gets its OWN breaker. One shared breaker would let a
    // failing speech vendor stop friend requests -- and those two share nothing
    // except living behind the same process.
    void make_discovery_object(const std::string &reg_host, const std::string &base_service,
                               const ServiceNames &names, int breaker_threshold,
                               long long breaker_cooldown_ms, int rpc_timeout_ms,
                               int slow_rpc_timeout_ms) {
        _channels = std::make_shared<ServiceManager>();
        for (const auto &n : {names.user, names.friends, names.message, names.transmit,
                              names.file, names.speech}) {
            _channels->declared(n);
        }

        auto online = [this](const std::string &name, const std::string &host) {
            _channels->onServiceOnline(name, host);
        };
        auto offline = [this](const std::string &name, const std::string &host) {
            _channels->onServiceOffline(name, host);
        };
        // The constructor lists what is already registered before it returns, so
        // the first request does not have to lose a race with the watcher.
        _discovery = std::make_shared<Discovery>(reg_host, base_service, online, offline);

        auto make = [&](const std::string &name, int timeout) {
            return std::make_shared<Upstream>(_channels, name, breaker_threshold,
                                              breaker_cooldown_ms, timeout);
        };
        _up.users    = make(names.user, rpc_timeout_ms);
        _up.friends  = make(names.friends, rpc_timeout_ms);
        _up.messages = make(names.message, rpc_timeout_ms);
        _up.transmit = make(names.transmit, rpc_timeout_ms);
        // ★ Two of the six get a longer budget, for opposite reasons: the file
        // service moves megabytes, and the speech service waits on a third-party
        // API it does not control. Giving all six one timeout means either
        // cutting those two off mid-answer or letting a dead user service hold a
        // worker for as long as a speech call legitimately takes.
        _up.files    = make(names.file, slow_rpc_timeout_ms);
        _up.speech   = make(names.speech, slow_rpc_timeout_ms);

        _sessions = std::make_shared<SessionResolver>(_up.users);
    }

    void make_websocket_object(int handshake_deadline_sec, int sweep_interval_sec,
                               int ping_interval_sec) {
        if (!_sessions) {
            LOG_FATAL("make_discovery_object must be called before make_websocket_object");
            abort();
        }
        _registry = std::make_shared<ConnectionRegistry>();
        WsGateway::Options opts;
        opts.handshake_deadline_sec = handshake_deadline_sec;
        opts.sweep_interval_sec     = sweep_interval_sec;
        opts.ping_interval_sec      = ping_interval_sec;
        _ws = std::make_shared<WsGateway>(_registry, _sessions, opts);
    }

    void make_http_object(size_t max_body_bytes, int read_timeout_sec, int write_timeout_sec) {
        if (!_ws) {
            LOG_FATAL("make_websocket_object must be called before make_http_object");
            abort();
        }
        // The WebSocket layer IS the notifier: it is what holds the sockets.
        _http = std::make_shared<HttpGateway>(_up, _sessions, _ws, max_body_bytes,
                                              read_timeout_sec, write_timeout_sec);
    }

    GatewayServer::ptr build(const std::string &http_host, int http_port, uint16_t ws_port) {
        if (!_discovery) { LOG_FATAL("service discovery was never built"); abort(); }
        if (!_ws)        { LOG_FATAL("the websocket server was never built"); abort(); }
        if (!_http)      { LOG_FATAL("the http server was never built"); abort(); }
        return std::make_shared<GatewayServer>(_discovery, _channels, _registry, _ws, _http,
                                               http_host, http_port, ws_port);
    }

private:
    ServiceManager::ptr     _channels;
    Discovery::ptr          _discovery;
    Upstreams               _up;
    SessionResolver::ptr    _sessions;
    ConnectionRegistry::ptr _registry;
    WsGateway::ptr          _ws;
    HttpGateway::ptr        _http;
};

}  // namespace chat_im
