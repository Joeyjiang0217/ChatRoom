#pragma once
// The friend service: relationships, friend requests, and the conversations
// relationships create.
//
// ── Identity is resolved here, never accepted from the caller ──────────────
//
// Every user-facing handler starts by turning `session_id` into a user id
// through the user service. No request message has a user_id field for the
// caller to fill in. The design this replaces declares `session_id` on all nine
// of its requests, reads it in none, and trusts a caller-supplied `user_id`
// instead -- so anyone able to reach the port can enumerate any group's members,
// delete anyone's friends, and read any user's conversation list.
//
// ── This service owns relationships; profiles and previews are DECORATION ──
//
// A list of friends, or of conversations, comes out of this service's own
// tables. Turning the ids into names, and fetching the preview line, needs two
// other services -- and when either is unavailable the list is still returned,
// with `partial=true`. The reference fails the whole call, so one slow profile
// lookup blanks the user's entire conversation list.
#include <algorithm>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <brpc/server.h>

#include "friend.pb.h"

#include "friend_policy.hpp"
#include "friend_store.hpp"
#include "friend_upstream.hpp"
#include "logger.hpp"
#include "utils.hpp"

namespace chat_im {

class FriendServiceImpl : public FriendService {
public:
    FriendServiceImpl(const FriendStore::ptr &store, const UserClient::ptr &users,
                      const MessageClient::ptr &messages)
        : _store(store), _users(users), _messages(messages) {}

    // ========================================================================
    //  Friend list
    // ========================================================================

    void GetFriendList(::google::protobuf::RpcController *,
                       const ::chat_im::GetFriendListReq *request,
                       ::chat_im::GetFriendListRsp *response,
                       ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        std::string uid;
        if (!resolve(rid, request->session_id(), &uid, fail)) return;
        if (!validPageSize(request->size())) return fail("invalid page size");

        std::vector<FriendRow> rows;
        bool has_more = false;
        if (!_store->friendPage(uid, cursorOf(request->cursor()), request->size(),
                                &rows, &has_more)) {
            return fail("service temporarily unavailable");
        }

        std::vector<std::string> ids;
        ids.reserve(rows.size());
        for (const auto &r : rows) ids.push_back(r.peer_id);

        std::unordered_map<std::string, UserInfo> profiles;
        // Degradation, not failure: the ids are this service's own answer.
        const bool resolved = _users->profiles(rid, ids, &profiles);

        response->set_request_id(rid);
        response->set_success(true);
        for (const auto &r : rows) {
            auto *info = response->add_friend_list();
            fillProfile(profiles, r.peer_id, info);
        }
        if (has_more && !rows.empty()) {
            setCursor(response->mutable_next_cursor(), rows.back().create_time,
                      rows.back().peer_id);
        }
        response->set_partial(!resolved);
    }

    // ========================================================================
    //  Search
    // ========================================================================

    void FriendSearch(::google::protobuf::RpcController *,
                      const ::chat_im::FriendSearchReq *request,
                      ::chat_im::FriendSearchRsp *response,
                      ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        std::string uid;
        if (!resolve(rid, request->session_id(), &uid, fail)) return;
        if (!validSearchKeyword(request->keyword())) return fail("invalid keyword");
        if (!validSearchSize(request->size())) return fail("invalid result size");

        // Forwarded to the owner of the index, with the caller's own session, so
        // that service applies its own rules and excludes the caller.
        std::vector<UserInfo> hits;
        if (!_users->search(rid, request->session_id(), request->keyword(),
                            request->size(), &hits)) {
            // Search is the entire content of this call: there is nothing to
            // degrade to. Unlike a friend list, no part of the answer is ours.
            return fail("search is temporarily unavailable");
        }

        std::vector<std::string> ids;
        ids.reserve(hits.size());
        for (const auto &h : hits) ids.push_back(h.user_id());

        // ★ Scoped to this page of hits, not to the caller's whole friend list.
        const RelationFacts facts = _store->relationFacts(uid, ids);
        if (!facts.ok) return fail("service temporarily unavailable");

        response->set_request_id(rid);
        response->set_success(true);
        for (const auto &h : hits) {
            auto *hit = response->add_hits();
            hit->mutable_user()->CopyFrom(h);
            hit->set_state(stateFor(facts, h.user_id()));
        }
    }

    // ========================================================================
    //  Applications
    // ========================================================================

    void FriendAdd(::google::protobuf::RpcController *,
                   const ::chat_im::FriendAddReq *request,
                   ::chat_im::FriendAddRsp *response,
                   ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        std::string uid;
        if (!resolve(rid, request->session_id(), &uid, fail)) return;

        const std::string pid = request->respondent_id();
        if (!validUserId(pid)) return fail("invalid user id");
        if (pid == uid) return fail("cannot add yourself");

        // The reference never checks that the respondent exists, so an
        // application can be filed against an id nobody holds -- it sits in the
        // table for ever and appears in nobody's pending list.
        bool found = false;
        if (!_users->exists(rid, pid, &found)) {
            return fail("service temporarily unavailable");
        }
        if (!found) return fail("no such user");

        const ApplyOutcome out = _store->applyFor(uid, pid, nowMs());
        if (out.result != DbResult::Ok) return fail("service temporarily unavailable");

        switch (out.kind) {
            case ApplyOutcome::Kind::AlreadyFriends:
                return fail("already friends");
            case ApplyOutcome::Kind::ReversePending:
                // ★ Not an error the client can do nothing with: it is handed the
                // other side's event id and can accept it instead. Filing a second
                // application would leave two pending events for one pair, and two
                // people each accepting the other's is how the reference ends up
                // with two chat sessions for one friendship.
                response->set_request_id(rid);
                response->set_success(false);
                response->set_errmsg("this user has already sent you a friend request");
                response->set_event_id(out.event_id);
                return;
            case ApplyOutcome::Kind::Created:
            case ApplyOutcome::Kind::ReusedPending:
            case ApplyOutcome::Kind::Reopened:
                break;
        }

        response->set_request_id(rid);
        response->set_success(true);
        response->set_event_id(out.event_id);
    }

    void GetPendingFriendEventList(::google::protobuf::RpcController *,
                                   const ::chat_im::GetPendingFriendEventListReq *request,
                                   ::chat_im::GetPendingFriendEventListRsp *response,
                                   ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        std::string uid;
        if (!resolve(rid, request->session_id(), &uid, fail)) return;
        if (!validPageSize(request->size())) return fail("invalid page size");

        std::vector<InboxRow> rows;
        bool has_more = false;
        if (!_store->inboxPage(uid, cursorOf(request->cursor()), request->size(),
                               &rows, &has_more)) {
            return fail("service temporarily unavailable");
        }

        std::vector<std::string> ids;
        ids.reserve(rows.size());
        for (const auto &r : rows) ids.push_back(r.applicant_id);
        std::unordered_map<std::string, UserInfo> profiles;
        const bool resolved = _users->profiles(rid, ids, &profiles);

        response->set_request_id(rid);
        response->set_success(true);
        for (const auto &r : rows) {
            auto *ev = response->add_events();
            // ★ The event id, which is what the client presents back to settle
            // the application. The reference declares this field and never sets
            // it -- and gets away with it only because its processing RPC
            // identifies the application by the two user ids instead.
            ev->set_event_id(r.event_id);
            ev->set_apply_time(r.create_time);
            fillProfile(profiles, r.applicant_id, ev->mutable_applicant());
        }
        if (has_more && !rows.empty()) {
            setCursor(response->mutable_next_cursor(), rows.back().create_time,
                      rows.back().event_id);
        }
        response->set_partial(!resolved);
    }

    void FriendAddProcess(::google::protobuf::RpcController *,
                          const ::chat_im::FriendAddProcessReq *request,
                          ::chat_im::FriendAddProcessRsp *response,
                          ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        std::string uid;
        if (!resolve(rid, request->session_id(), &uid, fail)) return;
        if (!validEventId(request->event_id())) return fail("invalid event id");

        const SettleOutcome out =
            _store->settle(request->event_id(), uid, request->agree(), nowMs());
        if (out.result != DbResult::Ok) return fail("service temporarily unavailable");

        // ⚠️ "No such request" and "that request is not addressed to you" get the
        // SAME message on purpose. A caller able to tell them apart can test
        // whether an event id exists, which is an enumeration oracle over other
        // people's pending requests.
        if (!out.found || !out.authorized) return fail("no such friend request");

        response->set_request_id(rid);
        response->set_success(true);
        // What the application is settled to NOW, which after a retry may not be
        // what this call asked for.
        response->set_agreed(out.agreed);
        response->set_applicant_id(out.applicant_id);
        if (out.agreed) response->set_chat_session_id(out.chat_session_id);
    }

    // ========================================================================
    //  Removal
    // ========================================================================

    void FriendRemove(::google::protobuf::RpcController *,
                      const ::chat_im::FriendRemoveReq *request,
                      ::chat_im::FriendRemoveRsp *response,
                      ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        std::string uid;
        if (!resolve(rid, request->session_id(), &uid, fail)) return;
        if (!validUserId(request->peer_id())) return fail("invalid user id");
        if (request->peer_id() == uid) return fail("cannot remove yourself");

        // Idempotent, and it deliberately does NOT report whether the two were
        // friends: answering that would let anyone probe other people's
        // relationships one call at a time.
        if (_store->unfriend(uid, request->peer_id()) != DbResult::Ok) {
            return fail("service temporarily unavailable");
        }
        response->set_request_id(rid);
        response->set_success(true);
    }

    // ========================================================================
    //  Sessions
    // ========================================================================

    void GetChatSessionList(::google::protobuf::RpcController *,
                            const ::chat_im::GetChatSessionListReq *request,
                            ::chat_im::GetChatSessionListRsp *response,
                            ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        std::string uid;
        if (!resolve(rid, request->session_id(), &uid, fail)) return;
        if (!validPageSize(request->size())) return fail("invalid page size");

        std::vector<SessionRow> rows;
        bool has_more = false;
        if (!_store->sessionPage(uid, cursorOf(request->cursor()), request->size(),
                                 &rows, &has_more)) {
            return fail("service temporarily unavailable");
        }

        // The peer of a single session comes out of the session row itself -- no
        // second query against the member table. Resolved once here and reused
        // when the response is built, rather than derived twice.
        std::unordered_map<std::string, std::string> peer_of;  // session -> peer
        std::vector<std::string> peer_ids;
        std::vector<std::string> session_ids;
        session_ids.reserve(rows.size());
        for (const auto &r : rows) {
            session_ids.push_back(r.session_id);
            if (r.kind != ChatSession::kKindSingle) continue;
            const std::string peer = peerFromPairKey(r.pair_key, uid);
            if (peer.empty()) {
                // ⚠️ The caller is a member of a single session whose pair key
                // does not name them: nothing in this service can produce that,
                // so it is corruption. Logged for the same reason the orphaned
                // membership above is -- an entry that silently renders with no
                // peer and no name looks like a deleted account, which is a
                // normal state, and the difference would never be noticed.
                LOG_ERROR("{} session {} has pair key '{}', which does not include {}",
                          rid, r.session_id, r.pair_key, uid);
                continue;
            }
            peer_of[r.session_id] = peer;
            peer_ids.push_back(peer);
        }

        std::unordered_map<std::string, UserInfo> profiles;
        const bool named = _users->profiles(rid, peer_ids, &profiles);

        // ★ ONE call for every preview on the page. The reference makes one per
        // session, serially.
        std::unordered_map<std::string, MessageInfo> previews;
        const bool previewed = _messages->lastMessages(rid, uid, session_ids, &previews);

        response->set_request_id(rid);
        response->set_success(true);
        for (const auto &r : rows) {
            auto *info = response->add_chat_session_info_list();
            info->set_chat_session_id(r.session_id);
            if (r.kind == ChatSession::kKindSingle) {
                info->set_kind(SessionKind::SINGLE);
                auto pid_it = peer_of.find(r.session_id);
                const std::string peer =
                    pid_it == peer_of.end() ? std::string() : pid_it->second;
                info->set_peer_id(peer);
                // find(), never operator[]: a peer whose account is gone leaves
                // the name and avatar empty rather than default-constructing a
                // blank profile and reporting it as one.
                auto it = profiles.find(peer);
                if (it != profiles.end()) {
                    info->set_name(it->second.nickname());
                    info->set_avatar_id(it->second.avatar_id());
                }
            } else {
                info->set_kind(SessionKind::GROUP);
                info->set_name(r.name);
            }
            auto pit = previews.find(r.session_id);
            if (pit != previews.end()) info->mutable_last_message()->CopyFrom(pit->second);
        }
        if (has_more && !rows.empty()) {
            setCursor(response->mutable_next_cursor(), rows.back().create_time,
                      rows.back().session_id);
        }
        // One flag for "something decorative is missing", whichever upstream it
        // came from. Clients must consult it before rendering "no messages yet".
        response->set_partial(!named || !previewed);
    }

    void ChatSessionCreate(::google::protobuf::RpcController *,
                           const ::chat_im::ChatSessionCreateReq *request,
                           ::chat_im::ChatSessionCreateRsp *response,
                           ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        std::string uid;
        if (!resolve(rid, request->session_id(), &uid, fail)) return;
        if (!validGroupName(request->name())) return fail("invalid group name");

        std::vector<std::string> requested(request->member_id_list().begin(),
                                          request->member_id_list().end());
        std::vector<std::string> members;
        switch (normalizeMembers(uid, requested, &members)) {
            case MemberListResult::MalformedId: return fail("invalid member id");
            case MemberListResult::TooFew:      return fail("a group needs at least two members");
            case MemberListResult::TooMany:     return fail("too many members");
            case MemberListResult::Ok:          break;
        }

        // ★ Every member must already be a friend of the creator. Without this
        // rule the RPC is a way to drop arbitrary strangers into a group with
        // you, which is a spam primitive; the reference applies no rule at all.
        std::vector<std::string> others;
        for (const auto &m : members) {
            if (m != uid) others.push_back(m);
        }
        const RelationFacts facts = _store->relationFacts(uid, others);
        if (!facts.ok) return fail("service temporarily unavailable");
        for (const auto &m : others) {
            if (facts.friends.count(m) == 0) return fail("all members must be your friends");
        }

        const GroupOutcome out = _store->createGroup(uid, request->name(), members, nowMs());
        if (out.result != DbResult::Ok) return fail("service temporarily unavailable");

        response->set_request_id(rid);
        response->set_success(true);
        auto *info = response->mutable_chat_session_info();
        info->set_chat_session_id(out.chat_session_id);
        info->set_kind(SessionKind::GROUP);
        info->set_name(request->name());
    }

    void GetChatSessionMember(::google::protobuf::RpcController *,
                              const ::chat_im::GetChatSessionMemberReq *request,
                              ::chat_im::GetChatSessionMemberRsp *response,
                              ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        std::string uid;
        if (!resolve(rid, request->session_id(), &uid, fail)) return;
        if (!validChatSessionId(request->chat_session_id())) {
            return fail("invalid chat session id");
        }
        if (!validPageSize(request->size())) return fail("invalid page size");

        // ★ Membership is required. The reference returns any session's member
        // list to anyone who names it, so knowing a session id is enough to
        // enumerate a private group.
        switch (_store->isMember(request->chat_session_id(), uid)) {
            case Tri::Yes:     break;
            case Tri::No:      return fail("not a member of this chat session");
            case Tri::Unknown: return fail("service temporarily unavailable");
        }

        std::vector<std::string> ids;
        bool has_more = false;
        if (!_store->memberPage(request->chat_session_id(), cursorOf(request->cursor()),
                                request->size(), &ids, &has_more)) {
            return fail("service temporarily unavailable");
        }

        std::unordered_map<std::string, UserInfo> profiles;
        const bool resolved = _users->profiles(rid, ids, &profiles);

        response->set_request_id(rid);
        response->set_success(true);
        for (const auto &id : ids) {
            fillProfile(profiles, id, response->add_member_info_list());
        }
        if (has_more && !ids.empty()) {
            // Members are ordered by id, which is unique, so the cursor needs no
            // timestamp -- and carrying one would imply an ordering this list
            // does not have.
            setCursor(response->mutable_next_cursor(), 0, ids.back());
        }
        response->set_partial(!resolved);
    }

    // ========================================================================
    //  Internal
    // ========================================================================

    void GetSessionMembers(::google::protobuf::RpcController *,
                           const ::chat_im::GetSessionMembersReq *request,
                           ::chat_im::GetSessionMembersRsp *response,
                           ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        response->set_request_id(rid);
        auto fail = [response](const std::string &msg) {
            response->set_success(false);
            response->set_errmsg(msg);
        };

        // No session id: the caller is a service working from a session id it
        // read out of its own tables. Same exemption, and the same cost, as
        // GetMultiUserInfo in user.proto.
        if (!validChatSessionId(request->chat_session_id())) {
            return fail("invalid chat session id");
        }

        const FriendStore::SessionLookup look =
            _store->sessionById(request->chat_session_id());
        if (!look.ok) return fail("service temporarily unavailable");
        if (!look.found) {
            // Reached, answered, and there is no such session. `success=true`
            // with `exists=false` says "do not retry"; a false success would say
            // "try again", for ever.
            response->set_success(true);
            response->set_exists(false);
            return;
        }

        std::vector<std::string> ids;
        bool has_more = false;
        if (!_store->memberPage(request->chat_session_id(), Cursor{},
                                static_cast<int>(kMaxGroupMembers), &ids, &has_more)) {
            return fail("service temporarily unavailable");
        }
        if (has_more) {
            // A session larger than the creation limit cannot be produced by this
            // service. If one exists the answer here is incomplete, and an
            // incomplete membership list is an incorrect authorization input --
            // so it is refused rather than truncated.
            LOG_ERROR("{} session {} has more than {} members; refusing to truncate",
                      rid, request->chat_session_id(), kMaxGroupMembers);
            return fail("service temporarily unavailable");
        }

        response->set_success(true);
        response->set_exists(true);
        for (const auto &id : ids) response->add_member_id_list(id);
    }

private:
    // Turns a session id into a user id, or writes the right failure.
    //
    // Returns false when the caller should stop. The two failure messages are
    // deliberately different: "log in again" is actionable and true only when
    // the session really is invalid.
    template <typename Fail>
    bool resolve(const std::string &rid, const std::string &session_id,
                 std::string *uid, const Fail &fail) {
        // Shape first, so an obviously malformed id costs no round trip.
        if (!validLoginSessionId(session_id)) {
            fail("session is invalid or expired");
            return false;
        }
        const AuthResult auth = _users->authenticate(rid, session_id);
        switch (auth.status) {
            case AuthStatus::Ok:
                *uid = auth.user_id;
                return true;
            case AuthStatus::Invalid:
                fail("session is invalid or expired");
                return false;
            case AuthStatus::Unavailable:
                // ⚠️ NOT "log in again": the credential is fine, the service that
                // checks it is not. Telling the user to log in would send them to
                // the very service that is down.
                fail("service temporarily unavailable");
                return false;
        }
        return false;
    }

    // A profile that did not resolve leaves the id and nothing else, rather than
    // being dropped from the list. Dropping it would mean a page of five friends
    // silently rendering as four.
    static void fillProfile(const std::unordered_map<std::string, UserInfo> &profiles,
                            const std::string &uid, UserInfo *out) {
        auto it = profiles.find(uid);
        if (it != profiles.end()) {
            out->CopyFrom(it->second);
            return;
        }
        out->set_user_id(uid);
    }

    static RelationState stateFor(const RelationFacts &facts, const std::string &uid) {
        if (facts.friends.count(uid)) return RelationState::FRIEND;
        if (facts.applied_by_me.count(uid)) return RelationState::APPLIED_BY_ME;
        if (facts.applied_to_me.count(uid)) return RelationState::APPLIED_TO_ME;
        return RelationState::STRANGER;
    }

    static Cursor cursorOf(const ::chat_im::ListCursor &c) {
        Cursor out;
        // A message-typed field has presence, so "no cursor" is expressible
        // without a sentinel -- which is why base.proto avoids proto3 `optional`
        // and uses message fields for this instead.
        if (c.id().empty() && c.create_time() == 0) return out;
        out.set = true;
        out.create_time = c.create_time();
        out.id = c.id();
        return out;
    }

    static void setCursor(::chat_im::ListCursor *out, long long create_time,
                          const std::string &id) {
        out->set_create_time(create_time);
        out->set_id(id);
    }

    FriendStore::ptr  _store;
    UserClient::ptr   _users;
    MessageClient::ptr _messages;
};

}  // namespace chat_im
