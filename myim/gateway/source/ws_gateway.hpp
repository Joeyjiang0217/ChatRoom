#pragma once
// The event socket: the only thing in this system that pushes.
//
// ── The handshake ─────────────────────────────────────────────────────────
//
// A client connects and sends exactly one message, ever: ClientAuthReq. The
// gateway resolves it, answers ClientAuthRsp, and registers the socket. After
// that the traffic is one-way.
//
// ★ The reference never answers, so its client cannot tell "authenticated" from
// "not looked at yet" from "about to be disconnected".
//
// ── ⚠️ Two things a socket that nobody bounds will do to you ──────────────
//
//   1. An unauthenticated connection that is never closed is free memory and a
//      free file descriptor for anyone who can open a TCP connection. Sockets
//      that do not authenticate within a deadline are reaped.
//   2. A login session expires, and it slides its expiry only when it is USED --
//      which a socket sitting there does not do. So every connection's session
//      is re-resolved periodically. That does two jobs with one call: it drops
//      sockets whose session was revoked or has expired, and it keeps the
//      session of an idle-but-connected user alive.
//
// The reference does neither, and its WebSocket close handler is the ONLY thing
// that ever clears the user service's login flag -- so any path that misses the
// handler (a crash, a rolling deploy, a client killed before the socket opens)
// locks that user out permanently.
#include <websocketpp/config/asio_no_tls.hpp>
#include <websocketpp/server.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "gateway.pb.h"
#include "notify.pb.h"

#include "connection_registry.hpp"
#include "gateway_policy.hpp"
#include "gateway_upstream.hpp"
#include "logger.hpp"
#include "notifier.hpp"

namespace chat_im {

using ws_server_t = websocketpp::server<websocketpp::config::asio>;

class WsGateway : public INotifier {
public:
    using ptr = std::shared_ptr<WsGateway>;
    using hdl_t = websocketpp::connection_hdl;

    struct Options {
        int handshake_deadline_sec = 10;
        int sweep_interval_sec     = 300;
        // ⚠️ Without this, a client that VANISHES -- a phone that walks out of
        // coverage, a NAT binding that expires -- leaves an entry in the
        // registry that looks live. Nothing detects it, because a socket nobody
        // writes to produces no error: the gateway only pushes to that user
        // occasionally, and TCP will not report the loss until it does.
        int ping_interval_sec      = 60;
    };

    WsGateway(const ConnectionRegistry::ptr &registry, const SessionResolver::ptr &sessions,
              Options opts)
        : _registry(registry), _sessions(sessions), _opts(opts) {
        // websocketpp's default access log prints a line per frame. The gateway
        // already logs at the request level, with a correlation id; this would
        // add volume without adding information.
        _server.clear_access_channels(websocketpp::log::alevel::all);
        // ⚠️ `rerror` is deliberately NOT enabled. websocketpp logs every client
        // that disappears without a close handshake -- a phone losing signal, an
        // app killed -- as a recoverable error, and at any real connection count
        // that is a steady stream of ERROR lines describing normal behaviour.
        // The close handler below records the same fact at the level it deserves.
        _server.set_error_channels(websocketpp::log::elevel::warn |
                                   websocketpp::log::elevel::fatal);
        _server.init_asio();
        _server.set_reuse_addr(true);

        _server.set_open_handler([this](hdl_t h) { onOpen(h); });
        _server.set_close_handler([this](hdl_t h) { onClose(h); });
        _server.set_message_handler(
            [this](hdl_t h, ws_server_t::message_ptr m) { onMessage(h, m); });
        // A connection that does not answer a ping within the transport's pong
        // timeout is gone, whatever TCP still believes.
        _server.set_pong_timeout_handler([this](hdl_t h, const std::string &) {
            std::string uid;
            if (_registry->userOf(h, &uid)) {
                LOG_INFO("connection for user {} stopped answering pings; closing", uid);
            }
            closeConnection(h, websocketpp::close::status::going_away, "no pong");
        });
    }

    ~WsGateway() override { stop(); }

    // ── INotifier ──────────────────────────────────────────────────────────
    //
    // Called from brpc/httplib worker threads, not from the event loop.
    // websocketpp's send() takes the connection's state and write locks and
    // refuses cleanly on a socket that is no longer open, so this is safe from
    // any thread -- unlike the AMQP client elsewhere in this project, which is
    // single-threaded by design and had to be given a queue.
    void push(const std::vector<Push> &pushes) override {
        for (const auto &p : pushes) {
            hdl_t hdl;
            if (!_registry->handleOf(p.recipient, &hdl)) {
                // Offline. Best effort, by contract: not queued, not retried.
                LOG_DEBUG("{} recipient {} is not connected; dropping notification",
                          p.message.request_id(), p.recipient);
                continue;
            }
            std::string payload;
            if (!p.message.SerializeToString(&payload)) {
                LOG_ERROR("{} could not serialize a notification for {}",
                          p.message.request_id(), p.recipient);
                continue;
            }
            websocketpp::lib::error_code ec;
            _server.send(hdl, payload, websocketpp::frame::opcode::binary, ec);
            if (ec) {
                // A socket that closed between the lookup and the send. Normal.
                LOG_DEBUG("{} notification to {} not delivered: {}",
                          p.message.request_id(), p.recipient, ec.message());
            }
        }
    }

    // ── Lifecycle ──────────────────────────────────────────────────────────

    void listen(uint16_t port) {
        _server.listen(port);
        _server.start_accept();
        LOG_INFO("websocket gateway listening on {}", port);
    }

    // Blocks. The maintenance thread is started here so that it never outlives
    // the loop it works alongside.
    void run() {
        _maintenance = std::thread([this] { maintenanceLoop(); });
        _server.run();
    }

    void stop() {
        if (_stopped.exchange(true)) return;
        {
            std::lock_guard<std::mutex> lock(_wake_mutex);
            _wake.notify_all();
        }
        if (_maintenance.joinable()) _maintenance.join();

        websocketpp::lib::error_code ec;
        _server.stop_listening(ec);
        // Close every live socket before stopping the loop. Dropping the loop
        // with connections still open leaves clients waiting for a close frame
        // that will never come, and they only find out on their next TCP timeout.
        for (const auto &c : _registry->snapshot()) {
            closeConnection(c.hdl, websocketpp::close::status::going_away, "server shutting down");
        }
        _server.stop();
    }

    ws_server_t &server() { return _server; }
    size_t pendingCount() {
        std::lock_guard<std::mutex> lock(_pending_mutex);
        return _pending.size();
    }

private:
    void onOpen(hdl_t hdl) {
        std::lock_guard<std::mutex> lock(_pending_mutex);
        _pending[hdl] = nowMs();
    }

    void onClose(hdl_t hdl) {
        {
            std::lock_guard<std::mutex> lock(_pending_mutex);
            _pending.erase(hdl);
        }
        // Safe to call for a socket that was already evicted: unbind removes
        // this handle only, and only if the user still points at it.
        _registry->unbind(hdl);
    }

    void onMessage(hdl_t hdl, const ws_server_t::message_ptr &msg) {
        // ⚠️ Exactly one message is expected on this socket, ever. A second one
        // is a client that has misunderstood the protocol, and answering it
        // would mean maintaining a request surface here that gateway.proto does
        // not describe.
        if (_registry->isBound(hdl)) {
            LOG_WARN("unexpected message on an authenticated socket; closing");
            closeConnection(hdl, websocketpp::close::status::policy_violation,
                            "this socket accepts no messages after authentication");
            return;
        }

        ClientAuthReq req;
        if (!req.ParseFromString(msg->get_payload())) {
            closeConnection(hdl, websocketpp::close::status::invalid_payload,
                            "expected a ClientAuthReq");
            return;
        }
        const std::string rid = normalizeRequestId(req.request_id());

        const AuthResult auth = _sessions->resolve(rid, req.session_id());
        if (auth.outcome != AuthOutcome::Ok) {
            // ⚠️ Same two failures as on the HTTP side, kept apart for the same
            // reason: "log in again" is only true when the session is the
            // problem. Here it also decides whether the client should reconnect
            // (unavailable) or stop trying until the user logs in (invalid).
            const bool invalid = auth.outcome == AuthOutcome::Invalid;
            replyAuth(hdl, rid, false,
                      invalid ? "session is invalid or expired"
                              : "service temporarily unavailable",
                      "");
            closeConnection(hdl,
                            invalid ? websocketpp::close::status::policy_violation
                                    : websocketpp::close::status::try_again_later,
                            invalid ? "authentication failed" : "cannot authenticate right now");
            return;
        }

        const auto bound = _registry->bind(hdl, auth.user_id, req.session_id());
        {
            std::lock_guard<std::mutex> lock(_pending_mutex);
            _pending.erase(hdl);
        }
        replyAuth(hdl, rid, true, "", auth.user_id);
        LOG_INFO("{} websocket authenticated for user {}", rid, auth.user_id);

        // ★ Outside the registry's lock, deliberately: close() can run the close
        // handler synchronously, and that handler calls back into the registry.
        if (bound.evicted) {
            closeConnection(bound.evicted_hdl, websocketpp::close::status::policy_violation,
                            "signed in from another connection");
        }
    }

    void replyAuth(hdl_t hdl, const std::string &rid, bool ok, const std::string &errmsg,
                   const std::string &uid) {
        ClientAuthRsp rsp;
        rsp.set_request_id(rid);
        rsp.set_success(ok);
        rsp.set_errmsg(errmsg);
        rsp.set_user_id(uid);
        std::string payload;
        rsp.SerializeToString(&payload);
        websocketpp::lib::error_code ec;
        _server.send(hdl, payload, websocketpp::frame::opcode::binary, ec);
        if (ec) LOG_DEBUG("{} could not answer the handshake: {}", rid, ec.message());
    }

    void closeConnection(hdl_t hdl, websocketpp::close::status::value code,
                         const std::string &reason) {
        websocketpp::lib::error_code ec;
        _server.close(hdl, code, reason, ec);
        if (ec) LOG_DEBUG("close failed (already gone?): {}", ec.message());
    }

    // ── Maintenance ────────────────────────────────────────────────────────

    void maintenanceLoop() {
        // Ticks faster than the sweep interval so the handshake deadline is
        // enforced with roughly its own resolution rather than the sweep's.
        const auto tick = std::chrono::seconds(std::max(
            1, std::min({_opts.handshake_deadline_sec, _opts.sweep_interval_sec,
                         _opts.ping_interval_sec})));
        long long last_sweep = nowMs();
        long long last_ping = nowMs();
        while (!_stopped.load()) {
            {
                std::unique_lock<std::mutex> lock(_wake_mutex);
                if (_wake.wait_for(lock, tick, [this] { return _stopped.load(); })) break;
            }
            reapUnauthenticated();
            if (nowMs() - last_ping >= _opts.ping_interval_sec * 1000LL) {
                pingEveryone();
                last_ping = nowMs();
            }
            if (nowMs() - last_sweep >= _opts.sweep_interval_sec * 1000LL) {
                revalidateSessions();
                last_sweep = nowMs();
            }
        }
    }

    // Liveness, which is a different question from validity: the session sweep
    // asks "is this user still allowed to be here", this asks "is anyone still
    // on the other end". A socket can pass one and fail the other.
    void pingEveryone() {
        for (const auto &conn : _registry->snapshot()) {
            websocketpp::lib::error_code ec;
            _server.ping(conn.hdl, "", ec);
            if (ec) {
                // The write itself failed: the connection is already gone and
                // its close handler either has run or is about to.
                LOG_DEBUG("ping to user {} failed: {}", conn.user_id, ec.message());
            }
        }
    }

    void reapUnauthenticated() {
        const long long deadline_ms = _opts.handshake_deadline_sec * 1000LL;
        const long long now = nowMs();
        std::vector<hdl_t> expired;
        {
            std::lock_guard<std::mutex> lock(_pending_mutex);
            for (const auto &kv : _pending) {
                if (now - kv.second >= deadline_ms) expired.push_back(kv.first);
            }
        }
        for (const auto &h : expired) {
            LOG_WARN("closing a socket that did not authenticate within {}s",
                     _opts.handshake_deadline_sec);
            closeConnection(h, websocketpp::close::status::policy_violation,
                            "no authentication");
        }
    }

    void revalidateSessions() {
        // A copy, so the round trips below hold no lock.
        for (const auto &conn : _registry->snapshot()) {
            const std::string rid = uuid();
            const AuthResult auth = _sessions->resolve(rid, conn.session_id);
            switch (auth.outcome) {
                case AuthOutcome::Ok:
                    // The resolve also slid the session's expiry, which is the
                    // second half of why this loop exists.
                    break;
                case AuthOutcome::Invalid:
                    LOG_INFO("{} session for user {} is no longer valid; closing its socket",
                             rid, conn.user_id);
                    closeConnection(conn.hdl, websocketpp::close::status::policy_violation,
                                    "session expired");
                    break;
                case AuthOutcome::Unavailable:
                    // ⚠️ Leave it alone. Disconnecting every user because the
                    // user service blinked would turn a dependency outage into a
                    // reconnect storm against that same dependency.
                    LOG_WARN("{} cannot revalidate sessions right now; keeping connections", rid);
                    return;
            }
        }
    }

    ConnectionRegistry::ptr _registry;
    SessionResolver::ptr    _sessions;
    Options                 _opts;
    ws_server_t             _server;

    std::mutex _pending_mutex;
    std::map<hdl_t, long long, std::owner_less<hdl_t>> _pending;  // hdl -> opened at (ms)

    std::atomic<bool>       _stopped{false};
    std::thread             _maintenance;
    std::mutex              _wake_mutex;
    std::condition_variable _wake;
};

}  // namespace chat_im
