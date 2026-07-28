// Entry point of the speech recognition service.
#include <curl/curl.h>
#include <gflags/gflags.h>

#include <fstream>
#include <string>

#include "baidu_asr_client.hpp"
#include "logger.hpp"
#include "speech_server.hpp"

DEFINE_bool(run_mode, false, "run mode: false = debug (log to terminal), true = release (log to file)");
DEFINE_string(log_file, "", "log output file, used in release mode");
DEFINE_int32(log_level, 0, "log level, used in release mode");

DEFINE_string(registry_host, "http://127.0.0.1:2379", "service registry address");
DEFINE_string(base_service, "/service", "root directory for service registration");
DEFINE_string(instance_name, "/speech_service/instance-1", "name of this instance");
DEFINE_string(access_host, "127.0.0.1:10001", "externally reachable address of this instance");

DEFINE_int32(listen_port, 10001, "port the RPC server listens on");
DEFINE_int32(idle_timeout, -1, "idle connection timeout in seconds (-1 disables it); this is NOT a per-call deadline");
DEFINE_int32(rpc_threads, 1, "requested number of RPC worker threads (brpc only ever raises this)");

// Credentials are read from a file that is git-ignored, never from a flag
// default or a committed config. The reference implementation hardcodes them in
// both the source and the config file, so both copies live in version control.
DEFINE_string(secret_file, "./secret.txt",
              "file with three lines: app_id, api_key, secret_key");

// Quota guard. The upstream free tier allows 5 concurrent calls, so the gate is
// set slightly below that. NOTE these are PER PROCESS: with N instances the
// effective global limit is N times this, which is why running more than one
// instance requires dividing the allowance (or moving the limiter into Redis).
DEFINE_int32(max_inflight, 4, "max concurrent upstream recognition calls (per process)");
DEFINE_double(max_qps, 4.0, "max upstream recognition calls per second (per process)");

// The innermost deadline of the whole chain; must stay below this service's own
// budget so that the caller never gives up before we do.
DEFINE_int32(upstream_socket_timeout_ms, 6000, "socket timeout for upstream calls");
DEFINE_int32(upstream_connect_timeout_ms, 3000, "connect timeout for upstream calls");

// Local input limits. Kept far below brpc's 64MB body ceiling so oversized
// payloads produce a readable error instead of a dropped connection.
DEFINE_int64(max_audio_bytes, 2 * 1024 * 1024, "max accepted audio payload in bytes");
DEFINE_int32(max_duration_ms, 60000, "max accepted audio duration; the upstream caps one utterance at 60s");
DEFINE_int32(min_duration_ms, 500, "min accepted audio duration");

namespace {

// Reads app_id / api_key / secret_key, one per line. Trailing whitespace and
// CR are stripped: a stray '\r' from a file edited on Windows produces an
// authentication failure that looks nothing like its cause.
bool LoadSecret(const std::string &path, std::string *app_id, std::string *api_key,
                std::string *secret_key) {
    std::ifstream in(path);
    if (!in.is_open()) {
        LOG_FATAL("cannot open the secret file: {}", path);
        return false;
    }
    if (!std::getline(in, *app_id) || !std::getline(in, *api_key) ||
        !std::getline(in, *secret_key)) {
        LOG_FATAL("malformed secret file {}: expected three lines", path);
        return false;
    }
    auto rstrip = [](std::string *s) {
        while (!s->empty() && (s->back() == '\r' || s->back() == '\n' || s->back() == ' ')) {
            s->pop_back();
        }
    };
    rstrip(app_id);
    rstrip(api_key);
    rstrip(secret_key);
    return !app_id->empty() && !api_key->empty() && !secret_key->empty();
}

}  // namespace

int main(int argc, char *argv[]) {
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(FLAGS_run_mode, FLAGS_log_file, FLAGS_log_level);

    // libcurl requires a one-time global init while the process is still
    // single-threaded; before 7.84 it is not thread safe. The vendor SDK never
    // calls it, relying on curl_easy_init to trigger it implicitly -- which
    // means several brpc workers would race through it on the first burst of
    // concurrent requests.
    curl_global_init(CURL_GLOBAL_ALL);

    std::string app_id, api_key, secret_key;
    if (!LoadSecret(FLAGS_secret_file, &app_id, &api_key, &secret_key)) {
        curl_global_cleanup();
        return -1;
    }

    auto upstream = std::make_shared<chat_im::BaiduAsrClient>(
        app_id, api_key, secret_key, FLAGS_upstream_socket_timeout_ms,
        FLAGS_upstream_connect_timeout_ms);

    chat_im::AudioLimits limits;
    limits.max_bytes = FLAGS_max_audio_bytes;
    limits.max_duration_ms = FLAGS_max_duration_ms;
    limits.min_duration_ms = FLAGS_min_duration_ms;

    chat_im::SpeechServerBuilder builder;
    builder.make_asr_object(upstream, FLAGS_max_inflight, FLAGS_max_qps);
    builder.make_rpc_server(FLAGS_listen_port, FLAGS_idle_timeout, FLAGS_rpc_threads, limits);
    builder.make_reg_object(FLAGS_registry_host, FLAGS_base_service + FLAGS_instance_name,
                            FLAGS_access_host);
    auto server = builder.build();
    server->start();

    curl_global_cleanup();
    return 0;
}
