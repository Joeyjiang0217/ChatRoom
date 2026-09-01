#pragma once
// The gateway's decisions, as pure functions.
//
// ── Why this file exists ──────────────────────────────────────────────────
//
// Almost everything a gateway does is I/O: read a socket, call an RPC, write a
// socket. The part that is actually a DECISION is small, and it is the part
// that can be wrong in ways nobody notices:
//
//   · which HTTP status a failure deserves,
//   · which users must be told about an event that just happened, and
//   · what exactly to tell each of them -- which is not the same message for
//     everyone, because a one-to-one conversation is displayed as the OTHER
//     person and there are two "other persons" in it.
//
// Pulling those out means they can be tested exhaustively with no HTTP server,
// no WebSocket and no upstream running. What is left in the I/O layers is
// forwarding, which is uniform and reviewable by reading.
#include <string>
#include <unordered_set>
#include <vector>

#include "base.pb.h"
#include "friend.pb.h"
#include "notify.pb.h"
#include "transmit.pb.h"

#include "utils.hpp"

namespace chat_im {

// ── Route paths ────────────────────────────────────────────────────────────
// One definition of the client-facing contract, shared by the server and by the
// tests -- a test that hardcodes its own copy of a path passes when the server
// is listening on a different one.
namespace path {
// user
inline constexpr char kGetPhoneVerifyCode[] = "/service/user/get_phone_verify_code";
inline constexpr char kUsernameRegister[]   = "/service/user/username_register";
inline constexpr char kUsernameLogin[]      = "/service/user/username_login";
inline constexpr char kPhoneRegister[]      = "/service/user/phone_register";
inline constexpr char kPhoneLogin[]         = "/service/user/phone_login";
inline constexpr char kLogout[]             = "/service/user/logout";
inline constexpr char kGetUserInfo[]        = "/service/user/get_user_info";
inline constexpr char kSetAvatar[]          = "/service/user/set_avatar";
inline constexpr char kSetNickname[]        = "/service/user/set_nickname";
inline constexpr char kSetDescription[]     = "/service/user/set_description";
inline constexpr char kSetPhone[]           = "/service/user/set_phone";
// friend
inline constexpr char kGetFriendList[]      = "/service/friend/get_friend_list";
inline constexpr char kSearchFriend[]       = "/service/friend/search_friend";
inline constexpr char kRemoveFriend[]       = "/service/friend/remove_friend";
inline constexpr char kAddFriendApply[]     = "/service/friend/add_friend_apply";
inline constexpr char kGetPendingEvents[]   = "/service/friend/get_pending_friend_events";
inline constexpr char kAddFriendProcess[]   = "/service/friend/add_friend_process";
inline constexpr char kGetChatSessionList[] = "/service/friend/get_chat_session_list";
inline constexpr char kCreateChatSession[]  = "/service/friend/create_chat_session";
inline constexpr char kGetChatSessionMember[] = "/service/friend/get_chat_session_member";
// message storage
inline constexpr char kGetHistory[]         = "/service/message_storage/get_history";
inline constexpr char kGetRecent[]          = "/service/message_storage/get_recent";
inline constexpr char kSearchHistory[]      = "/service/message_storage/search_history";
// message transmit
inline constexpr char kNewMessage[]         = "/service/message_transmit/new_message";
// file
inline constexpr char kPrepareUpload[]      = "/service/file/prepare_upload";
inline constexpr char kPutSingleFile[]      = "/service/file/put_single_file";
inline constexpr char kPutMultiFile[]       = "/service/file/put_multi_file";
inline constexpr char kGetSingleFile[]      = "/service/file/get_single_file";
inline constexpr char kGetMultiFile[]       = "/service/file/get_multi_file";
// speech
inline constexpr char kSpeechRecognition[]  = "/service/speech/recognition";

inline constexpr int kRouteCount = 30;
}  // namespace path

// ── Bounds ─────────────────────────────────────────────────────────────────

// ⚠️ The gateway is the only process here that reads bytes from an untrusted
// peer, so it is the only place a body limit can be enforced at all. The
// services behind it validate their own payloads, but by then the gateway has
// already buffered whatever was sent.
//
// 16 MiB: above the file service's own per-file ceiling, so a legitimate upload
// is never refused HERE for a reason the file service would have explained
// better, and far below anything that threatens the process.
inline constexpr size_t kMaxBodyBytes = 16u * 1024u * 1024u;

// A client-supplied correlation id is echoed into logs and into notifications,
// so it is bounded and checked like any other displayed string.
inline constexpr size_t kMaxRequestIdLen = 64;

// ── Failure classification ─────────────────────────────────────────────────

// ★ The distinction the reference does not make: a request that was REFUSED is
// not the same as a request that could not be ATTEMPTED.
enum class GwStatus {
    Ok,               // the route ran; the body says what the business decided
    BadBody,          // not a valid instance of this route's request message
    Unauthenticated,  // no session, malformed session, expired or revoked
    PayloadTooLarge,
    Unavailable,      // a service this route needs could not be reached
};

inline int httpStatusFor(GwStatus s) {
    switch (s) {
        case GwStatus::Ok:              return 200;
        case GwStatus::BadBody:         return 400;
        case GwStatus::Unauthenticated: return 401;
        case GwStatus::PayloadTooLarge: return 413;
        case GwStatus::Unavailable:     return 503;
    }
    return 500;
}

// The one content type in play. Binary protobuf both ways.
inline constexpr char kContentType[] = "application/x-protobuf";

// ── Correlation id ─────────────────────────────────────────────────────────

// Keep the client's id when it is usable, mint one when it is not.
//
// Keeping it is what lets a user hand over "request 7f3c..." from a bug report
// and have it match a log line. Bounding and sanitising it is why it can be
// written into a log at all: it is attacker-controlled text.
inline std::string normalizeRequestId(const std::string &supplied) {
    if (supplied.empty() || supplied.size() > kMaxRequestIdLen) return uuid();
    for (unsigned char c : supplied) {
        if (c < 0x20 || c == 0x7f) return uuid();
    }
    return supplied;
}

// ── Notification assembly ──────────────────────────────────────────────────

// One notification and who it is for. Recipients are user ids; whether any of
// them is connected is decided later, by the registry.
struct Push {
    std::string   recipient;
    NotifyMessage message;
};

namespace detail {
inline NotifyMessage newEnvelope(const std::string &rid, NotifyType type) {
    NotifyMessage m;
    m.set_request_id(rid);
    m.set_type(type);
    m.set_sent_at_ms(nowMs());
    return m;
}
}  // namespace detail

// Somebody applied to add `req.respondent_id()`.
//
// The applicant's profile is passed in rather than looked up here: fetching it
// is I/O, and a rule that performs I/O cannot be tested without a network.
inline std::vector<Push> pushesForFriendAdd(const std::string &rid,
                                            const FriendAddReq &req,
                                            const FriendAddRsp &rsp,
                                            const UserInfo &applicant) {
    std::vector<Push> out;
    if (!rsp.success()) return out;  // nothing happened; nobody is told

    Push p;
    p.recipient = req.respondent_id();
    p.message = detail::newEnvelope(rid, NotifyType::FRIEND_ADD_APPLY);
    auto *body = p.message.mutable_friend_add_apply();
    body->mutable_applicant()->CopyFrom(applicant);
    body->set_event_id(rsp.event_id());
    out.push_back(std::move(p));
    return out;
}

// An application was settled. Up to THREE pushes, and they are not the same
// message.
//
// ★ On acceptance both sides get a "new conversation" event, and the SAME
// conversation is named differently for each of them: a one-to-one chat is
// displayed as the other person. That asymmetry is the reason this is a
// function with two profiles in it rather than one message broadcast twice.
//
// `respondent` is the caller -- the person who just pressed accept or reject.
inline std::vector<Push> pushesForFriendAddProcess(const std::string &rid,
                                                   const FriendAddProcessRsp &rsp,
                                                   const UserInfo &applicant,
                                                   const UserInfo &respondent) {
    std::vector<Push> out;
    if (!rsp.success()) return out;
    if (rsp.applicant_id().empty()) return out;  // nothing to address it to

    {
        Push p;
        p.recipient = rsp.applicant_id();
        p.message = detail::newEnvelope(rid, NotifyType::FRIEND_ADD_PROCESS);
        auto *body = p.message.mutable_friend_add_process();
        // ⚠️ `rsp.agreed()` -- what the application IS -- not what this call
        // asked for. A retry that loses to an earlier reject must not announce
        // an acceptance that never happened.
        body->set_agreed(rsp.agreed());
        body->mutable_respondent()->CopyFrom(respondent);
        out.push_back(std::move(p));
    }

    if (!rsp.agreed()) return out;

    // The applicant's view of the new conversation: it is called by the
    // respondent's name.
    {
        Push p;
        p.recipient = rsp.applicant_id();
        p.message = detail::newEnvelope(rid, NotifyType::CHAT_SESSION_CREATE);
        auto *info = p.message.mutable_new_chat_session()->mutable_chat_session_info();
        info->set_chat_session_id(rsp.chat_session_id());
        info->set_kind(SessionKind::SINGLE);
        info->set_name(respondent.nickname());
        info->set_avatar_id(respondent.avatar_id());
        info->set_peer_id(respondent.user_id());
        out.push_back(std::move(p));
    }
    // ...and the respondent's view of the very same conversation, called by the
    // applicant's name.
    {
        Push p;
        p.recipient = respondent.user_id();
        p.message = detail::newEnvelope(rid, NotifyType::CHAT_SESSION_CREATE);
        auto *info = p.message.mutable_new_chat_session()->mutable_chat_session_info();
        info->set_chat_session_id(rsp.chat_session_id());
        info->set_kind(SessionKind::SINGLE);
        info->set_name(applicant.nickname());
        info->set_avatar_id(applicant.avatar_id());
        info->set_peer_id(applicant.user_id());
        out.push_back(std::move(p));
    }
    return out;
}

// `caller` removed `peer`. Only the peer is told, and only which id dropped
// them -- see notify.proto for why no profile is fetched for this one.
inline std::vector<Push> pushesForFriendRemove(const std::string &rid,
                                               const FriendRemoveReq &req,
                                               const FriendRemoveRsp &rsp,
                                               const std::string &caller) {
    std::vector<Push> out;
    if (!rsp.success()) return out;
    if (req.peer_id().empty() || req.peer_id() == caller) return out;

    Push p;
    p.recipient = req.peer_id();
    p.message = detail::newEnvelope(rid, NotifyType::FRIEND_REMOVE);
    p.message.mutable_friend_remove()->set_peer_id(caller);
    out.push_back(std::move(p));
    return out;
}

// A group was created. Everyone in it is told except the creator, who already
// has the same information in the HTTP response to the call they just made.
//
// ⚠️ The recipient list comes from the REQUEST, not the response: the response
// carries the session, not its membership. The creator is excluded explicitly
// because the friend service adds them to the group whether the client listed
// them or not, so they may well be in this list.
inline std::vector<Push> pushesForChatSessionCreate(const std::string &rid,
                                                    const ChatSessionCreateReq &req,
                                                    const ChatSessionCreateRsp &rsp,
                                                    const std::string &creator) {
    std::vector<Push> out;
    if (!rsp.success()) return out;

    std::unordered_set<std::string> seen;
    for (const auto &member : req.member_id_list()) {
        if (member == creator || member.empty()) continue;
        if (!seen.insert(member).second) continue;  // a client may repeat an id
        Push p;
        p.recipient = member;
        p.message = detail::newEnvelope(rid, NotifyType::CHAT_SESSION_CREATE);
        p.message.mutable_new_chat_session()->mutable_chat_session_info()->CopyFrom(
            rsp.chat_session_info());
        out.push_back(std::move(p));
    }
    return out;
}

// A message was accepted for delivery.
//
// ★ `target_id_list` includes the sender, deliberately (see transmit.proto):
// filtering is the gateway's job because only the gateway knows which
// connection the request arrived on. With one connection per user there are no
// other devices to serve, so the sender is dropped outright.
inline std::vector<Push> pushesForNewMessage(const std::string &rid,
                                             const GetTransmitTargetRsp &rsp,
                                             const std::string &sender) {
    std::vector<Push> out;
    if (!rsp.success()) return out;

    std::unordered_set<std::string> seen;
    for (const auto &target : rsp.target_id_list()) {
        if (target == sender || target.empty()) continue;
        if (!seen.insert(target).second) continue;
        Push p;
        p.recipient = target;
        p.message = detail::newEnvelope(rid, NotifyType::CHAT_MESSAGE);
        p.message.mutable_new_message()->mutable_message()->CopyFrom(rsp.message());
        out.push_back(std::move(p));
    }
    return out;
}

}  // namespace chat_im
