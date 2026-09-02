// Standalone binary wrapping the user service stub, so it can be registered in
// etcd and discovered like a real instance.
//
// ⚠️ A TEST DOUBLE, not the user service. See fake_user_service.hpp.
//
// The in-process copy inside direct_test covers the storage and query paths;
// this one exists for the discovery-based tests, where the point is that the
// message service finds its upstream through etcd and never hardcodes an
// address. Same class behind both, so the two cannot drift apart.
#include <brpc/server.h>
#include <gflags/gflags.h>

#include <chrono>
#include <thread>

#include "etcd.hpp"
#include "logger.hpp"
#include "fake_user_service.hpp"

DEFINE_bool(run_mode, false, "false: debug logging to stdout; true: release");
DEFINE_string(log_file, "", "log file, release mode only");
DEFINE_int32(log_level, 0, "log level, release mode only");

DEFINE_int32(listen_port, 10004, "port the stub listens on");
DEFINE_bool(with_etcd, true, "register in etcd so discovery-based clients find it");
DEFINE_string(registry_host, "http://127.0.0.1:2379", "etcd address");
DEFINE_string(instance_name, "/service/user_service/instance-1", "key to register under");
DEFINE_string(access_host, "127.0.0.1:10004", "address other services should dial");

// Lets a test drive the failure paths without restarting anything:
//   normal | transport | business | partial
DEFINE_string(fail_mode, "normal", "normal | transport | business | partial");

static chat_im::FakeUserService::Mode parseMode(const std::string &s) {
    using Mode = chat_im::FakeUserService::Mode;
    if (s == "transport") return Mode::Transport;
    if (s == "business")  return Mode::Business;
    if (s == "partial")   return Mode::Partial;
    return Mode::Normal;
}

int main(int argc, char *argv[]) {
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(FLAGS_run_mode, FLAGS_log_file, FLAGS_log_level);

    // Same as the real servers: brpc's SIGTERM handling is off by default, so
    // without this the process is simply terminated and the shutdown path below
    // never runs. See message_server.cc for the full reasoning.
    google::SetCommandLineOptionWithMode("graceful_quit_on_sigterm", "true",
                                         google::SET_FLAG_IF_DEFAULT);

    auto *service = new chat_im::FakeUserService();
    service->setMode(parseMode(FLAGS_fail_mode));

    brpc::Server server;
    if (server.AddService(service, brpc::SERVER_OWNS_SERVICE) != 0) {
        LOG_FATAL("failed to add the user service stub");
        return 1;
    }
    brpc::ServerOptions options;
    options.idle_timeout_sec = -1;
    if (server.Start(FLAGS_listen_port, &options) != 0) {
        LOG_FATAL("failed to listen on port {}", FLAGS_listen_port);
        return 1;
    }

    // Registration last, and only after the server is actually accepting:
    // publishing the key is how the rest of the system learns this instance can
    // serve, so doing it earlier advertises an address that is not ready yet.
    std::shared_ptr<chat_im::Registry> registry;
    if (FLAGS_with_etcd) {
        registry = std::make_shared<chat_im::Registry>(FLAGS_registry_host);
        if (registry->registry(FLAGS_instance_name, FLAGS_access_host) == false) {
            LOG_FATAL("failed to register {} in etcd", FLAGS_instance_name);
            return 1;
        }
        LOG_INFO("user service stub registered as {} -> {} (mode={})",
                 FLAGS_instance_name, FLAGS_access_host, FLAGS_fail_mode);
    }

    // Shuts down the way MessageServer does, deliberately: withdraw from etcd
    // first, then refuse traffic. brpc::Server::RunUntilAskedToQuit() would
    // stop and join before returning, leaving nowhere to sequence the
    // withdrawal -- and it polls once a second, which would dominate the very
    // measurement the shutdown test in message_client is taking.
    while (brpc::IsAskedToQuit() == false) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    // Withdraw explicitly on a planned exit rather than letting the lease
    // expire: a TTL is a detection delay, and there is no reason to make
    // callers wait out a timeout for something this process already knows.
    if (registry) registry->unregister();
    server.Stop(0);
    server.Join();
    return 0;
}
