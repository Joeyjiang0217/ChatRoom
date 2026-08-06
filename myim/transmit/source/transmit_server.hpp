#pragma once
// Server and builder for the transmit service. Same three-layer shape as every
// other service here:
//   TransmitServiceImpl   business logic -- transmit_service.hpp
//   TransmitServer        owns the parts, runs and stops the process -- here
//   TransmitServerBuilder step-by-step assembly + ordering rules -- here
//
// ★ This is the project's first MQ PRODUCER (file, speech and message were a
// consumer or nothing at all), and being on the producing end reverses two
// things:
//
//   startup   for a consumer an unreachable broker just means no work arrives.
//             For a producer it means every message is accepted and then never
//             stored -- so the broker becomes a hard startup gate here.
//   shutdown  a consumer stops consuming FIRST, to stop new work entering. A
//             producer must keep its channel alive UNTIL the in-flight RPCs
//             that still have to publish have drained, so the queue client is
//             torn down LAST.
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include <brpc/server.h>

#include "etcd.hpp"
#include "logger.hpp"
#include "mq.hpp"
#include "mysql.hpp"
#include "session_member_table.hpp"
#include "transmit_service.hpp"

namespace chat_im {

class TransmitServer {
public:
    using ptr = std::shared_ptr<TransmitServer>;

    TransmitServer(const Registry::ptr &reg_client,
                   const MQClient::ptr &mq_client,
                   const std::shared_ptr<brpc::Server> &rpc_server,
                   int shutdown_grace_ms)
        : _reg_client(reg_client), _mq_client(mq_client),
          _rpc_server(rpc_server), _shutdown_grace_ms(shutdown_grace_ms) {}

    ~TransmitServer() { shutdown(); }

    void start() {
        // Not RunUntilAskedToQuit(): it stops and joins the RPC server itself,
        // leaving nowhere to sequence the steps below around it.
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

        // 1. Stop being discoverable, while still serving normally.
        //
        // The lease would expire on its own within its TTL, but only after
        // callers have spent that window routing to an instance on its way out.
        // Deleting the key and then pausing lets watchers drop this instance
        // before it starts refusing anything.
        if (_reg_client) _reg_client->unregister();
        if (_shutdown_grace_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(_shutdown_grace_ms));
        }

        // 2. Refuse new RPCs and let the in-flight ones finish.
        //
        // ★ BEFORE the queue client is stopped, which is the opposite order to
        // the storage service. Every in-flight request here still has a publish
        // ahead of it; closing the AMQP channel first would fail those publishes
        // and return errors for requests that had already been accepted.
        if (_rpc_server) {
            _rpc_server->Stop(0);
            _rpc_server->Join();
        }

        // 3. Only now tear down the queue client. Nothing can call publish()
        //    after Join() returns.
        if (_mq_client) _mq_client->stop();

        LOG_INFO("transmit service stopped");
    }

private:
    // Registry has to outlive the process's serving period: destroying it stops
    // lease renewal and the etcd key expires.
    Registry::ptr _reg_client;
    MQClient::ptr _mq_client;
    std::shared_ptr<brpc::Server> _rpc_server;

    int _shutdown_grace_ms;
    std::atomic<bool> _stopped{false};
};

class TransmitServerBuilder {
public:
    // ---------------------------------------------------------------- storage
    //
    // Startup gate. Unlike the storage service, this one does not own a table --
    // it only reads chat_session_member. That makes the dependency no less
    // hard: without it the service cannot answer either of the two questions it
    // exists to answer (may you post, and who receives). Coming up anyway would
    // mean refusing every send with "membership temporarily unavailable" while
    // appearing healthy to etcd.
    void make_mysql_object(const std::string &user, const std::string &pswd,
                           const std::string &host, const std::string &db,
                           int port, int pool_count, const std::string &charset) {
        _db = ODBFactory::create(user, pswd, host, db, port, pool_count, charset);
        _members = std::make_shared<ChatSessionMemberTable>(_db);
        if (_members->probe() == false) {
            LOG_FATAL("chat_session_member is unreachable; refusing to start");
            abort();
        }
        LOG_INFO("mysql ready ({}@{}:{}/{}, pool={}, charset={})",
                 user, host, port, db, pool_count, charset);
    }

    // ------------------------------------------------------------------ queue
    //
    // The second hard gate, and the one that differs most from the consumer
    // side. A storage service that cannot reach the broker simply has no work;
    // a transmit service that cannot reach it accepts messages, pushes them to
    // whoever is online, and stores NONE of them -- the failure is invisible to
    // the sender and permanent for everyone who was offline.
    //
    // Built before the RPC server so that no request can arrive before there is
    // somewhere to publish to.
    void make_mq_object(const std::string &user, const std::string &pswd,
                        const std::string &host, const std::string &exchange,
                        const std::string &queue, const std::string &binding_key,
                        const std::string &dlx_exchange, const std::string &dlq_queue) {
        _mq_client = std::make_shared<MQClient>(user, pswd, host);
        // ⚠️ The producer declares the same topology as the consumer, so the
        // arguments must match that side EXACTLY -- durability and dead-letter
        // arguments are fixed at declaration and a mismatch is
        // PRECONDITION_FAILED, which declareComponents() turns into abort().
        // Declaring from both ends removes any boot-order dependency between the
        // two services; the price is that the two call sites have to agree, so
        // both read their names from configuration with the same defaults.
        _mq_client->declareComponents(exchange, queue, binding_key,
                                      dlx_exchange, dlq_queue);
        _exchange    = exchange;
        _routing_key = binding_key;
        LOG_INFO("publishing to exchange {} with routing key {}", exchange, binding_key);
    }

    // ------------------------------------------------------------- rpc server
    void make_rpc_server(uint16_t port, int32_t idle_timeout, uint8_t num_threads) {
        if (!_members) {
            LOG_FATAL("make_mysql_object must be called before make_rpc_server");
            abort();
        }
        if (!_mq_client) {
            LOG_FATAL("make_mq_object must be called before make_rpc_server");
            abort();
        }

        _rpc_server = std::make_shared<brpc::Server>();
        // SERVER_OWNS_SERVICE: brpc deletes it. Unlike the storage service
        // nothing else holds a pointer to it -- there is no consumer callback
        // bound to this object -- so there is no split ownership to sequence
        // around at shutdown.
        auto *service = new TransmitServiceImpl(_members, _mq_client,
                                                _exchange, _routing_key);
        if (_rpc_server->AddService(service, brpc::ServiceOwnership::SERVER_OWNS_SERVICE) == -1) {
            LOG_FATAL("failed to add the RPC service");
            abort();
        }
        brpc::ServerOptions options;
        // Idle CONNECTION timeout, not a per-call deadline: brpc has no
        // server-side call timeout, because only the caller knows how long it is
        // prepared to wait.
        options.idle_timeout_sec = idle_timeout;
        options.num_threads = num_threads;
        if (_rpc_server->Start(port, &options) == -1) {
            LOG_FATAL("failed to start the RPC server on port {}", port);
            abort();
        }
        LOG_INFO("rpc server listening on {}", port);
    }

    // ----------------------------------------------------------- registration
    //
    // MUST run last. Registering means "I can serve traffic now"; any earlier
    // and callers can discover an instance that is not listening yet, which they
    // cannot tell apart from one that is broken.
    void make_reg_object(const std::string &reg_host, const std::string &service_name,
                         const std::string &access_host) {
        if (!_rpc_server) {
            LOG_FATAL("make_rpc_server must be called before make_reg_object");
            abort();
        }
        _reg_client = std::make_shared<Registry>(reg_host);
        if (_reg_client->registry(service_name, access_host) == false) {
            LOG_FATAL("failed to register {} in etcd", service_name);
            abort();
        }
    }

    // Completeness check: never hand back a half-assembled server.
    TransmitServer::ptr build(int shutdown_grace_ms) {
        if (!_db)         { LOG_FATAL("the database has not been initialized");   abort(); }
        if (!_mq_client)  { LOG_FATAL("the queue client has not been initialized"); abort(); }
        if (!_rpc_server) { LOG_FATAL("the RPC server has not been initialized"); abort(); }
        if (!_reg_client) { LOG_FATAL("service registration has not been initialized"); abort(); }
        return std::make_shared<TransmitServer>(_reg_client, _mq_client,
                                                _rpc_server, shutdown_grace_ms);
    }

private:
    std::shared_ptr<odb::core::database> _db;
    ChatSessionMemberTable::ptr _members;

    MQClient::ptr _mq_client;
    std::string   _exchange;
    std::string   _routing_key;

    std::shared_ptr<brpc::Server> _rpc_server;
    Registry::ptr _reg_client;
};

}  // namespace chat_im
