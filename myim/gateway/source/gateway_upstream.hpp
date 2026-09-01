#pragma once
// The gateway's side of every RPC it makes.
//
// ── ★ One generic call, not thirty hand-written ones ──────────────────────
//
// The gateway forwards thirty routes to six services. Written out, each is the
// same eight lines: pick a channel, consult a breaker, build a stub, set a
// timeout, call, classify the failure, report the outcome to the breaker,
// translate the result. The reference writes those eight lines thirty times.
//
// That is not merely repetitive: it is thirty independent chances to forget the
// timeout, to forget `max_retry`, or to count a business error as a breaker
// failure. Every one of those omissions is invisible in review, because the
// surrounding code looks right.
//
// So there is exactly one `call()` here, parameterised on the stub, the request
// and the response. Adding a route cannot forget anything, because there is
// nothing per-route left to forget.
#include <brpc/channel.h>
#include <brpc/controller.h>

#include <memory>
#include <string>
#include <type_traits>

#include "breaker.hpp"
#include "channel.hpp"
#include "gateway_policy.hpp"
#include "logger.hpp"
#include "text_policy.hpp"
#include "user.pb.h"

namespace chat_im {

// ── Identity injection, decided at compile time ───────────────────────────
//
// ★ Two conventions exist in this system's contracts: user and friend resolve a
// `session_id` themselves; message, transmit, file and speech take a `user_id`
// the gateway has already resolved. Rather than a per-route table saying which
// is which -- a table whose entries can disagree with the .proto -- the gateway
// sets whichever of the two fields the request type HAS.
//
// The property that buys: a client-supplied value in either field is
// overwritten on every authenticated route, and it is impossible to add a route
// that forgets to do it. If the contract gains a field, the injection follows
// automatically; if it loses one, the build still passes and the field is simply
// not set.
namespace detail {

template <typename T, typename = void>
struct HasUserId : std::false_type {};
template <typename T>
struct HasUserId<T, std::void_t<decltype(std::declval<T &>().set_user_id(std::string()))>>
    : std::true_type {};

template <typename T, typename = void>
struct HasSessionId : std::false_type {};
template <typename T>
struct HasSessionId<T, std::void_t<decltype(std::declval<T &>().set_session_id(std::string()))>>
    : std::true_type {};

}  // namespace detail

template <typename Req>
void injectIdentity(Req *req, const std::string &user_id, const std::string &session_id) {
    if constexpr (detail::HasUserId<Req>::value) req->set_user_id(user_id);
    if constexpr (detail::HasSessionId<Req>::value) req->set_session_id(session_id);
}

// Whether the framework may retry this call by itself.
//
// ⚠️ brpc retries by default, with zero backoff, and its whitelist includes
// ECONNRESET and EEOF -- precisely the failures where the server has very likely
// already done the work and only the answer was lost. That is harmless for a
// read and a duplicate for a write.
enum class Retry {
    Allowed,  // reads only
    Never,    // anything with a side effect
};

// One upstream service: its name in etcd, and the breaker guarding calls to it.
class Upstream {
public:
    using ptr = std::shared_ptr<Upstream>;

    Upstream(const ServiceManager::ptr &channels, std::string service_name,
             int breaker_threshold, long long breaker_cooldown_ms, int timeout_ms)
        : _channels(channels), _service(std::move(service_name)),
          _breaker(_service, breaker_threshold, breaker_cooldown_ms),
          _timeout_ms(timeout_ms) {}

    const std::string &name() const { return _service; }
    Breaker &breaker() { return _breaker; }

    // Returns Ok when the RPC completed -- which says nothing about whether the
    // BUSINESS succeeded. `rsp->success()` says that, and the two are reported
    // to the client through different channels (an HTTP status and a body).
    template <typename Stub, typename Req, typename Rsp>
    GwStatus call(const std::string &rid, const char *what,
                  void (Stub::*method)(::google::protobuf::RpcController *, const Req *,
                                       Rsp *, ::google::protobuf::Closure *),
                  const Req &req, Rsp *rsp, Retry retry) {
        auto channel = _channels->choose(_service);
        if (!channel) {
            // ⚠️ Before the breaker is consulted, never after. A half-open
            // breaker hands out exactly one probe and waits for its result;
            // taking the probe and then not calling anything leaves it waiting
            // for ever.
            LOG_ERROR("{} {}: no available instance of {}", rid, what, _service);
            return GwStatus::Unavailable;
        }
        if (!_breaker.allow()) {
            LOG_WARN("{} {}: breaker open for {}; refusing without calling", rid, what,
                     _service);
            return GwStatus::Unavailable;
        }

        Stub stub(channel.get());
        brpc::Controller cntl;
        cntl.set_timeout_ms(_timeout_ms);
        if (retry == Retry::Never) cntl.set_max_retry(0);
        (stub.*method)(&cntl, &req, rsp, nullptr);

        if (cntl.Failed()) {
            _breaker.onFailure();
            LOG_ERROR("{} {} failed: {}", rid, what, cntl.ErrorText());
            return GwStatus::Unavailable;
        }
        // ★ Reached and answering. A business refusal is a SUCCESS as far as the
        // breaker is concerned -- counting it would let one client sending one
        // malformed request repeatedly disable a healthy service for everybody.
        _breaker.onSuccess();
        return GwStatus::Ok;
    }

private:
    ServiceManager::ptr _channels;
    std::string         _service;
    Breaker             _breaker;
    int                 _timeout_ms;
};

// ── The identity check that happens at the edge ───────────────────────────

enum class AuthOutcome { Ok, Invalid, Unavailable };

struct AuthResult {
    AuthOutcome outcome = AuthOutcome::Unavailable;  // fail closed
    std::string user_id;
};

// Resolves a login session, or explains which kind of "no" this is.
//
// ★ The three outcomes are visible to the user and must not be collapsed:
// "log in again" is only true when the session really is invalid. Telling a user
// to log in during an outage of the service that performs logins is advice that
// cannot be followed.
class SessionResolver {
public:
    using ptr = std::shared_ptr<SessionResolver>;

    explicit SessionResolver(const Upstream::ptr &users) : _users(users) {}

    AuthResult resolve(const std::string &rid, const std::string &session_id) {
        AuthResult res;
        // Shape first: an obviously malformed id costs no round trip, and this
        // is the single busiest RPC in the system.
        if (!validSessionId(session_id)) {
            res.outcome = AuthOutcome::Invalid;
            return res;
        }

        AuthenticateSessionReq req;
        AuthenticateSessionRsp rsp;
        req.set_request_id(rid);
        req.set_session_id(session_id);
        const GwStatus st = _users->call(rid, "authenticate", &UserService_Stub::AuthenticateSession,
                                         req, &rsp, Retry::Allowed);
        if (st != GwStatus::Ok) return res;  // Unavailable
        if (!rsp.success()) {
            res.outcome = AuthOutcome::Invalid;
            return res;
        }
        res.outcome = AuthOutcome::Ok;
        res.user_id = rsp.user_id();
        return res;
    }

private:
    Upstream::ptr _users;
};

// Every service the gateway can reach, in one place, so a handler names a
// dependency rather than constructing one.
struct Upstreams {
    Upstream::ptr users;
    Upstream::ptr friends;
    Upstream::ptr messages;
    Upstream::ptr transmit;
    Upstream::ptr files;
    Upstream::ptr speech;
};

}  // namespace chat_im
