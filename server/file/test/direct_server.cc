// Direct-connect server: brpc only, no etcd registration, port from the command
// line. The point is to prove the four business RPCs and the disk I/O are
// correct before layering service discovery on top.
//   ./direct_server --port=10002 --storage_path=./data/
#include <brpc/server.h>
#include <gflags/gflags.h>
#include "file_service.hpp"
#include "logger.hpp"

DEFINE_int32(port, 10002, "port the RPC server listens on");
DEFINE_string(storage_path, "./data/", "storage root directory for files");

int main(int argc, char *argv[]) {
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(false, "", 0);

    brpc::Server server;
    // Stack object plus SERVER_DOESNT_OWN_SERVICE: main owns the lifetime, brpc
    // must not delete it.
    chat_im::FileServiceImpl service(FLAGS_storage_path);
    if (server.AddService(&service, brpc::ServiceOwnership::SERVER_DOESNT_OWN_SERVICE) != 0) {
        LOG_FATAL("failed to add the RPC service");
        return -1;
    }

    brpc::ServerOptions options;
    options.idle_timeout_sec = -1;  // never close idle connections
    options.num_threads = 1;
    if (server.Start(FLAGS_port, &options) != 0) {  // starts listening, returns immediately
        LOG_FATAL("failed to start the RPC server on port {}", FLAGS_port);
        return -1;
    }
    LOG_INFO("direct-connect FileServer listening on {}", FLAGS_port);

    server.RunUntilAskedToQuit();  // block main, otherwise exiting kills the worker threads
    return 0;
}
