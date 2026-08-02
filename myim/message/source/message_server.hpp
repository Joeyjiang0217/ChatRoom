#pragma once
// Server and builder for the message storage service.
// Three-layer structure, shared by every microservice in this system:
//   MessageServiceImpl   business logic (4 RPCs + the consumer) -- message_service.hpp
//   MessageServer        owns the parts, runs and stops the process -- here
//   MessageServerBuilder step-by-step assembly + ordering rules -- here
//
// This is the first service in the project with real STARTUP and SHUTDOWN
// ordering requirements, and both are here rather than in main() because both
// are correctness properties, not configuration:
//
//   startup   nothing may consume from the queue until the stores behind it are
//             known to work, and nothing may be advertised in etcd until it can
//             actually serve.
//   shutdown  the queue consumer holds a pointer to an object the brpc server
//             owns and deletes. Which of the two goes away first decides
//             between a clean exit and a use-after-free.
#include <brpc/server.h>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "channel.hpp"
#include "es.hpp"
#include "etcd.hpp"
#include "logger.hpp"
#include "message_index.hpp"
#include "message_service.hpp"
#include "message_table.hpp"
#include "mq.hpp"
#include "mysql.hpp"

namespace chat_im {

class MessageServer {
public:
    using ptr = std::shared_ptr<MessageServer>;

    MessageServer(const Registry::ptr &reg_client,
                  const Discovery::ptr &discovery,
                  const ServiceManager::ptr &channels,
                  const MQClient::ptr &mq_client,
                  const std::shared_ptr<brpc::Server> &rpc_server,
                  int shutdown_grace_ms)
        : _reg_client(reg_client), _discovery(discovery), _channels(channels),
          _mq_client(mq_client), _rpc_server(rpc_server),
          _shutdown_grace_ms(shutdown_grace_ms) {}

    ~MessageServer() { shutdown(); }

    void start() {
        // Deliberately NOT brpc::Server::RunUntilAskedToQuit(), which stops and
        // joins the RPC server itself and so leaves no place to sequence
        // anything around it. The shutdown order below is the whole reason this
        // loop is written out.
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

        // 1. Stop advertising, BEFORE refusing anything.
        //
        // The lease alone would clean this up within its TTL, but only after
        // callers have spent that window discovering a node that is on its way
        // out. Deleting the key immediately and then pausing gives watchers a
        // moment to drop this instance while it is still serving normally --
        // the difference between a rolling restart nobody notices and one that
        // returns errors for a few seconds per instance.
        if (_reg_client) _reg_client->unregister();
        if (_shutdown_grace_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(_shutdown_grace_ms));
        }

        // 2. Stop consuming, and JOIN the event-loop thread.
        //
        // ★ This is the ordering that matters. The consumer callback is bound to
        // the MessageServiceImpl object, which the brpc server owns and deletes
        // when it is destroyed. Leaving the loop thread running past that point
        // means a message can be dispatched into freed memory -- and it would
        // depend on nothing more than the order two member variables happen to
        // be declared in. stop() blocks until the thread is joined, so after
        // this line nothing can call into the service from the queue side.
        //
        // It also comes before the RPC shutdown rather than after, because the
        // consumer is a SOURCE of work: stopping it first lets whatever it
        // already wrote settle, while stopping it last would keep producing
        // work for a service that is being torn down.
        if (_mq_client) _mq_client->stop();

        // 3. Refuse new RPCs and wait for the ones in flight.
        if (_rpc_server) {
            _rpc_server->Stop(0);
            _rpc_server->Join();
        }
        LOG_INFO("message service stopped");
    }

private:
    // The Registry must be held for the lifetime of the process: destroying it
    // stops lease renewal and the registration in etcd expires. Same for
    // Discovery, which owns the watcher thread that keeps _channels current.
    Registry::ptr       _reg_client;
    Discovery::ptr      _discovery;
    ServiceManager::ptr _channels;
    MQClient::ptr       _mq_client;
    std::shared_ptr<brpc::Server> _rpc_server;

    int _shutdown_grace_ms;
    std::atomic<bool> _stopped{false};
};

class MessageServerBuilder {
public:
    // ---------------------------------------------------------------- storage
    //
    // Startup gate. Reaching MySQL is not optional for this service: it is the
    // source of truth, and without it every message off the queue fails
    // identically. Coming up anyway would produce a consumer that pulls
    // messages, fails, requeues them, and pulls them again -- burning the
    // broker, the log and the retry budget of every message in the queue while
    // looking, from the outside, like a running service.
    //
    // Refusing to start is the loud version of the same outcome, and it is the
    // only one that keeps the messages safely in the queue.
    void make_mysql_object(const std::string &user, const std::string &pswd,
                           const std::string &host, const std::string &db,
                           int port, int pool_count, const std::string &charset) {
        _db = ODBFactory::create(user, pswd, host, db, port, pool_count, charset);
        _messages = std::make_shared<MessageTable>(_db);
        _members  = std::make_shared<ChatSessionMemberTable>(_db);
        _backlog  = std::make_shared<IndexBacklogTable>(_db);

        if (_messages->probe() == false || _members->probe() == false ||
            _backlog->probe() == false) {
            LOG_FATAL("database is unreachable or the schema does not match; refusing to start");
            abort();
        }
        LOG_INFO("mysql ready ({}@{}:{}/{}, pool={}, charset={})",
                 user, host, port, db, pool_count, charset);
    }

    // ---------------------------------------------------------- search index
    //
    // The opposite decision to MySQL above, for the opposite kind of
    // dependency. Elasticsearch holds DERIVED data: everything in it is also in
    // MySQL, so an outage costs search, not messages. Refusing to start would
    // convert a degraded feature into a total loss of persistence -- the
    // rebuildable store dictating the availability of the one that cannot be
    // rebuilt.
    //
    // So the service starts either way, and the failure is carried forward as a
    // flag instead: until the index is verified, text messages go to the backlog
    // rather than into an index that ES would otherwise create for us with the
    // wrong mapping. See MessageServiceImpl::indexReady().
    void make_es_object(const std::vector<std::string> &host_list,
                        const std::string &index) {
        _es = ESClientFactory::create(host_list);
        _es_index = index;
        _index_ready = ensureMessageIndex(_es, _es_index);
        if (_index_ready) {
            LOG_INFO("elasticsearch index {} ready", _es_index);
        } else {
            LOG_ERROR("elasticsearch index {} could not be verified; starting anyway "
                      "with indexing suspended -- messages will be stored and queued "
                      "for reindexing", _es_index);
        }
    }

    // -------------------------------------------------------------- discovery
    //
    // Built before the RPC server, so the first read request already has
    // channels to work with: Discovery's constructor does a synchronous listing
    // of what is already registered before it starts watching for changes.
    //
    // The user service being absent is NOT a startup gate. It is only needed to
    // decorate senders with display names, and a message with an id but no
    // nickname is still a message -- the read path marks the response partial
    // and returns it. Making it a gate would mean this service cannot start
    // unless another one is already up, which is how a dependency graph turns
    // into a boot order.
    void make_discovery_object(const std::string &reg_host,
                               const std::string &base_service,
                               const std::string &user_service) {
        _channels = std::make_shared<ServiceManager>();
        _channels->declared(user_service);
        _user_service = user_service;

        auto online = [this](const std::string &name, const std::string &host) {
            _channels->onServiceOnline(name, host);
        };
        auto offline = [this](const std::string &name, const std::string &host) {
            _channels->onServiceOffline(name, host);
        };
        _discovery = std::make_shared<Discovery>(reg_host, base_service, online, offline);
    }

    // ------------------------------------------------------------- rpc server
    void make_rpc_server(uint16_t port, int32_t idle_timeout, uint8_t num_threads,
                         int breaker_threshold, long long breaker_cooldown_ms) {
        if (!_messages || !_members || !_backlog) {
            LOG_FATAL("make_mysql_object must be called before make_rpc_server");
            abort();
        }
        if (!_es) {
            LOG_FATAL("make_es_object must be called before make_rpc_server");
            abort();
        }
        if (!_channels) {
            LOG_FATAL("make_discovery_object must be called before make_rpc_server");
            abort();
        }

        _rpc_server = std::make_shared<brpc::Server>();
        // Held as a raw pointer as well: the queue consumer has to be bound to
        // it, and the brpc server owns it from here on (SERVER_OWNS_SERVICE).
        // That split ownership is exactly what MessageServer::shutdown()
        // sequences around.
        _service = new MessageServiceImpl(_messages, _members, _backlog, _es, _es_index,
                                          _channels, _user_service,
                                          breaker_threshold, breaker_cooldown_ms);
        _service->setIndexReady(_index_ready);

        if (_rpc_server->AddService(_service, brpc::ServiceOwnership::SERVER_OWNS_SERVICE) == -1) {
            LOG_FATAL("failed to add the RPC service");
            abort();
        }
        brpc::ServerOptions options;
        // The idle CONNECTION timeout, not a per-call deadline: brpc has no
        // server-side call timeout, because only the caller knows how long it
        // is prepared to wait.
        options.idle_timeout_sec = idle_timeout;
        options.num_threads = num_threads;
        if (_rpc_server->Start(port, &options) == -1) {
            LOG_FATAL("failed to start the RPC server on port {}", port);
            abort();
        }
        LOG_INFO("rpc server listening on {}", port);
    }

    // ----------------------------------------------------------- queue consumer
    //
    // Started after everything it depends on, and that ordering is the point:
    // the moment consume() is called, messages start arriving. Anything not
    // ready by then is discovered with a message in hand.
    void make_mq_object(const std::string &user, const std::string &pswd,
                        const std::string &host, const std::string &exchange,
                        const std::string &queue, const std::string &binding_key,
                        const std::string &dlx_exchange, const std::string &dlq_queue,
                        uint16_t prefetch) {
        if (_service == nullptr) {
            LOG_FATAL("make_rpc_server must be called before make_mq_object");
            abort();
        }
        _mq_client = std::make_shared<MQClient>(user, pswd, host);
        _mq_client->declareComponents(exchange, queue, binding_key, dlx_exchange, dlq_queue);
        _mq_client->setPrefetch(prefetch);
        _mq_client->consume(queue, [this](const char *body, size_t sz) {
            return _service->onMessage(body, sz);
        });
        LOG_INFO("consuming from queue {} (dlq {}, prefetch {})", queue, dlq_queue, prefetch);
    }

    // ------------------------------------------------------------ registration
    //
    // MUST run last. Registering announces "I can serve traffic now", so doing
    // it any earlier opens a window in which callers discover an instance that
    // is not listening yet -- and a caller cannot tell that from an instance
    // that is broken.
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
    MessageServer::ptr build(int shutdown_grace_ms) {
        if (!_db)         { LOG_FATAL("the database has not been initialized");    abort(); }
        if (!_es)         { LOG_FATAL("elasticsearch has not been initialized");   abort(); }
        if (!_channels)   { LOG_FATAL("service discovery has not been initialized"); abort(); }
        if (!_rpc_server) { LOG_FATAL("the RPC server has not been initialized");  abort(); }
        if (!_mq_client)  { LOG_FATAL("the queue consumer has not been initialized"); abort(); }
        if (!_reg_client) { LOG_FATAL("service registration has not been initialized"); abort(); }
        return std::make_shared<MessageServer>(_reg_client, _discovery, _channels,
                                               _mq_client, _rpc_server, shutdown_grace_ms);
    }

private:
    std::shared_ptr<odb::core::database>  _db;
    MessageTable::ptr           _messages;
    ChatSessionMemberTable::ptr _members;
    IndexBacklogTable::ptr      _backlog;

    std::shared_ptr<elasticlient::Client> _es;
    std::string _es_index;
    bool        _index_ready = false;

    ServiceManager::ptr _channels;
    Discovery::ptr      _discovery;
    std::string         _user_service;

    MessageServiceImpl *_service = nullptr;  // owned by _rpc_server
    std::shared_ptr<brpc::Server> _rpc_server;
    MQClient::ptr  _mq_client;
    Registry::ptr  _reg_client;
};

}  // namespace chat_im
