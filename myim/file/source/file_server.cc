// Entry point of the file storage service:
// parse flags -> init logging -> assemble the server -> run.
//   ./file_server --listen_port=10002 --storage_path=./data/
#include <gflags/gflags.h>
#include "file_server.hpp"

DEFINE_bool(run_mode, false, "run mode: false = debug (log to terminal), true = release (log to file)");
DEFINE_string(log_file, "", "log output file, used in release mode");
DEFINE_int32(log_level, 0, "log level, used in release mode");

DEFINE_string(registry_host, "http://127.0.0.1:2379", "service registry address");
DEFINE_string(base_service, "/service", "root directory for service registration");
DEFINE_string(instance_name, "/file_service/instance-1", "name of this instance");
DEFINE_string(access_host, "127.0.0.1:10002", "externally reachable address of this instance");

DEFINE_string(storage_path, "./data/", "storage root directory for files");

DEFINE_int32(listen_port, 10002, "port the RPC server listens on");
DEFINE_int32(rpc_timeout, -1, "idle connection timeout (-1 disables it)");
DEFINE_int32(rpc_threads, 1, "number of RPC IO threads");

int main(int argc, char *argv[]) {
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(FLAGS_run_mode, FLAGS_log_file, FLAGS_log_level);

    chat_im::FileServerBuilder fsb;
    // Order matters: bring the server up (start listening) before announcing it
    // to etcd.
    fsb.make_rpc_server(FLAGS_listen_port, FLAGS_rpc_timeout, FLAGS_rpc_threads,
                        FLAGS_storage_path);
    fsb.make_reg_object(FLAGS_registry_host, FLAGS_base_service + FLAGS_instance_name,
                        FLAGS_access_host);
    auto server = fsb.build();
    LOG_INFO("FileServer ready: listening on {}, registered as {}", FLAGS_listen_port,
             FLAGS_base_service + FLAGS_instance_name);
    server->start();
    return 0;
}
