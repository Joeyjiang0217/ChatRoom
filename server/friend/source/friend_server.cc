// Friend service entry point.
//
//     ./friend_server --flagfile=../friend/friend.conf
#include <gflags/gflags.h>

#include "friend_server.hpp"
#include "logger.hpp"

// --- logging -----------------------------------------------------------------
DEFINE_bool(run_mode, false,
            "run mode: false = debug (log to terminal), true = release (log to file)");
DEFINE_string(log_file, "", "log output file, used in release mode");
DEFINE_int32(log_level, 0, "log level, used in release mode");

// --- mysql -------------------------------------------------------------------
DEFINE_string(mysql_host, "127.0.0.1", "MySQL host");
DEFINE_int32(mysql_port, 3306, "MySQL port");
DEFINE_string(mysql_user, "chat_im", "MySQL user");
DEFINE_string(mysql_pswd, "",
              "MySQL password -- pass via --flagfile, never on the command line");
DEFINE_string(mysql_db, "chat_im", "MySQL database");
DEFINE_string(mysql_cset, "utf8mb4",
              "connection charset; utf8mb3 (MySQL's \"utf8\") cannot store emoji, and a "
              "group name may contain one -- the failure is at the connection level even "
              "when the column is utf8mb4");
DEFINE_int32(mysql_pool_count, 4, "MySQL connection pool size");

// --- upstreams ---------------------------------------------------------------
DEFINE_string(user_service, "/service/user_service",
              "the service that owns identity; every request resolves its session here");
DEFINE_string(message_service, "/service/message_service",
              "the service that owns messages; supplies conversation previews only");
DEFINE_int32(breaker_threshold, 5,
             "consecutive TRANSPORT failures before calls to an upstream are skipped; a "
             "business error is not a transport failure and does not count");
DEFINE_int64(breaker_cooldown_ms, 10000,
             "how long a breaker stays open before letting one probe through");

// --- rpc / registration ------------------------------------------------------
DEFINE_int32(listen_port, 10006, "port the RPC server listens on");
DEFINE_int32(idle_timeout, -1,
             "idle connection timeout in seconds (-1 disables it); NOT a per-call deadline");
DEFINE_int32(rpc_threads, 4,
             "requested number of RPC worker threads (brpc only ever raises this)");
DEFINE_string(access_host, "127.0.0.1:10006",
              "externally reachable address of this instance");
DEFINE_string(registry_host, "http://127.0.0.1:2379", "service registry address");
DEFINE_string(base_service, "/service", "root directory for service registration");
DEFINE_string(instance_name, "/friend_service/instance-1", "name of this instance");
DEFINE_int32(shutdown_grace_ms, 1000,
             "pause between withdrawing from etcd and refusing traffic, so watchers see "
             "the instance leave while it is still serving normally");

int main(int argc, char *argv[]) {
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(FLAGS_run_mode, FLAGS_log_file, FLAGS_log_level);

    // ⚠️ brpc's --graceful_quit_on_sigterm defaults to FALSE: it installs a
    // handler for SIGINT only, and SIGTERM takes the default action, which
    // terminates the process outright. Every real stop signal -- docker stop,
    // kubectl delete, systemctl stop -- is SIGTERM, so without this line the
    // ordered shutdown would never run in a real deployment: the etcd key would
    // linger until its lease expired and in-flight RPCs would be cut off.
    //
    // It must be set before the first IsAskedToQuit(), which is what installs
    // the handler.
    google::SetCommandLineOptionWithMode("graceful_quit_on_sigterm", "true",
                                         google::SET_FLAG_IF_DEFAULT);

    chat_im::FriendServerBuilder builder;
    builder.make_mysql_object(FLAGS_mysql_user, FLAGS_mysql_pswd, FLAGS_mysql_host,
                              FLAGS_mysql_db, FLAGS_mysql_port, FLAGS_mysql_pool_count,
                              FLAGS_mysql_cset);
    builder.make_discovery_object(FLAGS_registry_host, FLAGS_base_service,
                                  FLAGS_user_service, FLAGS_message_service,
                                  FLAGS_breaker_threshold, FLAGS_breaker_cooldown_ms);
    builder.make_rpc_server(static_cast<uint16_t>(FLAGS_listen_port), FLAGS_idle_timeout,
                            static_cast<uint8_t>(FLAGS_rpc_threads));
    builder.make_reg_object(FLAGS_registry_host, FLAGS_base_service + FLAGS_instance_name,
                            FLAGS_access_host);

    auto server = builder.build(FLAGS_shutdown_grace_ms);
    LOG_INFO("friend service ready on {} as {}{}", FLAGS_listen_port, FLAGS_base_service,
             FLAGS_instance_name);
    server->start();
    return 0;
}
