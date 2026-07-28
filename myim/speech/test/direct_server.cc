// Direct-connect speech server: real RPC stack, real business logic, real
// throttle -- but a FAKE upstream. No etcd, no credentials, no spending.
//
// Why this exists: it separates "is the request path correct" from "is service
// discovery working", so a failure points at exactly one of them. It is also
// the only way to exercise upstream failure modes (quota exhausted, silence,
// rate limiting) over a real RPC connection.
//   ./speech_direct_server
#include <brpc/server.h>
#include <gflags/gflags.h>

#include <memory>
#include <string>

#include "audio.hpp"
#include "etcd.hpp"
#include "fake_asr_client.hpp"
#include "logger.hpp"
#include "speech_service.hpp"
#include "throttled_asr_client.hpp"

DEFINE_bool(run_mode, false, "run mode: false = debug (log to terminal), true = release");
DEFINE_string(log_file, "", "log output file, used in release mode");
DEFINE_int32(log_level, 0, "log level, used in release mode");
DEFINE_int32(listen_port, 10001, "port the RPC server listens on");
DEFINE_int32(fake_latency_ms, 0, "artificial upstream latency, to exercise the concurrency gate");
DEFINE_int32(max_inflight, 4, "max concurrent upstream calls");
DEFINE_double(max_qps, 100.0, "max upstream calls per second");

// Optional etcd registration. It lives here rather than as a switch on the
// production server because a "pretend to be real" flag in production code is
// how test-only behaviour ends up shipping. With it, the discovery-based test
// client can exercise registration, round-robin and lease expiry against fake
// upstreams -- at zero cost.
DEFINE_bool(with_etcd, false, "also register this instance with etcd");
DEFINE_string(registry_host, "http://127.0.0.1:2379", "service registry address");
DEFINE_string(base_service, "/service", "root directory for service registration");
DEFINE_string(instance_name, "/speech_service/instance-1", "name of this instance");
DEFINE_string(access_host, "127.0.0.1:10001", "externally reachable address of this instance");

namespace chat_im {

// A fake upstream that reports back what it was handed, and that can be steered
// into specific failures by the caller.
//
// The steering channel is `user_id`, because a test client can set it through
// the normal contract -- no side channel or control RPC is needed. It is
// confined to this test binary and never reachable from the production server,
// which builds a BaiduAsrClient instead.
class ScriptedFakeAsrClient : public IAsrClient {
public:
    AsrOutcome Recognize(const AsrRequest &req) override {
        if (_latency_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(_latency_ms));
        }
        if (req.user_id == "force_silence")  return AsrOutcome::Fail(NO_SPEECH_DETECTED,
                                                                    "no speech detected in the audio");
        if (req.user_id == "force_quota")    return AsrOutcome::Fail(QUOTA_EXHAUSTED,
                                                                    "upstream error 3305: pv too much");
        if (req.user_id == "force_timeout")  return AsrOutcome::Fail(UPSTREAM_TIMEOUT,
                                                                    "upstream transport failure (result unknown)");
        if (req.user_id == "force_auth")     return AsrOutcome::Fail(UPSTREAM_AUTH_FAILED,
                                                                    "upstream error 3302");

        // Echo the fields that had to survive proto -> service -> client, so
        // the client can assert the plumbing rather than just the happy path.
        // The checksum proves the audio arrived byte for byte, including any
        // '\0' and 0xFF -- a plain length check would not.
        uint32_t sum = 0;
        for (unsigned char c : req.audio) sum = sum * 131u + c;
        return AsrOutcome::Ok("bytes=" + std::to_string(req.audio.size()) +
                                  ";rate=" + std::to_string(req.sample_rate) +
                                  ";format=" + std::to_string(static_cast<int>(req.format)) +
                                  ";lang=" + std::to_string(static_cast<int>(req.language)) +
                                  ";cuid=" + req.user_id +
                                  ";sum=" + std::to_string(sum),
                              "fake-sn");
    }

    void SetLatency(int ms) { _latency_ms = ms; }

private:
    int _latency_ms = 0;
};

}  // namespace chat_im

int main(int argc, char *argv[]) {
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(FLAGS_run_mode, FLAGS_log_file, FLAGS_log_level);

    auto fake = std::make_shared<chat_im::ScriptedFakeAsrClient>();
    fake->SetLatency(FLAGS_fake_latency_ms);
    // Same decorator as production: the throttle is exercised here too.
    auto throttled = std::make_shared<chat_im::ThrottledAsrClient>(fake, FLAGS_max_inflight,
                                                                  FLAGS_max_qps);

    brpc::Server server;
    chat_im::AudioLimits limits;
    auto *service = new chat_im::SpeechServiceImpl(throttled, limits);
    if (server.AddService(service, brpc::ServiceOwnership::SERVER_OWNS_SERVICE) == -1) {
        LOG_FATAL("failed to add the RPC service");
        return -1;
    }
    brpc::ServerOptions options;
    options.idle_timeout_sec = -1;
    if (server.Start(FLAGS_listen_port, &options) == -1) {
        LOG_FATAL("failed to start the RPC server on port {}", FLAGS_listen_port);
        return -1;
    }
    LOG_INFO("direct speech server listening on {} (fake upstream, max_inflight={}, max_qps={})",
             FLAGS_listen_port, FLAGS_max_inflight, FLAGS_max_qps);

    // Registration comes last, for the same reason as in production: it
    // announces "ready to serve", so doing it earlier would expose a node that
    // is not yet listening. The Registry must outlive the loop below -- letting
    // it go out of scope stops lease renewal and the entry vanishes.
    chat_im::Registry::ptr reg;
    if (FLAGS_with_etcd) {
        reg = std::make_shared<chat_im::Registry>(FLAGS_registry_host);
        reg->registry(FLAGS_base_service + FLAGS_instance_name, FLAGS_access_host);
        LOG_INFO("registered as {}{} -> {}", FLAGS_base_service, FLAGS_instance_name,
                 FLAGS_access_host);
    }

    server.RunUntilAskedToQuit();
    return 0;
}
