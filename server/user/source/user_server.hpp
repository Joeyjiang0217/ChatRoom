#pragma once
// Assembly and lifecycle for the user service.
//
//   UserServiceImpl   business logic                     -- user_service.hpp
//   UserServer        owns the parts, runs and stops the process  -- here
//   UserServerBuilder step-by-step assembly + ordering rules      -- here
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include <brpc/server.h>

#include "user_service.hpp"

#include "es.hpp"
#include "etcd.hpp"
#include "logger.hpp"
#include "mysql.hpp"
#include "redis.hpp"
#include "user_index.hpp"

namespace chat_im {

class UserServer {
public:
    using ptr = std::shared_ptr<UserServer>;

    UserServer(const Registry::ptr &reg_client, const std::shared_ptr<brpc::Server> &rpc,
               UserServiceImpl *service, const std::shared_ptr<elasticlient::Client> &es,
               std::string es_index, int shutdown_grace_ms, int repair_interval_ms)
        : _reg_client(reg_client), _rpc_server(rpc), _service(service), _es(es),
          _es_index(std::move(es_index)), _shutdown_grace_ms(shutdown_grace_ms),
          _repair_interval_ms(repair_interval_ms) {}

    ~UserServer() { shutdown(); }

    void start() {
        _repair = std::thread([this] { repairLoop(); });
        // Not RunUntilAskedToQuit(): shutdown has an ORDER here, and that call
        // returns only after brpc has already stopped serving.
        while (brpc::IsAskedToQuit() == false) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        LOG_INFO("shutdown requested");
        shutdown();
    }

    void shutdown() {
        if (_stopped.exchange(true)) return;  // idempotent: start() and ~UserServer

        // Withdraw from etcd FIRST, then keep serving for a moment.
        //
        // Callers learn about the departure by watching etcd, which takes time
        // to propagate. Stopping the port first would mean every request routed
        // in that window is refused; this way watchers see the instance leave
        // while it is still answering normally. Waiting for the lease to expire
        // instead costs the whole TTL.
        if (_reg_client) _reg_client->unregister();
        if (_shutdown_grace_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(_shutdown_grace_ms));
        }

        _repair_stop.store(true);
        if (_repair.joinable()) _repair.join();

        if (_rpc_server) {
            _rpc_server->Stop(0);
            _rpc_server->Join();
        }
        LOG_INFO("user service stopped");
    }

private:
    // Two jobs, both of which only matter when something has already gone
    // wrong: re-create the Elasticsearch index if it could not be created at
    // startup, and re-index users whose document failed to write.
    //
    // Without it, an Elasticsearch outage during startup would leave this
    // instance never indexing anything for as long as it runs, and every user
    // registered in the meantime permanently unsearchable.
    void repairLoop() {
        while (!_repair_stop.load()) {
            for (int slept = 0; slept < _repair_interval_ms && !_repair_stop.load();
                 slept += 200) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            if (_repair_stop.load()) break;

            if (!_index_ready) {
                if (ensureUserIndex(_es, _es_index)) {
                    _index_ready = true;
                    _service->setIndexReady(true);
                    LOG_INFO("elasticsearch index {} is ready; indexing resumed",
                             _es_index);
                } else {
                    continue;
                }
            }
            const int repaired = _service->reindexPending(64);
            if (repaired > 0) LOG_INFO("re-indexed {} user(s) from the backlog", repaired);
        }
    }

    Registry::ptr                 _reg_client;
    std::shared_ptr<brpc::Server> _rpc_server;
    UserServiceImpl              *_service;  // owned by _rpc_server
    std::shared_ptr<elasticlient::Client> _es;
    std::string       _es_index;
    int               _shutdown_grace_ms;
    int               _repair_interval_ms;
    bool              _index_ready = false;
    std::thread       _repair;
    std::atomic<bool> _repair_stop{false};
    std::atomic<bool> _stopped{false};

    friend class UserServerBuilder;
};

class UserServerBuilder {
public:
    // ── Startup gates, graded by what the dependency actually costs ─────────
    //
    // MySQL   -- refuse to start. It holds the only authoritative copy of every
    //            account, so a service that cannot reach it would answer "no
    //            such user" to everyone, which is worse than being absent.
    // Redis   -- refuse to start. Twelve of the fourteen RPCs need a session,
    //            and sessions fail CLOSED, so this instance would register
    //            itself as healthy and then reject every authenticated request.
    // ES      -- start anyway, with indexing paused and a repair loop retrying.
    //            Search degrades; nothing else does. Writing to Elasticsearch
    //            regardless would be worse than not writing: the first document
    //            auto-creates the index with a GUESSED mapping, and a mapping
    //            cannot be altered afterwards.
    // SMS     -- no gate at all. It is a paid third party, and the only way to
    //            probe it is to send a message.

    void make_mysql_object(const std::string &user, const std::string &pswd,
                           const std::string &host, const std::string &db, int port,
                           int pool_count, const std::string &charset) {
        _db = ODBFactory::create(user, pswd, host, db, port, pool_count, charset);
        if (!_db) {
            LOG_FATAL("failed to construct the mysql client");
            abort();
        }
        _users   = std::make_shared<UserTable>(_db);
        _backlog = std::make_shared<UserIndexBacklogTable>(_db);
        if (!_users->probe() || !_backlog->probe()) {
            LOG_FATAL("mysql is unreachable or the schema is missing; refusing to start");
            abort();
        }
    }

    void make_redis_object(const std::string &host, int port, int db,
                           const std::string &pswd, int connect_timeout_ms,
                           int socket_timeout_ms, int pool_size, int session_ttl_seconds,
                           int sms_max_per_window, int sms_window_seconds) {
        _redis = RedisClientFactory::create(host, port, db, pswd, connect_timeout_ms,
                                            socket_timeout_ms, pool_size);
        _sessions  = std::make_shared<SessionStore>(_redis, session_ttl_seconds);
        _sms_limit = std::make_shared<SmsRateLimiter>(_redis, sms_max_per_window,
                                                      sms_window_seconds);
        if (!_sessions->probe()) {
            LOG_FATAL("redis is unreachable; refusing to start");
            abort();
        }
    }

    void make_es_object(const std::vector<std::string> &host_list,
                        const std::string &index) {
        _es = ESClientFactory::create(host_list);
        if (!_es) {
            LOG_FATAL("failed to construct the elasticsearch client");
            abort();
        }
        _es_index = index;
        _index_ready = ensureUserIndex(_es, index);
        if (!_index_ready) {
            // Deliberately not fatal, and deliberately not silent.
            LOG_ERROR("elasticsearch index {} could not be prepared; starting with "
                      "indexing paused, search will be unavailable until it recovers",
                      index);
        }
    }

    void make_sms_object(const std::string &ak_id, const std::string &ak_secret,
                         const std::string &sign_name, const std::string &template_code,
                         const std::string &endpoint, int timeout_ms,
                         int breaker_threshold, long long breaker_cooldown_ms) {
        if (ak_id.empty() || ak_secret.empty()) {
            LOG_FATAL("sms credentials are not configured; set them in the flagfile");
            abort();
        }
        auto provider = std::make_shared<AliyunSmsVerifier>(
            ak_id, ak_secret, sign_name, template_code, endpoint, timeout_ms);
        // The provider is a synchronous third-party call on an RPC worker
        // thread. Once it stops answering, the breaker stops spending workers
        // and timeouts on it, so login and registration -- which need no SMS at
        // all -- keep working.
        _sms = std::make_shared<BreakingSmsVerifier>(provider, breaker_threshold,
                                                     breaker_cooldown_ms);
    }

    void make_rpc_server(uint16_t port, int32_t idle_timeout, uint8_t num_threads) {
        if (!_users || !_backlog) {
            LOG_FATAL("make_mysql_object must be called before make_rpc_server");
            abort();
        }
        if (!_sessions || !_sms_limit) {
            LOG_FATAL("make_redis_object must be called before make_rpc_server");
            abort();
        }
        if (!_es) {
            LOG_FATAL("make_es_object must be called before make_rpc_server");
            abort();
        }
        if (!_sms) {
            LOG_FATAL("make_sms_object must be called before make_rpc_server");
            abort();
        }

        _rpc_server = std::make_shared<brpc::Server>();
        _service = new UserServiceImpl(_users, _backlog, _sessions, _sms_limit, _sms,
                                       _es, _es_index);
        _service->setIndexReady(_index_ready);
        if (_rpc_server->AddService(_service,
                                    brpc::ServiceOwnership::SERVER_OWNS_SERVICE) == -1) {
            LOG_FATAL("failed to register the user service");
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

    UserServer::ptr build(int shutdown_grace_ms, int repair_interval_ms) {
        if (!_rpc_server) { LOG_FATAL("rpc server was never built"); abort(); }
        if (!_reg_client) { LOG_FATAL("registry client was never built"); abort(); }
        auto server = std::make_shared<UserServer>(_reg_client, _rpc_server, _service,
                                                   _es, _es_index, shutdown_grace_ms,
                                                   repair_interval_ms);
        server->_index_ready = _index_ready;
        return server;
    }

private:
    std::shared_ptr<odb::core::database>  _db;
    UserTable::ptr                        _users;
    UserIndexBacklogTable::ptr            _backlog;
    std::shared_ptr<sw::redis::Redis>     _redis;
    SessionStore::ptr                     _sessions;
    SmsRateLimiter::ptr                   _sms_limit;
    SmsVerifier::ptr                      _sms;
    std::shared_ptr<elasticlient::Client> _es;
    std::string                           _es_index;
    bool                                  _index_ready = false;
    UserServiceImpl                      *_service = nullptr;  // owned by _rpc_server
    std::shared_ptr<brpc::Server>         _rpc_server;
    Registry::ptr                         _reg_client;
};

}  // namespace chat_im
