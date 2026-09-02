#pragma once
// Server and builder for the speech recognition service.
// Three-layer structure, shared by every microservice in this system:
//   SpeechServiceImpl   business logic (one RPC)      -- speech_service.hpp
//   SpeechServer        owns the parts, runs the process -- here
//   SpeechServerBuilder step-by-step assembly + completeness checks -- here
#include <brpc/server.h>
#include <memory>
#include <string>
#include "asr_client.hpp"
#include "audio.hpp"
#include "etcd.hpp"
#include "logger.hpp"
#include "speech_service.hpp"
#include "throttled_asr_client.hpp"

namespace chat_im {

class SpeechServer {
public:
    using ptr = std::shared_ptr<SpeechServer>;

    SpeechServer(const Registry::ptr &reg_client, const std::shared_ptr<brpc::Server> &server)
        : _reg_client(reg_client), _rpc_server(server) {}
    ~SpeechServer() {}

    void start() { _rpc_server->RunUntilAskedToQuit(); }

private:
    // The Registry must be held: destroying it stops lease renewal and the
    // registration in etcd would expire.
    Registry::ptr _reg_client;
    std::shared_ptr<brpc::Server> _rpc_server;
};

class SpeechServerBuilder {
public:
    // Builds the recognition client and wraps it in the quota guard.
    //
    // The throttle is a DECORATOR rather than logic inside the client, for one
    // concrete reason: a throttle has to be tested, and testing one by actually
    // saturating a metered API is not an option. Wrapping any IAsrClient means
    // the same guard can be placed around a fake in tests and around the vendor
    // in production.
    void make_asr_object(const IAsrClient::ptr &upstream, int max_inflight, double max_qps) {
        if (!upstream) {
            LOG_FATAL("no recognition client was provided");
            abort();
        }
        // Warm up BEFORE any worker thread exists: it removes the cold-start
        // latency spike, avoids concurrent first-use races inside the vendor
        // SDK, and turns bad credentials into a startup failure instead of a
        // surprise on the first user request.
        if (upstream->WarmUp() == false) {
            LOG_FATAL("recognition client failed to warm up; refusing to start");
            abort();
        }
        _asr_client = std::make_shared<ThrottledAsrClient>(upstream, max_inflight, max_qps);
        LOG_INFO("recognition client ready (max_inflight={}, max_qps={})", max_inflight, max_qps);
    }

    void make_rpc_server(uint16_t port, int32_t idle_timeout, uint8_t num_threads,
                         const AudioLimits &limits) {
        if (!_asr_client) {
            LOG_FATAL("make_asr_object must be called before make_rpc_server");
            abort();
        }
        _rpc_server = std::make_shared<brpc::Server>();
        SpeechServiceImpl *service = new SpeechServiceImpl(_asr_client, limits);
        int ret = _rpc_server->AddService(service, brpc::ServiceOwnership::SERVER_OWNS_SERVICE);
        if (ret == -1) {
            LOG_FATAL("failed to add the RPC service");
            abort();
        }
        brpc::ServerOptions options;
        // NOTE the naming: this is the idle CONNECTION timeout, not a per-call
        // deadline. brpc has no server-side call timeout at all -- a timeout
        // belongs to the caller, who is the only one who knows how long it is
        // willing to wait. The reference implementation calls this flag
        // "rpc_timeout", which reads like the opposite of what it does.
        options.idle_timeout_sec = idle_timeout;
        // Also worth knowing: this value can only ever RAISE the worker count.
        // brpc clamps it to BTHREAD_MIN_CONCURRENCY and bthread_setconcurrency
        // refuses to shrink, so the default of 9 workers stands regardless of
        // anything smaller configured here.
        options.num_threads = num_threads;
        ret = _rpc_server->Start(port, &options);
        if (ret == -1) {
            LOG_FATAL("failed to start the RPC server on port {}", port);
            abort();
        }
    }

    // Registers with etcd. MUST run last: registering announces "I can serve
    // traffic now", so doing it earlier opens a window in which callers can
    // discover a node that is not yet listening.
    void make_reg_object(const std::string &reg_host, const std::string &service_name,
                         const std::string &access_host) {
        _reg_client = std::make_shared<Registry>(reg_host);
        _reg_client->registry(service_name, access_host);
    }

    // Completeness check: never hand back a half-assembled server.
    SpeechServer::ptr build() {
        if (!_asr_client) {
            LOG_FATAL("the recognition client has not been initialized");
            abort();
        }
        if (!_rpc_server) {
            LOG_FATAL("the RPC server module has not been initialized");
            abort();
        }
        if (!_reg_client) {
            LOG_FATAL("the service registration module has not been initialized");
            abort();
        }
        return std::make_shared<SpeechServer>(_reg_client, _rpc_server);
    }

private:
    IAsrClient::ptr _asr_client;
    Registry::ptr _reg_client;
    std::shared_ptr<brpc::Server> _rpc_server;
};

}  // namespace chat_im
