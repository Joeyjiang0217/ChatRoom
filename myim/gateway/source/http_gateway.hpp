#pragma once
// The client-facing HTTP surface: thirty routes, one implementation.
//
// ── What a route actually is ──────────────────────────────────────────────
//
//   parse the body            -> 400 if it is not this route's message
//   resolve the credential    -> 401 if the session is bad, 503 if unresolvable
//   overwrite the identity    -> whichever of user_id / session_id exists
//   forward                   -> 503 if the service could not be reached
//   answer                    -> 200 with the response, verbatim
//   push                      -> for the five routes that produce events
//
// Every one of those steps is identical across the thirty routes, so it is
// written once. The reference writes it thirty times, and the copies differ:
// some check the session, some do not; some set a timeout, most do not.
//
// ── ★ What this layer deliberately does NOT do ────────────────────────────
//
// It does not rewrite response bodies. Whatever the service answered is what the
// client receives, byte for byte. The reference strips fields out of some
// responses on the way past (the session id from an accepted friend request, the
// session info from a group creation), which means the message a client parses
// is not the message the contract describes and the difference lives only in
// the gateway's source.
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "httplib.h"

#include "file.pb.h"
#include "friend.pb.h"
#include "message.pb.h"
#include "speech.pb.h"
#include "transmit.pb.h"
#include "user.pb.h"

#include "gateway_policy.hpp"
#include "gateway_upstream.hpp"
#include "logger.hpp"
#include "notifier.hpp"

namespace chat_im {

// Whether a route needs a credential at all. Registration and login obviously
// cannot: there is no session yet.
enum class Auth { Public, Required };

class HttpGateway {
public:
    using ptr = std::shared_ptr<HttpGateway>;

    HttpGateway(const Upstreams &up, const SessionResolver::ptr &sessions,
                const std::shared_ptr<INotifier> &notifier, size_t max_body_bytes,
                int read_timeout_sec, int write_timeout_sec)
        : _up(up), _sessions(sessions), _notifier(notifier) {
        // ⚠️ The only process here that reads from an untrusted peer is the only
        // one that can bound what it reads. httplib answers 413 by itself once
        // this is set, before the body is buffered.
        _server.set_payload_max_length(max_body_bytes);
        _server.set_read_timeout(read_timeout_sec, 0);
        _server.set_write_timeout(write_timeout_sec, 0);
        registerRoutes();
    }

    httplib::Server &server() { return _server; }

    bool listen(const std::string &host, int port) {
        LOG_INFO("http gateway listening on {}:{}", host, port);
        return _server.listen(host.c_str(), port);
    }

    void stop() { _server.stop(); }

private:
    // ── The one handler ───────────────────────────────────────────────────
    //
    // `after` runs only when the RPC completed. It receives everything the
    // notification rules need and returns the pushes they produced; returning
    // them rather than sending them is what keeps those rules pure.
    template <typename Stub, typename Req, typename Rsp>
    using AfterFn = std::function<std::vector<Push>(const std::string &rid,
                                                    const std::string &uid,
                                                    const Req &, const Rsp &)>;

    template <typename Stub, typename Req, typename Rsp>
    void route(const char *path, Auth auth, const Upstream::ptr &up,
               void (Stub::*method)(::google::protobuf::RpcController *, const Req *,
                                    Rsp *, ::google::protobuf::Closure *),
               Retry retry, AfterFn<Stub, Req, Rsp> after = nullptr) {
        const std::string what(path);
        _server.Post(path, [this, what, auth, up, method, retry, after](
                               const httplib::Request &http_req, httplib::Response &http_rsp) {
            Rsp rsp;
            Req req;

            if (!req.ParseFromString(http_req.body)) {
                // The route is known, so the response TYPE is known: the client
                // still gets a message it can parse, and the status says why.
                const std::string rid = uuid();
                LOG_WARN("{} {}: body is not a valid request message", rid, what);
                return reply(http_rsp, GwStatus::BadBody, rid, "malformed request body", &rsp);
            }

            const std::string rid = normalizeRequestId(req.request_id());
            req.set_request_id(rid);

            std::string uid, ssid;
            if (auth == Auth::Required) {
                ssid = bearerToken(http_req);
                const AuthResult res = _sessions->resolve(rid, ssid);
                switch (res.outcome) {
                    case AuthOutcome::Ok:
                        uid = res.user_id;
                        break;
                    case AuthOutcome::Invalid:
                        return reply(http_rsp, GwStatus::Unauthenticated, rid,
                                     "session is invalid or expired", &rsp);
                    case AuthOutcome::Unavailable:
                        // ⚠️ NOT "log in again": the credential may be perfectly
                        // good and the service that checks it is not answering.
                        // Advising a login here sends the user at the service
                        // that is already down.
                        return reply(http_rsp, GwStatus::Unavailable, rid,
                                     "service temporarily unavailable", &rsp);
                }
                // ★ Whatever the client put in these fields is discarded. A
                // caller-supplied identity is a claim, not a credential.
                injectIdentity(&req, uid, ssid);
            }

            const GwStatus st = up->call(rid, what.c_str(), method, req, &rsp, retry);
            if (st != GwStatus::Ok) {
                return reply(http_rsp, st, rid, "service temporarily unavailable", &rsp);
            }

            // The service's answer, verbatim. `success=false` in it is a 200:
            // "already friends" is a business outcome, not a protocol failure.
            std::string body;
            rsp.SerializeToString(&body);
            http_rsp.status = httpStatusFor(GwStatus::Ok);
            http_rsp.set_content(body, kContentType);

            if (after) {
                // The response is already COMPOSED, so nothing below can change
                // what the caller is told: a profile lookup that fails degrades
                // the notification, never the answer. (The reference builds its
                // notifications BEFORE composing the response, so there a failed
                // lookup can still change what the caller sees.)
                //
                // ⚠️ It is still on the caller's critical PATH, though: httplib
                // writes the response when this handler returns, so the two
                // routes that resolve a profile here make the caller wait for
                // that RPC. Moving it to a bounded worker pool is the fix, and
                // it is not implemented -- see notes/microservices/17-gateway-diff.md.
                _notifier->push(after(rid, uid, req, rsp));
            }
        });
    }

    // The credential, from `Authorization: Bearer <session_id>`.
    //
    // Returns "" when the header is absent or shaped differently, which the
    // resolver turns into a 401 -- no separate "missing" and "malformed" paths,
    // because the client's remedy is the same for both.
    static std::string bearerToken(const httplib::Request &req) {
        static const std::string kPrefix = "Bearer ";
        if (!req.has_header("Authorization")) return "";
        const std::string v = req.get_header_value("Authorization");
        if (v.size() <= kPrefix.size()) return "";
        if (v.compare(0, kPrefix.size(), kPrefix) != 0) return "";
        return v.substr(kPrefix.size());
    }

    // Every failure still answers with this route's response message, so a
    // client needs one parser per route and never a second one for errors.
    template <typename Rsp>
    static void reply(httplib::Response &http_rsp, GwStatus st, const std::string &rid,
                      const std::string &errmsg, Rsp *rsp) {
        rsp->Clear();
        rsp->set_request_id(rid);
        rsp->set_success(false);
        rsp->set_errmsg(errmsg);
        std::string body;
        rsp->SerializeToString(&body);
        http_rsp.status = httpStatusFor(st);
        http_rsp.set_content(body, kContentType);
    }

    // ── The route table ───────────────────────────────────────────────────
    void registerRoutes() {
        using U = UserService_Stub;
        using F = FriendService_Stub;
        using M = MsgStorageService_Stub;
        using T = MsgTransmitService_Stub;
        using FS = FileService_Stub;
        using SP = SpeechService_Stub;

        // -- user: public. No session exists yet, by definition. --------------
        route<U, PhoneVerifyCodeReq, PhoneVerifyCodeRsp>(
            path::kGetPhoneVerifyCode, Auth::Public, _up.users, &U::GetPhoneVerifyCode,
            Retry::Never);  // sends an SMS: a retry costs the user a second message
        route<U, UserRegisterReq, UserRegisterRsp>(
            path::kUsernameRegister, Auth::Public, _up.users, &U::UserRegister, Retry::Never);
        route<U, UserLoginReq, UserLoginRsp>(
            path::kUsernameLogin, Auth::Public, _up.users, &U::UserLogin, Retry::Never);
        route<U, PhoneRegisterReq, PhoneRegisterRsp>(
            path::kPhoneRegister, Auth::Public, _up.users, &U::PhoneRegister, Retry::Never);
        route<U, PhoneLoginReq, PhoneLoginRsp>(
            path::kPhoneLogin, Auth::Public, _up.users, &U::PhoneLogin, Retry::Never);

        // -- user: authenticated ---------------------------------------------
        // ★ The session to revoke is the one that was authenticated, not one
        // named in the body: injectIdentity overwrites it. Without that, logout
        // is a way to sign anybody out.
        route<U, LogoutReq, LogoutRsp>(
            path::kLogout, Auth::Required, _up.users, &U::Logout, Retry::Never);
        route<U, GetUserInfoReq, GetUserInfoRsp>(
            path::kGetUserInfo, Auth::Required, _up.users, &U::GetUserInfo, Retry::Allowed);
        route<U, SetUserAvatarReq, SetUserAvatarRsp>(
            path::kSetAvatar, Auth::Required, _up.users, &U::SetUserAvatar, Retry::Never);
        route<U, SetUserNicknameReq, SetUserNicknameRsp>(
            path::kSetNickname, Auth::Required, _up.users, &U::SetUserNickname, Retry::Never);
        route<U, SetUserDescriptionReq, SetUserDescriptionRsp>(
            path::kSetDescription, Auth::Required, _up.users, &U::SetUserDescription, Retry::Never);
        route<U, SetUserPhoneNumberReq, SetUserPhoneNumberRsp>(
            path::kSetPhone, Auth::Required, _up.users, &U::SetUserPhoneNumber, Retry::Never);

        // -- friend: reads ----------------------------------------------------
        route<F, GetFriendListReq, GetFriendListRsp>(
            path::kGetFriendList, Auth::Required, _up.friends, &F::GetFriendList, Retry::Allowed);
        route<F, FriendSearchReq, FriendSearchRsp>(
            path::kSearchFriend, Auth::Required, _up.friends, &F::FriendSearch, Retry::Allowed);
        route<F, GetPendingFriendEventListReq, GetPendingFriendEventListRsp>(
            path::kGetPendingEvents, Auth::Required, _up.friends, &F::GetPendingFriendEventList,
            Retry::Allowed);
        route<F, GetChatSessionListReq, GetChatSessionListRsp>(
            path::kGetChatSessionList, Auth::Required, _up.friends, &F::GetChatSessionList,
            Retry::Allowed);
        route<F, GetChatSessionMemberReq, GetChatSessionMemberRsp>(
            path::kGetChatSessionMember, Auth::Required, _up.friends, &F::GetChatSessionMember,
            Retry::Allowed);

        // -- friend: the four routes that produce events ----------------------
        route<F, FriendAddReq, FriendAddRsp>(
            path::kAddFriendApply, Auth::Required, _up.friends, &F::FriendAdd, Retry::Never,
            [this](const std::string &rid, const std::string &uid, const FriendAddReq &req,
                   const FriendAddRsp &rsp) {
                if (!rsp.success()) return std::vector<Push>{};
                // The applicant's profile: the recipient renders a name and an
                // avatar, and it is the caller's own profile, so one batch
                // lookup answers it.
                UserInfo applicant = profileOf(rid, uid);
                return pushesForFriendAdd(rid, req, rsp, applicant);
            });

        route<F, FriendAddProcessReq, FriendAddProcessRsp>(
            path::kAddFriendProcess, Auth::Required, _up.friends, &F::FriendAddProcess,
            Retry::Never,
            [this](const std::string &rid, const std::string &uid, const FriendAddProcessReq &,
                   const FriendAddProcessRsp &rsp) {
                if (!rsp.success() || rsp.applicant_id().empty()) return std::vector<Push>{};
                // Both profiles in ONE call: an accepted request announces the
                // same conversation to two people under two different names.
                std::unordered_map<std::string, UserInfo> got =
                    profilesOf(rid, {rsp.applicant_id(), uid});
                return pushesForFriendAddProcess(rid, rsp, got[rsp.applicant_id()], got[uid]);
            });

        route<F, FriendRemoveReq, FriendRemoveRsp>(
            path::kRemoveFriend, Auth::Required, _up.friends, &F::FriendRemove, Retry::Never,
            [](const std::string &rid, const std::string &uid, const FriendRemoveReq &req,
               const FriendRemoveRsp &rsp) {
                // No profile lookup at all -- see notify.proto. The recipient
                // was this person's friend a moment ago and already has it.
                return pushesForFriendRemove(rid, req, rsp, uid);
            });

        route<F, ChatSessionCreateReq, ChatSessionCreateRsp>(
            path::kCreateChatSession, Auth::Required, _up.friends, &F::ChatSessionCreate,
            Retry::Never,
            [](const std::string &rid, const std::string &uid, const ChatSessionCreateReq &req,
               const ChatSessionCreateRsp &rsp) {
                return pushesForChatSessionCreate(rid, req, rsp, uid);
            });

        // -- message storage: reads -------------------------------------------
        route<M, GetHistoryMsgReq, GetHistoryMsgRsp>(
            path::kGetHistory, Auth::Required, _up.messages, &M::GetHistoryMsg, Retry::Allowed);
        route<M, GetRecentMsgReq, GetRecentMsgRsp>(
            path::kGetRecent, Auth::Required, _up.messages, &M::GetRecentMsg, Retry::Allowed);
        route<M, MsgSearchReq, MsgSearchRsp>(
            path::kSearchHistory, Auth::Required, _up.messages, &M::MsgSearch, Retry::Allowed);

        // -- message transmit: the one call with a side effect on this path ---
        // ⚠️ Retry::Never is not a preference here. This RPC mints an id and
        // publishes to a queue; brpc's default whitelist includes the failures
        // where the server most likely already did both.
        route<T, NewMessageReq, GetTransmitTargetRsp>(
            path::kNewMessage, Auth::Required, _up.transmit, &T::GetTransmitTarget, Retry::Never,
            [](const std::string &rid, const std::string &uid, const NewMessageReq &,
               const GetTransmitTargetRsp &rsp) {
                return pushesForNewMessage(rid, rsp, uid);
            });

        // -- file --------------------------------------------------------------
        route<FS, PrepareUploadReq, PrepareUploadRsp>(
            path::kPrepareUpload, Auth::Required, _up.files, &FS::PrepareUpload, Retry::Allowed);
        route<FS, PutSingleFileReq, PutSingleFileRsp>(
            path::kPutSingleFile, Auth::Required, _up.files, &FS::PutSingleFile, Retry::Never);
        route<FS, PutMultiFileReq, PutMultiFileRsp>(
            path::kPutMultiFile, Auth::Required, _up.files, &FS::PutMultiFile, Retry::Never);
        route<FS, GetSingleFileReq, GetSingleFileRsp>(
            path::kGetSingleFile, Auth::Required, _up.files, &FS::GetSingleFile, Retry::Allowed);
        route<FS, GetMultiFileReq, GetMultiFileRsp>(
            path::kGetMultiFile, Auth::Required, _up.files, &FS::GetMultiFile, Retry::Allowed);

        // -- speech -------------------------------------------------------------
        // Costs money upstream and is not idempotent from the vendor's side.
        route<SP, SpeechRecognitionReq, SpeechRecognitionRsp>(
            path::kSpeechRecognition, Auth::Required, _up.speech, &SP::SpeechRecognition,
            Retry::Never);
    }

    // ── Profile lookups made for notifications only ───────────────────────
    //
    // ⚠️ These run AFTER the client has been answered. If the user service is
    // unreachable the push is skipped or goes out with an empty profile; it must
    // never turn a successful friend request into a failed one.
    std::unordered_map<std::string, UserInfo> profilesOf(const std::string &rid,
                                                         const std::vector<std::string> &ids) {
        std::unordered_map<std::string, UserInfo> out;
        if (ids.empty()) return out;
        GetMultiUserInfoReq req;
        GetMultiUserInfoRsp rsp;
        req.set_request_id(rid);
        for (const auto &id : ids) req.add_user_id_list(id);
        const GwStatus st = _up.users->call(rid, "profiles for notification",
                                            &UserService_Stub::GetMultiUserInfo, req, &rsp,
                                            Retry::Allowed);
        if (st != GwStatus::Ok || !rsp.success()) {
            LOG_WARN("{} could not resolve profiles for a notification; sending ids only", rid);
            for (const auto &id : ids) out[id].set_user_id(id);
            return out;
        }
        for (const auto &kv : rsp.users_info()) out.emplace(kv.first, kv.second);
        // An id the user service did not return still needs an entry, or the
        // notification would be addressed to nobody.
        for (const auto &id : ids) {
            if (out.find(id) == out.end()) out[id].set_user_id(id);
        }
        return out;
    }

    UserInfo profileOf(const std::string &rid, const std::string &uid) {
        auto got = profilesOf(rid, {uid});
        return got[uid];
    }

    Upstreams               _up;
    SessionResolver::ptr    _sessions;
    std::shared_ptr<INotifier> _notifier;
    httplib::Server         _server;
};

}  // namespace chat_im
