// Entry point of the message transmit service.
//
// Configuration comes from a flagfile, not from defaults baked in here: the
// MySQL and RabbitMQ passwords must not live in the source (they end up in git
// history forever) nor in argv (where `ps` shows them to every local user). See
// transmit.conf.example.
#include <gflags/gflags.h>

#include "logger.hpp"
#include "transmit_server.hpp"

DEFINE_bool(run_mode, false, "run mode: false = debug (log to terminal), true = release (log to file)");
DEFINE_string(log_file, "", "log output file, used in release mode");
DEFINE_int32(log_level, 0, "log level, used in release mode");

// --- mysql -------------------------------------------------------------------
// Read-only here: the service reads chat_session_member and owns no table.
DEFINE_string(mysql_host, "127.0.0.1", "MySQL host");
DEFINE_int32(mysql_port, 3306, "MySQL port");
DEFINE_string(mysql_user, "chat_im", "MySQL user");
DEFINE_string(mysql_pswd, "", "MySQL password -- pass via --flagfile, never on the command line");
DEFINE_string(mysql_db, "chat_im", "MySQL database");
DEFINE_string(mysql_cset, "utf8mb4", "connection charset; utf8mb3 (MySQL's \"utf8\") cannot store emoji");
DEFINE_int32(mysql_pool_count, 4, "MySQL connection pool size");

// --- message queue -----------------------------------------------------------
// ⚠️ These MUST match the storage service's flags exactly. Both ends declare the
// same topology, and durability plus dead-letter arguments are fixed when an
// entity is created -- a mismatch is PRECONDITION_FAILED at startup, not a
// silent divergence. The _v2 suffix marks the generation declared durable.
DEFINE_string(mq_host, "127.0.0.1:5672", "RabbitMQ host");
DEFINE_string(mq_user, "guest", "RabbitMQ user");
DEFINE_string(mq_pswd, "", "RabbitMQ password -- pass via --flagfile");
DEFINE_string(mq_exchange, "chat_im_msg_exchange_v2", "exchange to publish to");
DEFINE_string(mq_queue, "chat_im_msg_queue_v2", "queue the storage service consumes");
DEFINE_string(mq_binding_key, "chat_im_msg", "binding/routing key");
DEFINE_string(mq_dlx_exchange, "chat_im_msg_dlx_v2", "dead-letter exchange");
DEFINE_string(mq_dlq_queue, "chat_im_msg_dlq_v2", "dead-letter queue");

// --- rpc / registration ------------------------------------------------------
DEFINE_int32(listen_port, 10004, "port the RPC server listens on");
DEFINE_int32(idle_timeout, -1, "idle connection timeout in seconds (-1 disables it); NOT a per-call deadline");
DEFINE_int32(rpc_threads, 4, "requested number of RPC worker threads (brpc only ever raises this)");
DEFINE_string(access_host, "127.0.0.1:10004", "externally reachable address of this instance");
DEFINE_string(registry_host, "http://127.0.0.1:2379", "service registry address");
DEFINE_string(base_service, "/service", "root directory for service registration");
DEFINE_string(instance_name, "/transmit_service/instance-1", "name of this instance");

DEFINE_int32(shutdown_grace_ms, 1000,
             "pause after withdrawing from etcd, so watchers see it before requests are refused");

int main(int argc, char *argv[]) {
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(FLAGS_run_mode, FLAGS_log_file, FLAGS_log_level);

    // ★ brpc only installs a SIGTERM handler when this flag is on, and it
    // DEFAULTS TO FALSE -- SIGINT (Ctrl-C) is handled, SIGTERM is not. Since
    // docker stop, kubectl delete and systemctl stop all send SIGTERM, leaving
    // the default means the ordered shutdown in transmit_server.hpp never runs
    // in a real deployment: the etcd key is not withdrawn, and in-flight RPCs
    // are cut off mid-publish.
    //
    // SET_FLAG_IF_DEFAULT so an explicit --graceful_quit_on_sigterm=false in a
    // flagfile still wins. It must be set before the first IsAskedToQuit(),
    // which is what installs the handler.
    google::SetCommandLineOptionWithMode("graceful_quit_on_sigterm", "true",
                                         google::SET_FLAG_IF_DEFAULT);

    // The call order below IS the startup gate; see transmit_server.hpp for what
    // each step guarantees to the next.
    chat_im::TransmitServerBuilder builder;
    builder.make_mysql_object(FLAGS_mysql_user, FLAGS_mysql_pswd, FLAGS_mysql_host,
                              FLAGS_mysql_db, FLAGS_mysql_port, FLAGS_mysql_pool_count,
                              FLAGS_mysql_cset);
    builder.make_mq_object(FLAGS_mq_user, FLAGS_mq_pswd, FLAGS_mq_host,
                           FLAGS_mq_exchange, FLAGS_mq_queue, FLAGS_mq_binding_key,
                           FLAGS_mq_dlx_exchange, FLAGS_mq_dlq_queue);
    builder.make_rpc_server(static_cast<uint16_t>(FLAGS_listen_port), FLAGS_idle_timeout,
                            static_cast<uint8_t>(FLAGS_rpc_threads));
    builder.make_reg_object(FLAGS_registry_host, FLAGS_base_service + FLAGS_instance_name,
                            FLAGS_access_host);

    auto server = builder.build(FLAGS_shutdown_grace_ms);
    LOG_INFO("transmit service ready on {} as {}{}",
             FLAGS_listen_port, FLAGS_base_service, FLAGS_instance_name);
    server->start();
    return 0;
}
