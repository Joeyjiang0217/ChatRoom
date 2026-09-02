// User service entry point.
//
//     ./user_server --flagfile=../user/user.conf
#include <curl/curl.h>
#include <gflags/gflags.h>

#include "logger.hpp"
#include "user_server.hpp"

// --- logging -----------------------------------------------------------------
DEFINE_bool(run_mode, false,
            "run mode: false = debug (log to terminal), true = release (log to file)");
DEFINE_string(log_file, "", "log output file, used in release mode");
DEFINE_int32(log_level, 0, "log level, used in release mode");

// --- mysql -------------------------------------------------------------------
DEFINE_string(mysql_host, "127.0.0.1", "MySQL host");
DEFINE_int32(mysql_port, 3306, "MySQL port");
DEFINE_string(mysql_user, "chat_im", "MySQL user");
DEFINE_string(mysql_pswd, "", "MySQL password -- pass via --flagfile, never on the command line");
DEFINE_string(mysql_db, "chat_im", "MySQL database");
DEFINE_string(mysql_cset, "utf8mb4",
              "connection charset; utf8mb3 (MySQL's \"utf8\") cannot store emoji, and the "
              "failure is at the connection level even when the column is utf8mb4");
DEFINE_int32(mysql_pool_count, 4, "MySQL connection pool size");

// --- redis -------------------------------------------------------------------
DEFINE_string(redis_host, "127.0.0.1", "Redis host");
DEFINE_int32(redis_port, 6379, "Redis port");
DEFINE_int32(redis_db, 0, "Redis database");
DEFINE_string(redis_pswd, "", "Redis password, empty when the server requires none");
DEFINE_int32(redis_connect_timeout_ms, 300,
             "connect timeout; redis-plus-plus defaults to waiting forever, which would "
             "park an RPC worker on every session lookup if Redis stopped answering");
DEFINE_int32(redis_socket_timeout_ms, 300, "socket timeout, same reasoning");
DEFINE_int32(redis_pool_size, 12,
             "connection pool size; at least one per RPC worker, and brpc runs nine or "
             "more regardless of --rpc_threads");
DEFINE_int32(session_ttl_seconds, 604800, "how long a login session stays valid");

// --- sms provider --------------------------------------------------------------
DEFINE_string(sms_access_key_id, "", "provider access key id");
DEFINE_string(sms_access_key_secret, "", "provider access key secret");
DEFINE_string(sms_sign_name, "", "approved SMS signature");
DEFINE_string(sms_template_code, "", "approved SMS template code");
DEFINE_string(sms_endpoint, "dypnsapi.aliyuncs.com", "provider endpoint host");
DEFINE_int32(sms_timeout_ms, 5000, "per-call timeout for the provider");
DEFINE_int32(sms_max_per_phone, 5, "verification codes allowed per phone per window");
DEFINE_int32(sms_window_seconds, 3600, "rate limit window");
DEFINE_int32(sms_breaker_threshold, 3,
             "consecutive provider outages before calls to it are skipped; a wrong "
             "verification code is not an outage and does not count");
DEFINE_int64(sms_breaker_cooldown_ms, 30000,
             "how long the breaker stays open before letting one probe through");
DEFINE_string(sms_manual_test_phone, "", "used only by sms_manual_check, never here");

// --- elasticsearch -------------------------------------------------------------
DEFINE_string(es_host, "http://127.0.0.1:9200/", "Elasticsearch URL");
DEFINE_string(es_index, "chat_im_user", "Elasticsearch index for user search");

// --- rpc / registration ----------------------------------------------------------
DEFINE_int32(listen_port, 10005, "port the RPC server listens on");
DEFINE_int32(idle_timeout, -1,
             "idle connection timeout in seconds (-1 disables it); NOT a per-call deadline");
DEFINE_int32(rpc_threads, 4,
             "requested number of RPC worker threads (brpc only ever raises this)");
DEFINE_string(access_host, "127.0.0.1:10005", "externally reachable address of this instance");
DEFINE_string(registry_host, "http://127.0.0.1:2379", "service registry address");
DEFINE_string(base_service, "/service", "root directory for service registration");
DEFINE_string(instance_name, "/user_service/instance-1", "name of this instance");
DEFINE_int32(shutdown_grace_ms, 1000,
             "pause between withdrawing from etcd and refusing traffic, so watchers see "
             "the instance leave while it is still serving normally");
DEFINE_int32(repair_interval_ms, 30000,
             "how often to retry index creation and drain the index backlog");

int main(int argc, char *argv[]) {
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(FLAGS_run_mode, FLAGS_log_file, FLAGS_log_level);

    // ⚠️ brpc's --graceful_quit_on_sigterm defaults to FALSE: it installs a
    // handler for SIGINT only, and SIGTERM takes the default action, which
    // terminates the process outright. Every real stop signal -- docker stop,
    // kubectl delete, systemctl stop -- is SIGTERM, so without this line the
    // ordered shutdown below would never run in a real deployment: the etcd key
    // would linger until its lease expired and in-flight RPCs would be cut off
    // mid-call.
    //
    // It must be set before the first IsAskedToQuit(), which is what installs
    // the handler.
    google::SetCommandLineOptionWithMode("graceful_quit_on_sigterm", "true",
                                         google::SET_FLAG_IF_DEFAULT);

    // libcurl 7.81's curl_global_init is not thread safe (7.84 is). Both the
    // Elasticsearch client and the SMS client reach the network through curl
    // from brpc worker threads, so relying on the implicit init inside
    // curl_easy_init would race on the first concurrent requests.
    curl_global_init(CURL_GLOBAL_ALL);

    chat_im::UserServerBuilder builder;
    builder.make_mysql_object(FLAGS_mysql_user, FLAGS_mysql_pswd, FLAGS_mysql_host,
                              FLAGS_mysql_db, FLAGS_mysql_port, FLAGS_mysql_pool_count,
                              FLAGS_mysql_cset);
    builder.make_redis_object(FLAGS_redis_host, FLAGS_redis_port, FLAGS_redis_db,
                              FLAGS_redis_pswd, FLAGS_redis_connect_timeout_ms,
                              FLAGS_redis_socket_timeout_ms, FLAGS_redis_pool_size,
                              FLAGS_session_ttl_seconds, FLAGS_sms_max_per_phone,
                              FLAGS_sms_window_seconds);
    builder.make_es_object({FLAGS_es_host}, FLAGS_es_index);
    builder.make_sms_object(FLAGS_sms_access_key_id, FLAGS_sms_access_key_secret,
                            FLAGS_sms_sign_name, FLAGS_sms_template_code,
                            FLAGS_sms_endpoint, FLAGS_sms_timeout_ms,
                            FLAGS_sms_breaker_threshold, FLAGS_sms_breaker_cooldown_ms);
    builder.make_rpc_server(static_cast<uint16_t>(FLAGS_listen_port), FLAGS_idle_timeout,
                            static_cast<uint8_t>(FLAGS_rpc_threads));
    builder.make_reg_object(FLAGS_registry_host, FLAGS_base_service + FLAGS_instance_name,
                            FLAGS_access_host);

    auto server = builder.build(FLAGS_shutdown_grace_ms, FLAGS_repair_interval_ms);
    LOG_INFO("user service ready on {} as {}{}", FLAGS_listen_port, FLAGS_base_service,
             FLAGS_instance_name);
    server->start();

    curl_global_cleanup();
    return 0;
}
