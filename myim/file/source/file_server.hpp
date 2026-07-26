#pragma once
// Server and builder for the file storage service.
// Three-layer structure, shared by every microservice in this system:
//   FileServiceImpl   business logic (the four RPCs)  -- in file_service.hpp
//   FileServer        owns the parts, runs the process -- here
//   FileServerBuilder step-by-step assembly + completeness checks -- here
#include <brpc/server.h>
#include <memory>
#include <string>
#include "etcd.hpp"
#include "file_service.hpp"
#include "logger.hpp"

namespace chat_im {

class FileServer {
public:
    using ptr = std::shared_ptr<FileServer>;

    FileServer(const Registry::ptr &reg_client, const std::shared_ptr<brpc::Server> &server)
        : _reg_client(reg_client), _rpc_server(server) {}
    ~FileServer() {}

    // This start() and brpc's Server::Start() are two different things:
    //   Server::Start() was already called by the builder -- it begins
    //   listening, spins up worker threads and RETURNS IMMEDIATELY.
    //   RunUntilAskedToQuit() below BLOCKS the main thread to keep the process
    //   alive; without it main would return, the process would exit and take
    //   every background thread with it, killing the server instantly.
    void start() { _rpc_server->RunUntilAskedToQuit(); }

private:
    // The Registry must be held: destroying it stops lease renewal, and the
    // registration in etcd would expire and disappear.
    Registry::ptr _reg_client;
    std::shared_ptr<brpc::Server> _rpc_server;
};

class FileServerBuilder {
public:
    // Builds the RPC server. Note this calls Start() internally, i.e. the
    // server begins listening here.
    void make_rpc_server(uint16_t port, int32_t timeout, uint8_t num_threads,
                         const std::string &storage_path) {
        _rpc_server = std::make_shared<brpc::Server>();
        // Dependency injection: the storage path is passed in from outside, so
        // the business implementation hardcodes no configuration.
        FileServiceImpl *file_service = new FileServiceImpl(storage_path);
        // SERVER_OWNS_SERVICE hands the service's lifetime to brpc::Server,
        // which deletes it on destruction.
        int ret = _rpc_server->AddService(file_service,
                                          brpc::ServiceOwnership::SERVER_OWNS_SERVICE);
        if (ret == -1) {
            LOG_FATAL("failed to add the RPC service");
            abort();
        }
        brpc::ServerOptions options;
        options.idle_timeout_sec = timeout;
        options.num_threads = num_threads;
        ret = _rpc_server->Start(port, &options);
        if (ret == -1) {
            LOG_FATAL("failed to start the RPC server on port {}", port);
            abort();
        }
    }

    // Registers with etcd.
    // This MUST run after make_rpc_server: registering means announcing "I can
    // serve traffic now". Registering first would open a window where the node
    // is discoverable but not yet listening, so callers that resolve the
    // address and connect get refused. The correct ordering is be-ready-then-
    // announce (register after ready); on shutdown it is the reverse --
    // deregister first, then stop serving.
    void make_reg_object(const std::string &reg_host, const std::string &service_name,
                         const std::string &access_host) {
        _reg_client = std::make_shared<Registry>(reg_host);
        _reg_client->registry(service_name, access_host);
    }

    // Completeness check: never hand back a half-assembled server.
    FileServer::ptr build() {
        if (!_rpc_server) {
            LOG_FATAL("the RPC server module has not been initialized");
            abort();
        }
        if (!_reg_client) {
            LOG_FATAL("the service registration module has not been initialized");
            abort();
        }
        return std::make_shared<FileServer>(_reg_client, _rpc_server);
    }

private:
    Registry::ptr _reg_client;
    std::shared_ptr<brpc::Server> _rpc_server;
};

}  // namespace chat_im
