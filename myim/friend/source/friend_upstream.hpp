#pragma once
// The friend service's two outbound dependencies, each behind a circuit breaker.
//
//   UserClient    -- resolves a session to a user (every request), turns ids into
//                    profiles (every list), and forwards a search to the service
//                    that owns the index.
//   MessageClient -- the last message of each session, for conversation previews.
//
// ── Why these are wrapped at all ───────────────────────────────────────────
//
// Both are synchronous calls made from a brpc worker thread. When a dependency
// stops answering rather than refusing, every request here pays a full connect-
// plus-timeout budget while holding a worker -- and brpc runs nine of them. Nine
// such calls in flight is the whole service stalled, with every health check
// still green. A breaker turns that into an immediate, cheap failure.
//
// ── ★ Three outcomes, and only one of them counts as a fault ───────────────
//
// Every call here distinguishes transport failure (unreachable, timeout: the
// breaker counts it) from a business `success=false` (reached and answering, so
// the breaker counts a SUCCESS). Counting business errors would let a
// caller-side bug -- a malformed request rejected every time -- disable a
// perfectly healthy dependency for everybody.
#include <brpc/channel.h>
#include <brpc/controller.h>

#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base.pb.h"
#include "message.pb.h"
#include "user.pb.h"

#include "breaker.hpp"
#include "channel.hpp"
#include "logger.hpp"

namespace chat_im {

// Resolving a session has three outcomes, and the difference is visible to the
// user: "your session expired, log in again" versus "we cannot check right now".
// Collapsing them tells everyone to log in again during an outage of a service
// that has nothing to do with their credentials -- and, worse, a client that
// obeys will try to log in through the same unavailable service.
enum class AuthStatus { Ok, Invalid, Unavailable };

struct AuthResult {
    AuthStatus  status = AuthStatus::Unavailable;  // fail-closed default
    std::string user_id;

    bool ok() const { return status == AuthStatus::Ok; }
};

class UserClient {
public:
    using ptr = std::shared_ptr<UserClient>;

    UserClient(const ServiceManager::ptr &channels, std::string service_name,
               int breaker_threshold, long long breaker_cooldown_ms)
        : _channels(channels), _service(std::move(service_name)),
          _breaker("user-service", breaker_threshold, breaker_cooldown_ms) {}

    Breaker &breaker() { return _breaker; }

    // ★ Called on EVERY request. This service keeps no session state of its own:
    // the user service owns sessions, and reaching into its Redis instead -- which
    // is what the reference gateway does -- would freeze that storage choice
    // across two more services.
    AuthResult authenticate(const std::string &rid, const std::string &session_id) {
        AuthResult res;
        auto channel = _channels->choose(_service);
        if (!channel) {
            // Deliberately before the breaker is consulted. A half-open breaker
            // hands out exactly one probe and waits for its result; taking that
            // probe and then returning without calling anything would leave it
            // waiting for ever.
            LOG_ERROR("{} no available instance of {}", rid, _service);
            return res;  // Unavailable
        }
        if (!_breaker.allow()) {
            LOG_WARN("{} breaker open for {}; refusing without calling", rid, _service);
            return res;  // Unavailable
        }

        UserService_Stub stub(channel.get());
        AuthenticateSessionReq req;
        AuthenticateSessionRsp rsp;
        req.set_request_id(rid);
        req.set_session_id(session_id);
        brpc::Controller cntl;
        stub.AuthenticateSession(&cntl, &req, &rsp, nullptr);
        if (cntl.Failed()) {
            _breaker.onFailure();
            LOG_ERROR("{} session resolution failed: {}", rid, cntl.ErrorText());
            return res;  // Unavailable
        }
        _breaker.onSuccess();
        if (!rsp.success()) {
            // Reached and answering: the session really is not valid.
            res.status = AuthStatus::Invalid;
            return res;
        }
        res.status  = AuthStatus::Ok;
        res.user_id = rsp.user_id();
        return res;
    }

    // Ids to profiles, one batch call per page.
    //
    // ⚠️ Partial success is part of the contract: ids that do not resolve are
    // ABSENT from the map rather than mapping to a blank profile. Callers must
    // therefore use find(), never operator[] -- the reference's conversation list
    // uses operator[] and so renders a deleted friend's session with an empty
    // name and no avatar, reporting success.
    bool profiles(const std::string &rid, const std::vector<std::string> &uids,
                  std::unordered_map<std::string, UserInfo> *out) {
        if (uids.empty()) return true;
        auto channel = _channels->choose(_service);
        if (!channel) {
            LOG_ERROR("{} no available instance of {}", rid, _service);
            return false;
        }
        if (!_breaker.allow()) {
            LOG_WARN("{} breaker open for {}; degrading without calling", rid, _service);
            return false;
        }

        UserService_Stub stub(channel.get());
        GetMultiUserInfoReq req;
        GetMultiUserInfoRsp rsp;
        req.set_request_id(rid);
        for (const auto &id : uids) req.add_user_id_list(id);
        brpc::Controller cntl;
        stub.GetMultiUserInfo(&cntl, &req, &rsp, nullptr);
        if (cntl.Failed()) {
            _breaker.onFailure();
            LOG_ERROR("{} profile lookup failed: {}", rid, cntl.ErrorText());
            return false;
        }
        _breaker.onSuccess();
        if (!rsp.success()) {
            LOG_ERROR("{} profile lookup refused: {}", rid, rsp.errmsg());
            return false;
        }
        for (const auto &kv : rsp.users_info()) out->emplace(kv.first, kv.second);
        return true;
    }

    // Does this user exist? Answered with the same batch call, because a separate
    // "exists" RPC would be a second way to ask one question.
    //
    // Three outcomes again: `*exists` is only meaningful when this returns true.
    bool exists(const std::string &rid, const std::string &uid, bool *found) {
        std::unordered_map<std::string, UserInfo> got;
        if (!profiles(rid, {uid}, &got)) return false;
        *found = (got.find(uid) != got.end());
        return true;
    }

    // Forwarded to the service that owns the index.
    //
    // ★ This service does NOT query Elasticsearch. In the reference the user
    // service writes that index and the friend service reads it, so one index has
    // two owners and its mapping cannot change without deploying both together.
    // The caller's own session is forwarded, so the user service applies its own
    // authorization and excludes the caller from the results.
    bool search(const std::string &rid, const std::string &session_id,
                const std::string &keyword, int size, std::vector<UserInfo> *out) {
        out->clear();
        auto channel = _channels->choose(_service);
        if (!channel) {
            LOG_ERROR("{} no available instance of {}", rid, _service);
            return false;
        }
        if (!_breaker.allow()) {
            LOG_WARN("{} breaker open for {}; refusing search", rid, _service);
            return false;
        }

        UserService_Stub stub(channel.get());
        UserSearchReq req;
        UserSearchRsp rsp;
        req.set_request_id(rid);
        req.set_session_id(session_id);
        req.set_keyword(keyword);
        req.set_size(size);
        brpc::Controller cntl;
        stub.UserSearch(&cntl, &req, &rsp, nullptr);
        if (cntl.Failed()) {
            _breaker.onFailure();
            LOG_ERROR("{} user search failed: {}", rid, cntl.ErrorText());
            return false;
        }
        _breaker.onSuccess();
        if (!rsp.success()) {
            LOG_ERROR("{} user search refused: {}", rid, rsp.errmsg());
            return false;
        }
        for (const auto &u : rsp.user_info()) out->push_back(u);
        return true;
    }

private:
    ServiceManager::ptr _channels;
    std::string         _service;
    Breaker             _breaker;
};

class MessageClient {
public:
    using ptr = std::shared_ptr<MessageClient>;

    MessageClient(const ServiceManager::ptr &channels, std::string service_name,
                  int breaker_threshold, long long breaker_cooldown_ms)
        : _channels(channels), _service(std::move(service_name)),
          _breaker("message-service", breaker_threshold, breaker_cooldown_ms) {}

    Breaker &breaker() { return _breaker; }

    // ★ ONE call for the whole page.
    //
    // The reference asks the message service for the last message of EACH
    // session, one RPC per session, serially: fifty conversations are fifty round
    // trips, and if the message service is merely slow the conversation list
    // takes fifty timeouts to fail. GetSessionsLastMsg exists precisely to kill
    // that N+1 -- it was added to message.proto while building the message
    // service, and this is its first caller.
    bool lastMessages(const std::string &rid, const std::string &uid,
                      const std::vector<std::string> &ssids,
                      std::unordered_map<std::string, MessageInfo> *out) {
        if (ssids.empty()) return true;
        auto channel = _channels->choose(_service);
        if (!channel) {
            LOG_ERROR("{} no available instance of {}", rid, _service);
            return false;
        }
        if (!_breaker.allow()) {
            LOG_WARN("{} breaker open for {}; list without previews", rid, _service);
            return false;
        }

        MsgStorageService_Stub stub(channel.get());
        GetSessionsLastMsgReq req;
        GetSessionsLastMsgRsp rsp;
        req.set_request_id(rid);
        req.set_user_id(uid);
        for (const auto &s : ssids) req.add_chat_session_id_list(s);
        brpc::Controller cntl;
        stub.GetSessionsLastMsg(&cntl, &req, &rsp, nullptr);
        if (cntl.Failed()) {
            _breaker.onFailure();
            LOG_ERROR("{} last-message lookup failed: {}", rid, cntl.ErrorText());
            return false;
        }
        _breaker.onSuccess();
        if (!rsp.success()) {
            LOG_ERROR("{} last-message lookup refused: {}", rid, rsp.errmsg());
            return false;
        }
        for (const auto &kv : rsp.last_msg()) out->emplace(kv.first, kv.second);
        // `partial` on that response means some previews could not be assembled
        // there. It is propagated rather than swallowed: the caller reports one
        // `partial` flag to the client, and "some previews are missing" is the
        // same statement wherever it originated.
        return !rsp.partial();
    }

private:
    ServiceManager::ptr _channels;
    std::string         _service;
    Breaker             _breaker;
};

}  // namespace chat_im
