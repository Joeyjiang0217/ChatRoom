// Entry point of the message storage service.
//
// Configuration is read from a flagfile rather than from defaults baked in
// here: see message.conf.example for why (in short, the reference
// implementation puts the production MySQL password in the source, and passing
// it as an argv element instead only moves it somewhere every local user can
// read it with `ps`).
#include <curl/curl.h>
#include <gflags/gflags.h>

#include "logger.hpp"
#include "message_server.hpp"

DEFINE_bool(run_mode, false, "run mode: false = debug (log to terminal), true = release (log to file)");
DEFINE_string(log_file, "", "log output file, used in release mode");
DEFINE_int32(log_level, 0, "log level, used in release mode");

// --- storage -----------------------------------------------------------------
DEFINE_string(mysql_host, "127.0.0.1", "MySQL host");
DEFINE_int32(mysql_port, 3306, "MySQL port");
DEFINE_string(mysql_user, "chat_im", "MySQL user");
DEFINE_string(mysql_pswd, "", "MySQL password -- pass via --flagfile, never on the command line");
DEFINE_string(mysql_db, "chat_im", "MySQL database");
DEFINE_string(mysql_cset, "utf8mb4", "connection charset; utf8mb3 (MySQL's \"utf8\") cannot store emoji");
DEFINE_int32(mysql_pool_count, 4, "MySQL connection pool size");

DEFINE_string(es_host, "http://127.0.0.1:9200/", "Elasticsearch URL");
DEFINE_string(es_index, "chat_im_message", "Elasticsearch index for message search");

// --- message queue -----------------------------------------------------------
DEFINE_string(mq_host, "127.0.0.1:5672", "RabbitMQ host");
DEFINE_string(mq_user, "guest", "RabbitMQ user");
DEFINE_string(mq_pswd, "guest", "RabbitMQ password");
// ⚠️ The `_v2` suffixes are not decoration. Exchanges and queues are now
// declared durable, and durability is fixed when an entity is created: declaring
// an existing transient entity as durable fails with PRECONDITION_FAILED, and
// declareComponents() abort()s on a declaration error. Reusing the v1 names
// would therefore not "upgrade" anything -- the new build would crash-loop
// against entities the old build created. Changing a declaration-time property
// means a new name, every time.
//
// The binding key keeps its name: it is a routing argument, not a declared
// entity, so nothing about it is fixed at creation.
DEFINE_string(mq_exchange, "chat_im_msg_exchange_v2", "exchange to bind");
DEFINE_string(mq_queue, "chat_im_msg_queue_v2", "queue to consume from");
DEFINE_string(mq_binding_key, "chat_im_msg", "binding key");
DEFINE_string(mq_dlx_exchange, "chat_im_msg_dlx_v2", "dead-letter exchange");
DEFINE_string(mq_dlq_queue, "chat_im_msg_dlq_v2", "dead-letter queue");
DEFINE_int32(mq_prefetch, 16, "max unacknowledged messages the broker may push at once");

// --- rpc / discovery ---------------------------------------------------------
DEFINE_int32(listen_port, 10003, "port the RPC server listens on");
DEFINE_int32(idle_timeout, -1, "idle connection timeout in seconds (-1 disables it); NOT a per-call deadline");
DEFINE_int32(rpc_threads, 4, "requested number of RPC worker threads (brpc only ever raises this)");
DEFINE_string(access_host, "127.0.0.1:10003", "externally reachable address of this instance");
DEFINE_string(registry_host, "http://127.0.0.1:2379", "service registry address");
DEFINE_string(base_service, "/service", "root directory for service registration");
DEFINE_string(instance_name, "/message_service/instance-1", "name of this instance");
DEFINE_string(user_service, "/service/user_service", "service to resolve sender profiles through");

// --- resilience --------------------------------------------------------------
DEFINE_int32(user_breaker_threshold, 3,
             "consecutive transport failures before calls to the user service are skipped");
DEFINE_int64(user_breaker_cooldown_ms, 5000,
             "how long the breaker stays open before letting one probe through");
DEFINE_int32(shutdown_grace_ms, 1000,
             "pause between withdrawing from etcd and refusing traffic, so callers "
             "have a moment to stop routing here");

int main(int argc, char *argv[]) {
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(FLAGS_run_mode, FLAGS_log_file, FLAGS_log_level);

    // ★ Without this, none of the ordered shutdown in message_server.hpp ever
    // runs in production.
    //
    // brpc treats only Ctrl-C as a quit request: its own flag for SIGTERM
    // (graceful_quit_on_sigterm) defaults to FALSE, so SIGTERM keeps its
    // default action and terminates the process on the spot. Every container
    // runtime and init system stops a process with SIGTERM -- docker stop,
    // kubectl delete, systemctl stop -- which means the careful sequencing
    // below would be exercised only by a human pressing Ctrl-C, and never once
    // during an actual deployment.
    //
    // What is lost each time: the etcd key is not withdrawn, so callers keep
    // discovering this instance until the lease expires; in-flight RPCs are cut
    // off mid-response; and the queue consumer is killed rather than drained
    // (that last one costs no data -- an unacknowledged message is redelivered
    // -- but it does guarantee redeliveries on every single deploy).
    //
    // SET_FLAG_IF_DEFAULT so an explicit --graceful_quit_on_sigterm=false in a
    // flagfile still wins; this only changes the default we inherit.
    google::SetCommandLineOptionWithMode("graceful_quit_on_sigterm", "true",
                                         google::SET_FLAG_IF_DEFAULT);

    // Once, while the process is still single-threaded. elasticlient reaches
    // Elasticsearch through cpr, which wraps libcurl, and curl_global_init is
    // not thread safe before 7.84 -- relying on the implicit initialization
    // inside curl_easy_init means several RPC workers race through it on the
    // first burst of concurrent requests.
    curl_global_init(CURL_GLOBAL_ALL);

    // The call order below IS the startup gate; see message_server.hpp for what
    // each step guarantees to the one after it.
    chat_im::MessageServerBuilder builder;
    builder.make_mysql_object(FLAGS_mysql_user, FLAGS_mysql_pswd, FLAGS_mysql_host,
                              FLAGS_mysql_db, FLAGS_mysql_port, FLAGS_mysql_pool_count,
                              FLAGS_mysql_cset);
    builder.make_es_object({FLAGS_es_host}, FLAGS_es_index);
    builder.make_discovery_object(FLAGS_registry_host, FLAGS_base_service, FLAGS_user_service);
    builder.make_rpc_server(static_cast<uint16_t>(FLAGS_listen_port), FLAGS_idle_timeout,
                            static_cast<uint8_t>(FLAGS_rpc_threads),
                            FLAGS_user_breaker_threshold, FLAGS_user_breaker_cooldown_ms);
    builder.make_mq_object(FLAGS_mq_user, FLAGS_mq_pswd, FLAGS_mq_host,
                           FLAGS_mq_exchange, FLAGS_mq_queue, FLAGS_mq_binding_key,
                           FLAGS_mq_dlx_exchange, FLAGS_mq_dlq_queue,
                           static_cast<uint16_t>(FLAGS_mq_prefetch));
    builder.make_reg_object(FLAGS_registry_host, FLAGS_base_service + FLAGS_instance_name,
                            FLAGS_access_host);

    auto server = builder.build(FLAGS_shutdown_grace_ms);
    server->start();  // blocks until SIGINT/SIGTERM, then shuts down in order

    curl_global_cleanup();
    return 0;
}
