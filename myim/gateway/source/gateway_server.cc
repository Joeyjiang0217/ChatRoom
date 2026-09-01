// Gateway entry point.
//
//     ./gateway_server --flagfile=../gateway/gateway.conf
//
// The only process in this system that clients connect to, and the only one that
// speaks HTTP and WebSocket rather than brpc.
#include <gflags/gflags.h>

#include "gateway_server.hpp"
#include "logger.hpp"

// --- logging -----------------------------------------------------------------
DEFINE_bool(run_mode, false,
            "run mode: false = debug (log to terminal), true = release (log to file)");
DEFINE_string(log_file, "", "log output file, used in release mode");
DEFINE_int32(log_level, 0, "log level, used in release mode");

// --- client-facing ports -----------------------------------------------------
DEFINE_string(http_host, "0.0.0.0",
              "address the HTTP server binds to; this is the one process here that is "
              "meant to be reachable from outside the cluster");
DEFINE_int32(http_port, 9000, "HTTP port: every request the client makes");
DEFINE_int32(websocket_port, 9001,
             "WebSocket port: every event the server pushes. A separate port rather than "
             "an upgrade on the HTTP one, so the two can be scaled, firewalled and "
             "load-balanced independently -- they have opposite connection lifetimes");

// --- limits on what a client may send ----------------------------------------
DEFINE_uint64(max_body_bytes, 16ull * 1024 * 1024,
              "largest request body accepted, in bytes. This is the only place in the "
              "system where a limit on an untrusted peer can be applied at all");
DEFINE_int32(http_read_timeout_sec, 30,
             "how long a client may take to send its request before it is dropped");
DEFINE_int32(http_write_timeout_sec, 30, "how long a client may take to read the response");

// --- websocket ---------------------------------------------------------------
DEFINE_int32(ws_handshake_deadline_sec, 10,
             "a socket that has not authenticated within this window is closed; without "
             "it, an unauthenticated connection costs nothing to open and is never "
             "reclaimed");
DEFINE_int32(ws_ping_interval_sec, 60,
             "how often every live connection is pinged. Asks a different question from "
             "the sweep below: not \"is this user still allowed here\" but \"is anyone "
             "still on the other end\". A client that vanishes without closing leaves an "
             "entry that looks live, because a socket nobody writes to reports no error");
DEFINE_int32(ws_session_sweep_sec, 300,
             "how often every live connection's session is re-resolved. Does two jobs: "
             "drops sockets whose session was revoked or expired, and keeps an "
             "idle-but-connected user's session alive, since a socket that merely sits "
             "there never refreshes it");

// --- upstreams ---------------------------------------------------------------
DEFINE_string(user_service, "/service/user_service", "identity and sessions");
DEFINE_string(friend_service, "/service/friend_service", "relationships and conversations");
DEFINE_string(message_service, "/service/message_service", "message history and search");
DEFINE_string(transmit_service, "/service/transmit_service", "accepts and fans out a send");
DEFINE_string(file_service, "/service/file_service", "binary blobs");
DEFINE_string(speech_service, "/service/speech_service", "speech to text");

DEFINE_int32(breaker_threshold, 5,
             "consecutive TRANSPORT failures before calls to an upstream are skipped; a "
             "business error is not a transport failure and does not count");
DEFINE_int64(breaker_cooldown_ms, 10000,
             "how long a breaker stays open before letting one probe through");
DEFINE_int32(rpc_timeout_ms, 3000,
             "per-call deadline for the four services that answer from their own storage");
DEFINE_int32(slow_rpc_timeout_ms, 30000,
             "per-call deadline for the file and speech services: one moves megabytes, "
             "the other waits on a third-party API. One timeout for all six would either "
             "cut these off or let a dead service hold a worker for thirty seconds");

// --- registry ----------------------------------------------------------------
// ★ There is deliberately no --access_host and no --instance_name. The gateway
// never registers itself: nothing in this system discovers a gateway, its
// address is the one address clients are configured with. It is a pure consumer
// of service discovery.
DEFINE_string(registry_host, "http://127.0.0.1:2379", "service registry address");
DEFINE_string(base_service, "/service", "root directory the registry is watched under");

int main(int argc, char *argv[]) {
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(FLAGS_run_mode, FLAGS_log_file, FLAGS_log_level);

    // ⚠️ brpc's --graceful_quit_on_sigterm defaults to FALSE: it handles SIGINT
    // only, and SIGTERM takes the default action and terminates the process.
    // Every real stop signal is SIGTERM, so without this the ordered shutdown
    // never runs in a real deployment -- and here that means every connected
    // client loses its socket without a close frame and only finds out on its
    // next TCP timeout.
    //
    // Must be set before the first IsAskedToQuit(), which is what installs the
    // handler. This process is not a brpc SERVER, but the flag and the handler
    // belong to the library, not to the server class.
    google::SetCommandLineOptionWithMode("graceful_quit_on_sigterm", "true",
                                         google::SET_FLAG_IF_DEFAULT);

    chat_im::GatewayServerBuilder builder;
    chat_im::GatewayServerBuilder::ServiceNames names;
    names.user     = FLAGS_user_service;
    names.friends  = FLAGS_friend_service;
    names.message  = FLAGS_message_service;
    names.transmit = FLAGS_transmit_service;
    names.file     = FLAGS_file_service;
    names.speech   = FLAGS_speech_service;

    builder.make_discovery_object(FLAGS_registry_host, FLAGS_base_service, names,
                                  FLAGS_breaker_threshold, FLAGS_breaker_cooldown_ms,
                                  FLAGS_rpc_timeout_ms, FLAGS_slow_rpc_timeout_ms);
    builder.make_websocket_object(FLAGS_ws_handshake_deadline_sec, FLAGS_ws_session_sweep_sec,
                                  FLAGS_ws_ping_interval_sec);
    builder.make_http_object(static_cast<size_t>(FLAGS_max_body_bytes),
                             FLAGS_http_read_timeout_sec, FLAGS_http_write_timeout_sec);

    auto server = builder.build(FLAGS_http_host, FLAGS_http_port,
                                static_cast<uint16_t>(FLAGS_websocket_port));
    LOG_INFO("gateway ready: http on {}:{}, websocket on {}", FLAGS_http_host,
             FLAGS_http_port, FLAGS_websocket_port);
    server->start();
    return 0;
}
