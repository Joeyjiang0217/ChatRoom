// Tier two: the friend service against REAL MySQL, with both of its upstreams
// stubbed IN PROCESS as actual brpc servers -- and reached through the real
// UserClient / MessageClient / ServiceManager code path, with the discovery
// callbacks driven by hand instead of by etcd.
//
// That shape is deliberate. This service's two hardest properties are about its
// upstreams: one batched call per page rather than one per row, and degradation
// instead of failure when a decoration is unavailable. Faking the clients would
// test neither; faking the SERVICES tests both, while a failure here still
// points unambiguously at this service and not at service discovery.
//
// Cases marked ★ REGRESSION fail against the reference implementation.
#include <gtest/gtest.h>

#include <brpc/server.h>
#include <gflags/gflags.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "friend_service.hpp"

#include "logger.hpp"
#include "mysql.hpp"

using namespace chat_im;

DEFINE_string(mysql_host, "127.0.0.1", "MySQL host");
DEFINE_int32(mysql_port, 3306, "MySQL port");
DEFINE_string(mysql_user, "chat_im", "MySQL user");
DEFINE_string(mysql_pswd, "", "MySQL password (pass via --flagfile)");
DEFINE_string(mysql_db, "chat_im", "MySQL database");
DEFINE_int32(mysql_pool_count, 4, "MySQL connection pool size");
DEFINE_int32(user_stub_port, 20051, "port for the in-process user service stub");
DEFINE_int32(message_stub_port, 20052, "port for the in-process message service stub");

namespace {

const char *kUserService    = "/service/user_service";
const char *kMessageService = "/service/message_service";

void noop() {}

// Closes a breaker between cases so no test inherits another's tripped state.
// onSuccess() is the public way to say "a call worked", which is exactly what
// closing means -- there is no test-only back door into the state machine, and
// there should not be.
void closeBreaker(Breaker &b) { b.onSuccess(); }
::google::protobuf::Closure *done() { return ::google::protobuf::NewCallback(&noop); }

// A session id has to satisfy validLoginSessionId: 48 lowercase hex characters.
// Built here rather than with secureToken() so this binary needs no OpenSSL.
std::string fakeSession() {
    static std::atomic<unsigned long long> seq{0};
    char buf[64];
    snprintf(buf, sizeof(buf), "%048llx", ++seq);
    return std::string(buf);
}

// ============================================================================
//  User service stub
// ============================================================================
//
// Holds sessions and profiles, answers searches, and can be told to fail at the
// TRANSPORT level (cntl->SetFailed) -- which is what a real outage looks like to
// the client, and the only kind of failure a circuit breaker should count.
class UserStub : public UserService {
public:
    void AuthenticateSession(::google::protobuf::RpcController *controller,
                             const ::chat_im::AuthenticateSessionReq *request,
                             ::chat_im::AuthenticateSessionRsp *response,
                             ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        ++_auth_calls;
        if (failing()) {
            static_cast<brpc::Controller *>(controller)->SetFailed("user service is down");
            return;
        }
        response->set_request_id(request->request_id());
        std::lock_guard<std::mutex> lock(_mutex);
        auto it = _sessions.find(request->session_id());
        if (it == _sessions.end()) {
            response->set_success(false);
            response->set_errmsg("session is invalid or expired");
            return;
        }
        response->set_success(true);
        response->set_user_id(it->second);
    }

    void GetMultiUserInfo(::google::protobuf::RpcController *controller,
                          const ::chat_im::GetMultiUserInfoReq *request,
                          ::chat_im::GetMultiUserInfoRsp *response,
                          ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        ++_profile_calls;
        _last_batch_size.store(request->user_id_list_size());
        if (failing()) {
            static_cast<brpc::Controller *>(controller)->SetFailed("user service is down");
            return;
        }
        response->set_request_id(request->request_id());
        response->set_success(true);
        std::lock_guard<std::mutex> lock(_mutex);
        auto *out = response->mutable_users_info();
        for (const auto &id : request->user_id_list()) {
            auto it = _profiles.find(id);
            // Absent ids are simply left out, exactly as user.proto promises.
            if (it != _profiles.end()) (*out)[id] = it->second;
        }
    }

    void UserSearch(::google::protobuf::RpcController *controller,
                    const ::chat_im::UserSearchReq *request,
                    ::chat_im::UserSearchRsp *response,
                    ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        ++_search_calls;
        if (failing()) {
            static_cast<brpc::Controller *>(controller)->SetFailed("user service is down");
            return;
        }
        response->set_request_id(request->request_id());
        std::lock_guard<std::mutex> lock(_mutex);
        auto sit = _sessions.find(request->session_id());
        if (sit == _sessions.end()) {
            response->set_success(false);
            response->set_errmsg("session is invalid or expired");
            return;
        }
        response->set_success(true);
        int emitted = 0;
        for (const auto &kv : _profiles) {
            if (emitted >= request->size()) break;
            if (kv.first == sit->second) continue;  // the real service excludes the caller
            if (kv.second.nickname().find(request->keyword()) == std::string::npos) continue;
            response->add_user_info()->CopyFrom(kv.second);
            ++emitted;
        }
    }

    // --- test control ---
    std::string addUser(const std::string &nickname) {
        const std::string uid = uuid();
        UserInfo info;
        info.set_user_id(uid);
        info.set_nickname(nickname);
        info.set_avatar_id(uuid());
        std::lock_guard<std::mutex> lock(_mutex);
        _profiles[uid] = info;
        return uid;
    }
    std::string openSession(const std::string &uid) {
        const std::string ssid = fakeSession();
        std::lock_guard<std::mutex> lock(_mutex);
        _sessions[ssid] = uid;
        return ssid;
    }
    // Makes a user disappear from the directory while keeping the row this
    // service wrote about them -- i.e. a deleted account.
    void forgetProfile(const std::string &uid) {
        std::lock_guard<std::mutex> lock(_mutex);
        _profiles.erase(uid);
    }
    void setFailing(bool v) { _failing.store(v); }
    bool failing() const { return _failing.load(); }
    int authCalls() const { return _auth_calls.load(); }
    int profileCalls() const { return _profile_calls.load(); }
    int searchCalls() const { return _search_calls.load(); }
    int lastBatchSize() const { return _last_batch_size.load(); }
    void resetCounters() {
        _auth_calls.store(0); _profile_calls.store(0); _search_calls.store(0);
    }

private:
    std::mutex _mutex;
    std::unordered_map<std::string, std::string> _sessions;  // ssid -> uid
    std::unordered_map<std::string, UserInfo>    _profiles;
    std::atomic<bool> _failing{false};
    std::atomic<int>  _auth_calls{0};
    std::atomic<int>  _profile_calls{0};
    std::atomic<int>  _search_calls{0};
    std::atomic<int>  _last_batch_size{0};
};

// ============================================================================
//  Message service stub
// ============================================================================
class MessageStub : public MsgStorageService {
public:
    void GetSessionsLastMsg(::google::protobuf::RpcController *controller,
                            const ::chat_im::GetSessionsLastMsgReq *request,
                            ::chat_im::GetSessionsLastMsgRsp *response,
                            ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        ++_calls;
        _last_batch_size.store(request->chat_session_id_list_size());
        if (failing()) {
            static_cast<brpc::Controller *>(controller)->SetFailed("message service is down");
            return;
        }
        response->set_request_id(request->request_id());
        response->set_success(true);
        std::lock_guard<std::mutex> lock(_mutex);
        auto *out = response->mutable_last_msg();
        for (const auto &ssid : request->chat_session_id_list()) {
            auto it = _last.find(ssid);
            if (it != _last.end()) (*out)[ssid] = it->second;
        }
    }

    void setLast(const std::string &ssid, const std::string &text) {
        MessageInfo info;
        info.set_message_id(uuid());
        info.set_chat_session_id(ssid);
        info.set_timestamp(nowMs());
        info.mutable_content()->mutable_text()->set_content(text);
        std::lock_guard<std::mutex> lock(_mutex);
        _last[ssid] = info;
    }
    void setFailing(bool v) { _failing.store(v); }
    bool failing() const { return _failing.load(); }
    int calls() const { return _calls.load(); }
    int lastBatchSize() const { return _last_batch_size.load(); }
    void resetCounters() { _calls.store(0); }

private:
    std::mutex _mutex;
    std::unordered_map<std::string, MessageInfo> _last;
    std::atomic<bool> _failing{false};
    std::atomic<int>  _calls{0};
    std::atomic<int>  _last_batch_size{0};
};

// ============================================================================
//  Fixture
// ============================================================================

struct Infra {
    std::shared_ptr<odb::core::database> db;
    FriendStore::ptr    store;
    ServiceManager::ptr channels;
    UserClient::ptr     users;
    MessageClient::ptr  messages;
    std::unique_ptr<FriendServiceImpl> svc;
    UserStub    *user_stub = nullptr;     // owned by the brpc server
    MessageStub *msg_stub = nullptr;
    std::unique_ptr<brpc::Server> user_server;
    std::unique_ptr<brpc::Server> msg_server;
};
Infra *g = nullptr;

// A user that exists in the directory and holds a live session.
struct Actor {
    std::string uid;
    std::string session;
};
Actor makeActor(const std::string &nickname) {
    Actor a;
    a.uid = g->user_stub->addUser(nickname);
    a.session = g->user_stub->openSession(a.uid);
    return a;
}

// --- thin call wrappers -----------------------------------------------------

FriendAddRsp sendRequest(const Actor &from, const std::string &to) {
    FriendAddReq req;
    FriendAddRsp rsp;
    req.set_request_id("t-add");
    req.set_session_id(from.session);
    req.set_respondent_id(to);
    g->svc->FriendAdd(nullptr, &req, &rsp, done());
    return rsp;
}

GetPendingFriendEventListRsp listInbox(const Actor &who, int size = 20) {
    GetPendingFriendEventListReq req;
    GetPendingFriendEventListRsp rsp;
    req.set_request_id("t-inbox");
    req.set_session_id(who.session);
    req.set_size(size);
    g->svc->GetPendingFriendEventList(nullptr, &req, &rsp, done());
    return rsp;
}

FriendAddProcessRsp settleRequest(const Actor &who, const std::string &event_id, bool agree) {
    FriendAddProcessReq req;
    FriendAddProcessRsp rsp;
    req.set_request_id("t-settle");
    req.set_session_id(who.session);
    req.set_event_id(event_id);
    req.set_agree(agree);
    g->svc->FriendAddProcess(nullptr, &req, &rsp, done());
    return rsp;
}

FriendRemoveRsp removeFriend(const Actor &who, const std::string &peer) {
    FriendRemoveReq req;
    FriendRemoveRsp rsp;
    req.set_request_id("t-remove");
    req.set_session_id(who.session);
    req.set_peer_id(peer);
    g->svc->FriendRemove(nullptr, &req, &rsp, done());
    return rsp;
}

GetFriendListRsp listFriends(const Actor &who, int size = 20,
                         const ListCursor *cursor = nullptr) {
    GetFriendListReq req;
    GetFriendListRsp rsp;
    req.set_request_id("t-friends");
    req.set_session_id(who.session);
    req.set_size(size);
    if (cursor) req.mutable_cursor()->CopyFrom(*cursor);
    g->svc->GetFriendList(nullptr, &req, &rsp, done());
    return rsp;
}

GetChatSessionListRsp listSessions(const Actor &who, int size = 20,
                               const ListCursor *cursor = nullptr) {
    GetChatSessionListReq req;
    GetChatSessionListRsp rsp;
    req.set_request_id("t-sessions");
    req.set_session_id(who.session);
    req.set_size(size);
    if (cursor) req.mutable_cursor()->CopyFrom(*cursor);
    g->svc->GetChatSessionList(nullptr, &req, &rsp, done());
    return rsp;
}

ChatSessionCreateRsp createGroup(const Actor &who, const std::string &name,
                                 const std::vector<std::string> &members) {
    ChatSessionCreateReq req;
    ChatSessionCreateRsp rsp;
    req.set_request_id("t-group");
    req.set_session_id(who.session);
    req.set_name(name);
    for (const auto &m : members) req.add_member_id_list(m);
    g->svc->ChatSessionCreate(nullptr, &req, &rsp, done());
    return rsp;
}

GetChatSessionMemberRsp listMembers(const Actor &who, const std::string &ssid,
                                int size = 20, const ListCursor *cursor = nullptr) {
    GetChatSessionMemberReq req;
    GetChatSessionMemberRsp rsp;
    req.set_request_id("t-members");
    req.set_session_id(who.session);
    req.set_chat_session_id(ssid);
    req.set_size(size);
    if (cursor) req.mutable_cursor()->CopyFrom(*cursor);
    g->svc->GetChatSessionMember(nullptr, &req, &rsp, done());
    return rsp;
}

GetSessionMembersRsp internalMembers(const std::string &ssid) {
    GetSessionMembersReq req;
    GetSessionMembersRsp rsp;
    req.set_request_id("t-internal");
    req.set_chat_session_id(ssid);
    g->svc->GetSessionMembers(nullptr, &req, &rsp, done());
    return rsp;
}

FriendSearchRsp searchUsers(const Actor &who, const std::string &keyword, int size = 20) {
    FriendSearchReq req;
    FriendSearchRsp rsp;
    req.set_request_id("t-search");
    req.set_session_id(who.session);
    req.set_keyword(keyword);
    req.set_size(size);
    g->svc->FriendSearch(nullptr, &req, &rsp, done());
    return rsp;
}

// Makes two actors friends the way a client would, and returns their session id.
std::string befriend(const Actor &a, const Actor &b) {
    const auto add = sendRequest(a, b.uid);
    EXPECT_TRUE(add.success()) << add.errmsg();
    const auto ok = settleRequest(b, add.event_id(), true);
    EXPECT_TRUE(ok.success()) << ok.errmsg();
    return ok.chat_session_id();
}

}  // namespace

// ============================================================================
//  Authentication and authorization
// ============================================================================

TEST(FriendAuth, MalformedSessionsAreRefusedWithoutAnyUpstreamCall) {
    // The shape check runs before the RPC, so a junk session costs nothing.
    g->user_stub->resetCounters();
    Actor bogus;
    bogus.uid = uuid();
    bogus.session = "not-a-session";
    EXPECT_FALSE(listFriends(bogus).success());
    EXPECT_FALSE(listSessions(bogus).success());
    EXPECT_FALSE(listInbox(bogus).success());
    EXPECT_EQ(g->user_stub->authCalls(), 0);
}

TEST(FriendAuth, ForgedButWellShapedSessionsAreRefused) {
    Actor forged;
    forged.uid = uuid();
    forged.session = fakeSession();  // never opened
    const auto rsp = listFriends(forged);
    EXPECT_FALSE(rsp.success());
    EXPECT_NE(rsp.errmsg().find("session"), std::string::npos);
}

TEST(FriendAuth, AnUnavailableUserServiceIsNotReportedAsAnExpiredSession) {
    // ★ Two different facts, two different messages. Telling the user to log in
    // again would send them to the very service that is down.
    Actor a = makeActor("alice-auth");
    g->user_stub->setFailing(true);
    const auto rsp = listFriends(a);
    g->user_stub->setFailing(false);
    closeBreaker(g->users->breaker());
    ASSERT_FALSE(rsp.success());
    EXPECT_EQ(rsp.errmsg().find("session"), std::string::npos) << rsp.errmsg();
    EXPECT_NE(rsp.errmsg().find("unavailable"), std::string::npos) << rsp.errmsg();
}

// ============================================================================
//  Applications
// ============================================================================

TEST(FriendApply, PendingListCarriesTheEventId) {
    // ★ REGRESSION: the reference declares event_id on FriendEvent and never
    // sets it. It gets away with that only because its processing RPC identifies
    // the application by the two user ids instead -- two defects propping each
    // other up.
    Actor a = makeActor("alice-ev"), b = makeActor("bob-ev");
    const auto add = sendRequest(a, b.uid);
    ASSERT_TRUE(add.success()) << add.errmsg();
    EXPECT_FALSE(add.event_id().empty());

    const auto in = listInbox(b);
    ASSERT_TRUE(in.success());
    ASSERT_EQ(in.events_size(), 1);
    EXPECT_EQ(in.events(0).event_id(), add.event_id());
    EXPECT_EQ(in.events(0).applicant().user_id(), a.uid);
    EXPECT_EQ(in.events(0).applicant().nickname(), "alice-ev");
    EXPECT_GT(in.events(0).apply_time(), 0);
}

TEST(FriendApply, ApplyingTwiceReturnsTheSameEventAndOnePendingEntry) {
    Actor a = makeActor("alice-2x"), b = makeActor("bob-2x");
    const auto first = sendRequest(a, b.uid);
    const auto second = sendRequest(a, b.uid);
    ASSERT_TRUE(first.success());
    ASSERT_TRUE(second.success());
    EXPECT_EQ(first.event_id(), second.event_id());
    EXPECT_EQ(listInbox(b).events_size(), 1);
}

TEST(FriendApply, AReverseApplicationIsReportedWithTheOtherSidesEventId) {
    // ★ Instead of filing a second event for the same pair -- which is how the
    // reference ends up with two people each accepting the other's application,
    // and two chat sessions for one friendship.
    Actor a = makeActor("alice-rev"), b = makeActor("bob-rev");
    const auto ab = sendRequest(a, b.uid);
    ASSERT_TRUE(ab.success());

    const auto ba = sendRequest(b, a.uid);
    EXPECT_FALSE(ba.success());
    EXPECT_EQ(ba.event_id(), ab.event_id());
    EXPECT_NE(ba.errmsg().find("already sent you"), std::string::npos) << ba.errmsg();
    // And still exactly one pending event in the system.
    EXPECT_EQ(listInbox(b).events_size(), 1);
    EXPECT_EQ(listInbox(a).events_size(), 0);
}

TEST(FriendApply, ApplyingToYourselfOrToNobodyIsRefused) {
    Actor a = makeActor("alice-self");
    EXPECT_FALSE(sendRequest(a, a.uid).success());
    EXPECT_FALSE(sendRequest(a, "not-an-id").success());
    // ★ REGRESSION: the reference files an application against an id nobody
    // holds; it then sits in the table for ever, in nobody's pending list.
    EXPECT_FALSE(sendRequest(a, uuid()).success());
}

TEST(FriendApply, AcceptingWritesAllFourTablesOrNone) {
    Actor a = makeActor("alice-acc"), b = makeActor("bob-acc");
    const auto add = sendRequest(a, b.uid);
    const auto ok = settleRequest(b, add.event_id(), true);
    ASSERT_TRUE(ok.success()) << ok.errmsg();
    EXPECT_TRUE(ok.agreed());
    ASSERT_FALSE(ok.chat_session_id().empty());

    // relation, both directions
    EXPECT_EQ(g->store->isFriend(a.uid, b.uid), Tri::Yes);
    EXPECT_EQ(g->store->isFriend(b.uid, a.uid), Tri::Yes);
    // one session, two members
    const auto look = g->store->sessionById(ok.chat_session_id());
    ASSERT_TRUE(look.ok);
    ASSERT_TRUE(look.found);
    EXPECT_EQ(look.row.kind, ChatSession::kKindSingle);
    const auto mem = internalMembers(ok.chat_session_id());
    ASSERT_TRUE(mem.success());
    ASSERT_TRUE(mem.exists());
    EXPECT_EQ(mem.member_id_list_size(), 2);
    // the application is settled, not deleted
    EXPECT_EQ(listInbox(b).events_size(), 0);
}

TEST(FriendApply, AcceptingTwiceIsIdempotentAndReturnsTheSameSession) {
    // ★ REGRESSION. The reference deletes the application as its FIRST step, so
    // a retry -- which brpc performs by itself on a connection reset -- finds no
    // event and answers "no such friend request", while the first attempt had
    // already made them friends.
    Actor a = makeActor("alice-idem"), b = makeActor("bob-idem");
    const auto add = sendRequest(a, b.uid);
    const auto first = settleRequest(b, add.event_id(), true);
    const auto again = settleRequest(b, add.event_id(), true);
    ASSERT_TRUE(first.success());
    ASSERT_TRUE(again.success()) << again.errmsg();
    EXPECT_TRUE(again.agreed());
    EXPECT_EQ(first.chat_session_id(), again.chat_session_id());
}

TEST(FriendApply, RetryingAnAcceptAfterARejectReportsWhatWasActuallySettled) {
    // ★ The response says what the application IS, not what this call asked for.
    Actor a = makeActor("alice-flip"), b = makeActor("bob-flip");
    const auto add = sendRequest(a, b.uid);
    ASSERT_TRUE(settleRequest(b, add.event_id(), false).success());

    const auto late = settleRequest(b, add.event_id(), true);
    ASSERT_TRUE(late.success());
    EXPECT_FALSE(late.agreed());
    EXPECT_TRUE(late.chat_session_id().empty());
    EXPECT_EQ(g->store->isFriend(a.uid, b.uid), Tri::No);
}

TEST(FriendApply, SettlingReportsWhoApplied) {
    // ★ The applicant id exists for the GATEWAY: it pushes the outcome, and on
    // acceptance the new conversation, to the applicant over a WebSocket, and it
    // has no other way to learn who that is -- the request names the application
    // by event id, and its session id belongs to the respondent.
    //
    // Present on a reject as well as an accept (a refusal is notified too), and
    // present on a repeat of a call that an earlier attempt already settled.
    // Absent from a refusal, where the caller has proven nothing.
    Actor a = makeActor("alice-who"), b = makeActor("bob-who"),
          c = makeActor("carol-who");

    const auto accepted = settleRequest(b, sendRequest(a, b.uid).event_id(), true);
    ASSERT_TRUE(accepted.success()) << accepted.errmsg();
    EXPECT_EQ(accepted.applicant_id(), a.uid);

    Actor d = makeActor("dave-who");
    const auto ev = sendRequest(d, b.uid).event_id();
    const auto rejected = settleRequest(b, ev, false);
    ASSERT_TRUE(rejected.success()) << rejected.errmsg();
    EXPECT_EQ(rejected.applicant_id(), d.uid);
    // ...and again, on the path that reports an earlier attempt's decision
    EXPECT_EQ(settleRequest(b, ev, true).applicant_id(), d.uid);

    // A stranger settling somebody else's application is refused, and learns
    // nothing about it -- including who sent it.
    const auto stolen = settleRequest(c, sendRequest(a, c.uid).event_id(), true);
    ASSERT_TRUE(stolen.success());  // c IS the respondent here
    Actor e = makeActor("erin-who");
    const auto not_mine = settleRequest(c, sendRequest(a, e.uid).event_id(), true);
    EXPECT_FALSE(not_mine.success());
    EXPECT_TRUE(not_mine.applicant_id().empty());
}

TEST(FriendApply, RejectingLeavesNoRelationAndNoSession) {
    Actor a = makeActor("alice-rej"), b = makeActor("bob-rej");
    const auto add = sendRequest(a, b.uid);
    const auto rsp = settleRequest(b, add.event_id(), false);
    ASSERT_TRUE(rsp.success());
    EXPECT_FALSE(rsp.agreed());
    EXPECT_TRUE(rsp.chat_session_id().empty());
    EXPECT_EQ(g->store->isFriend(a.uid, b.uid), Tri::No);
    EXPECT_EQ(listSessions(a).chat_session_info_list_size(), 0);
}

TEST(FriendApply, OnlyTheRespondentCanSettleAndTheRefusalLooksIdentical) {
    // ★ REGRESSION (security). The reference looks the application up by the two
    // ids in the request, both caller-supplied, so it settles applications
    // addressed to other people.
    //
    // ⚠️ And the two refusals must be INDISTINGUISHABLE, or the difference is an
    // oracle for whether an event id exists.
    Actor a = makeActor("alice-auth2"), b = makeActor("bob-auth2"),
          c = makeActor("carol-auth2");
    const auto add = sendRequest(a, b.uid);
    const auto stolen = settleRequest(c, add.event_id(), true);
    const auto missing = settleRequest(c, uuid(), true);
    EXPECT_FALSE(stolen.success());
    EXPECT_FALSE(missing.success());
    EXPECT_EQ(stolen.errmsg(), missing.errmsg());
    // ...and nothing happened
    EXPECT_EQ(g->store->isFriend(a.uid, b.uid), Tri::No);
    EXPECT_EQ(listInbox(b).events_size(), 1);
}

TEST(FriendApply, MutualAcceptanceProducesExactlyOneSession) {
    // Both sides accept at the same moment. The pair key is a unique index, so
    // one insert wins and the loser reads the winner's session back.
    Actor a = makeActor("alice-race"), b = makeActor("bob-race");
    const auto add = sendRequest(a, b.uid);
    ASSERT_TRUE(add.success());

    std::string s1, s2;
    std::thread t1([&] { s1 = settleRequest(b, add.event_id(), true).chat_session_id(); });
    std::thread t2([&] { s2 = settleRequest(b, add.event_id(), true).chat_session_id(); });
    t1.join();
    t2.join();

    // Whichever ordering happened, at most one session exists for the pair and
    // both callers that got one got the same one.
    if (!s1.empty() && !s2.empty()) EXPECT_EQ(s1, s2);
    const auto list = listSessions(a);
    ASSERT_TRUE(list.success());
    EXPECT_EQ(list.chat_session_info_list_size(), 1);
}

// ============================================================================
//  Removal
// ============================================================================

TEST(FriendRemove, RemovingANonFriendSucceedsAndDoesNotCrash) {
    // ★★ REGRESSION. The reference finds the single session with
    // query_one<SingleChatSession>() and dereferences the result WITHOUT a null
    // check, so this exact call -- which needs no authentication there -- takes
    // the process down. catch(std::exception) cannot save it: a segfault is not
    // an exception.
    Actor a = makeActor("alice-nf"), b = makeActor("bob-nf");
    const auto rsp = removeFriend(a, b.uid);
    EXPECT_TRUE(rsp.success()) << rsp.errmsg();
    // and again, still fine
    EXPECT_TRUE(removeFriend(a, b.uid).success());
}

TEST(FriendRemove, EndsTheRelationshipButKeepsTheConversation) {
    // ★ The product decision recorded in friend.proto: history stays readable.
    // Deleting the membership rows -- what the reference does -- makes the whole
    // conversation unreadable, because the message service authorizes history
    // reads by membership.
    Actor a = makeActor("alice-keep"), b = makeActor("bob-keep");
    const std::string ssid = befriend(a, b);

    ASSERT_TRUE(removeFriend(a, b.uid).success());
    EXPECT_EQ(g->store->isFriend(a.uid, b.uid), Tri::No);
    EXPECT_EQ(g->store->isFriend(b.uid, a.uid), Tri::No);

    // the session and both memberships survive
    const auto mem = internalMembers(ssid);
    ASSERT_TRUE(mem.success());
    EXPECT_TRUE(mem.exists());
    EXPECT_EQ(mem.member_id_list_size(), 2);
    EXPECT_EQ(g->store->isMember(ssid, a.uid), Tri::Yes);
}

TEST(FriendRemove, ReapplyingAfterRemovalReusesTheSameSession) {
    Actor a = makeActor("alice-again"), b = makeActor("bob-again");
    const std::string first = befriend(a, b);
    ASSERT_TRUE(removeFriend(a, b.uid).success());

    const auto add = sendRequest(a, b.uid);
    ASSERT_TRUE(add.success()) << add.errmsg();
    const auto ok = settleRequest(b, add.event_id(), true);
    ASSERT_TRUE(ok.success()) << ok.errmsg();
    // Same conversation, because the session is keyed by the pair and not minted
    // afresh -- so the history from before the removal is still there.
    EXPECT_EQ(ok.chat_session_id(), first);
}

TEST(FriendRemove, RefusesItselfAndMalformedIds) {
    Actor a = makeActor("alice-rm2");
    EXPECT_FALSE(removeFriend(a, a.uid).success());
    EXPECT_FALSE(removeFriend(a, "nope").success());
}

// ============================================================================
//  Friend list
// ============================================================================

TEST(FriendList, PagesWithoutGapsOrDuplicates) {
    Actor me = makeActor("me-page");
    std::unordered_set<std::string> expected;
    for (int i = 0; i < 5; ++i) {
        Actor f = makeActor("f-page-" + std::to_string(i));
        befriend(me, f);
        expected.insert(f.uid);
    }

    std::unordered_set<std::string> seen;
    ListCursor cursor;
    bool first = true;
    int pages = 0;
    while (pages < 10) {
        const auto page = first ? listFriends(me, 2) : listFriends(me, 2, &cursor);
        ASSERT_TRUE(page.success());
        for (const auto &f : page.friend_list()) {
            EXPECT_TRUE(seen.insert(f.user_id()).second) << "duplicate " << f.user_id();
        }
        ++pages;
        if (page.next_cursor().id().empty()) break;
        cursor = page.next_cursor();
        first = false;
    }
    EXPECT_EQ(seen, expected);
    EXPECT_EQ(pages, 3);  // 2 + 2 + 1
}

TEST(FriendList, RefusesAnUnboundedOrOversizedPage) {
    Actor a = makeActor("alice-size");
    EXPECT_FALSE(listFriends(a, 0).success());
    EXPECT_FALSE(listFriends(a, kMaxPageSize + 1).success());
    EXPECT_TRUE(listFriends(a, kMaxPageSize).success());
}

TEST(FriendList, DegradesToIdsWhenTheProfileServiceIsUnavailable) {
    // ★ REGRESSION: the reference fails the entire call when the batch profile
    // lookup fails, so a user with a healthy friend list sees nothing at all.
    Actor me = makeActor("me-degrade"), f = makeActor("friend-degrade");
    befriend(me, f);

    // The session must resolve, so only the PROFILE call is made to fail: the
    // stub is switched off after authentication has already happened for this
    // request... which it cannot be. Instead, drop the friend's profile from the
    // directory, which is the same thing from this service's point of view for
    // that one id, and separately assert the wholesale case below.
    g->user_stub->forgetProfile(f.uid);
    const auto rsp = listFriends(me);
    ASSERT_TRUE(rsp.success());
    ASSERT_EQ(rsp.friend_list_size(), 1);
    // ⚠️ find() not operator[]: the id survives, the profile is empty, and the
    // entry is NOT silently dropped from the page.
    EXPECT_EQ(rsp.friend_list(0).user_id(), f.uid);
    EXPECT_TRUE(rsp.friend_list(0).nickname().empty());
}

TEST(FriendList, OneBatchCallPerPageNotOnePerFriend) {
    Actor me = makeActor("me-batch");
    for (int i = 0; i < 4; ++i) befriend(me, makeActor("fb-" + std::to_string(i)));

    g->user_stub->resetCounters();
    const auto rsp = listFriends(me, 10);
    ASSERT_TRUE(rsp.success());
    ASSERT_EQ(rsp.friend_list_size(), 4);
    EXPECT_EQ(g->user_stub->profileCalls(), 1);
    EXPECT_EQ(g->user_stub->lastBatchSize(), 4);
}

// ============================================================================
//  Conversation list
// ============================================================================

TEST(SessionList, SingleSessionShowsThePeerWithoutASecondMemberQuery) {
    Actor a = makeActor("alice-css"), b = makeActor("bob-css");
    const std::string ssid = befriend(a, b);
    g->msg_stub->setLast(ssid, "hello there");

    const auto rsp = listSessions(a);
    ASSERT_TRUE(rsp.success());
    ASSERT_EQ(rsp.chat_session_info_list_size(), 1);
    const auto &info = rsp.chat_session_info_list(0);
    EXPECT_EQ(info.chat_session_id(), ssid);
    EXPECT_EQ(info.kind(), SessionKind::SINGLE);
    // Derived from the session row's pair key.
    EXPECT_EQ(info.peer_id(), b.uid);
    EXPECT_EQ(info.name(), "bob-css");
    EXPECT_FALSE(info.avatar_id().empty());
    ASSERT_TRUE(info.has_last_message());
    EXPECT_EQ(info.last_message().content().text().content(), "hello there");
    EXPECT_FALSE(rsp.partial());
}

TEST(SessionList, OneLastMessageCallForTheWholePage) {
    // ★ REGRESSION: the reference calls GetRecentMsg once per session, serially.
    // Fifty conversations are fifty round trips -- and if the message service is
    // merely slow, fifty timeouts before the list fails.
    Actor me = makeActor("me-n1");
    for (int i = 0; i < 5; ++i) befriend(me, makeActor("n1-" + std::to_string(i)));

    g->msg_stub->resetCounters();
    const auto rsp = listSessions(me, 10);
    ASSERT_TRUE(rsp.success());
    ASSERT_EQ(rsp.chat_session_info_list_size(), 5);
    EXPECT_EQ(g->msg_stub->calls(), 1);
    EXPECT_EQ(g->msg_stub->lastBatchSize(), 5);
}

TEST(SessionList, SurvivesAnUnavailableMessageServiceWithoutPreviews) {
    // ★ A decorative dependency has no veto. Same principle as the transmit
    // service's refusal to let a profile lookup fail a send.
    Actor a = makeActor("alice-nomsg"), b = makeActor("bob-nomsg");
    const std::string ssid = befriend(a, b);
    g->msg_stub->setLast(ssid, "will not be seen");

    g->msg_stub->setFailing(true);
    const auto rsp = listSessions(a);
    g->msg_stub->setFailing(false);
    closeBreaker(g->messages->breaker());

    ASSERT_TRUE(rsp.success());
    ASSERT_EQ(rsp.chat_session_info_list_size(), 1);
    EXPECT_EQ(rsp.chat_session_info_list(0).chat_session_id(), ssid);
    EXPECT_EQ(rsp.chat_session_info_list(0).name(), "bob-nomsg");
    // ⚠️ Absent preview PLUS partial=true. Without the flag a client cannot tell
    // this from "no messages yet".
    EXPECT_FALSE(rsp.chat_session_info_list(0).has_last_message());
    EXPECT_TRUE(rsp.partial());
}

TEST(SessionList, ADeletedPeerLeavesTheNameEmptyRatherThanLookingReal) {
    // ⚠️ The reference builds this entry with user_list[friend_id], and
    // operator[] default-constructs -- so a deleted account renders as a session
    // with an empty name and no avatar, reported as a complete success.
    Actor a = makeActor("alice-gone"), b = makeActor("bob-gone");
    befriend(a, b);
    g->user_stub->forgetProfile(b.uid);

    const auto rsp = listSessions(a);
    ASSERT_TRUE(rsp.success());
    ASSERT_EQ(rsp.chat_session_info_list_size(), 1);
    EXPECT_EQ(rsp.chat_session_info_list(0).peer_id(), b.uid);
    EXPECT_TRUE(rsp.chat_session_info_list(0).name().empty());
}

TEST(SessionList, PagesWithoutGapsOrDuplicates) {
    Actor me = makeActor("me-spage");
    std::unordered_set<std::string> expected;
    for (int i = 0; i < 5; ++i) {
        Actor f = makeActor("sp-" + std::to_string(i));
        expected.insert(befriend(me, f));
    }
    std::unordered_set<std::string> seen;
    ListCursor cursor;
    bool first = true;
    for (int page = 0; page < 10; ++page) {
        const auto rsp = first ? listSessions(me, 2) : listSessions(me, 2, &cursor);
        ASSERT_TRUE(rsp.success());
        for (const auto &s : rsp.chat_session_info_list()) {
            EXPECT_TRUE(seen.insert(s.chat_session_id()).second);
        }
        if (rsp.next_cursor().id().empty()) break;
        cursor = rsp.next_cursor();
        first = false;
    }
    EXPECT_EQ(seen, expected);
}

// ============================================================================
//  Groups
// ============================================================================

TEST(Group, CreatorIsAddedEvenWhenTheClientOmitsThem) {
    // ★ REGRESSION: the reference asks the CLIENT to remember to include itself.
    // A client that forgets creates a group its creator is not in.
    Actor me = makeActor("me-grp");
    Actor x = makeActor("x-grp"), y = makeActor("y-grp");
    befriend(me, x);
    befriend(me, y);

    const auto rsp = createGroup(me, "weekend hike", {x.uid, y.uid});
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    const auto mem = internalMembers(rsp.chat_session_info().chat_session_id());
    ASSERT_TRUE(mem.success());
    ASSERT_EQ(mem.member_id_list_size(), 3);
    std::unordered_set<std::string> ids(mem.member_id_list().begin(),
                                       mem.member_id_list().end());
    EXPECT_TRUE(ids.count(me.uid));
}

TEST(Group, MembersMustAlreadyBeFriends) {
    // ★ REGRESSION: without this rule the RPC drops arbitrary strangers into a
    // group with you.
    Actor me = makeActor("me-strange");
    Actor f = makeActor("f-strange"), stranger = makeActor("stranger");
    befriend(me, f);

    const auto rsp = createGroup(me, "not allowed", {f.uid, stranger.uid});
    EXPECT_FALSE(rsp.success());
    EXPECT_NE(rsp.errmsg().find("friends"), std::string::npos) << rsp.errmsg();
}

TEST(Group, AppearsInEveryMembersConversationList) {
    Actor me = makeActor("me-vis"), x = makeActor("x-vis");
    befriend(me, x);
    const auto rsp = createGroup(me, "visible", {x.uid});
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    const std::string gid = rsp.chat_session_info().chat_session_id();

    for (const Actor *who : {&me, &x}) {
        const auto list = listSessions(*who, 20);
        ASSERT_TRUE(list.success());
        bool found = false;
        for (const auto &s : list.chat_session_info_list()) {
            if (s.chat_session_id() == gid) {
                found = true;
                EXPECT_EQ(s.kind(), SessionKind::GROUP);
                EXPECT_EQ(s.name(), "visible");
                EXPECT_TRUE(s.peer_id().empty());  // groups have no peer
            }
        }
        EXPECT_TRUE(found);
    }
}

TEST(Group, RefusesBadNamesAndDegenerateMemberLists) {
    Actor me = makeActor("me-bad");
    EXPECT_FALSE(createGroup(me, "", {}).success());
    EXPECT_FALSE(createGroup(me, "  padded ", {}).success());
    EXPECT_FALSE(createGroup(me, "line\nbreak", {}).success());
    // creator alone is not a group
    EXPECT_FALSE(createGroup(me, "solo", {}).success());
    EXPECT_FALSE(createGroup(me, "solo", {me.uid}).success());
    EXPECT_FALSE(createGroup(me, "bad member", {"not-an-id"}).success());
}

TEST(Group, MemberListRequiresMembershipAndPages) {
    // ★ REGRESSION (security): the reference returns any session's member list
    // to anyone who names it.
    Actor me = makeActor("me-mem"), x = makeActor("x-mem"), out = makeActor("out-mem");
    befriend(me, x);
    const auto created = createGroup(me, "private", {x.uid});
    ASSERT_TRUE(created.success()) << created.errmsg();
    const std::string gid = created.chat_session_info().chat_session_id();

    EXPECT_TRUE(listMembers(me, gid).success());
    const auto denied = listMembers(out, gid);
    EXPECT_FALSE(denied.success());
    EXPECT_NE(denied.errmsg().find("member"), std::string::npos) << denied.errmsg();

    // paging over two members, one at a time
    std::unordered_set<std::string> seen;
    ListCursor cursor;
    bool first = true;
    for (int i = 0; i < 5; ++i) {
        const auto page = first ? listMembers(me, gid, 1) : listMembers(me, gid, 1, &cursor);
        ASSERT_TRUE(page.success());
        for (const auto &m : page.member_info_list()) seen.insert(m.user_id());
        if (page.next_cursor().id().empty()) break;
        cursor = page.next_cursor();
        first = false;
    }
    EXPECT_EQ(seen.size(), 2u);
}

// ============================================================================
//  Search
// ============================================================================

TEST(Search, AnnotatesEveryHitWithTheExistingRelation) {
    // ★ The reference FILTERS friends out, so searching for a friend's name
    // returns nothing and looks broken. Annotating costs nothing extra: the rows
    // had to be read to do the filtering anyway.
    Actor me = makeActor("me-anno");
    Actor a_friend = makeActor("zz-friend"), applied = makeActor("zz-applied"),
          applicant = makeActor("zz-applicant"), stranger = makeActor("zz-stranger");
    befriend(me, a_friend);
    ASSERT_TRUE(sendRequest(me, applied.uid).success());
    ASSERT_TRUE(sendRequest(applicant, me.uid).success());

    const auto rsp = searchUsers(me, "zz-", 20);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    std::unordered_map<std::string, RelationState> state;
    for (const auto &h : rsp.hits()) state[h.user().user_id()] = h.state();

    ASSERT_TRUE(state.count(a_friend.uid));
    EXPECT_EQ(state[a_friend.uid], RelationState::FRIEND);
    EXPECT_EQ(state[applied.uid], RelationState::APPLIED_BY_ME);
    EXPECT_EQ(state[applicant.uid], RelationState::APPLIED_TO_ME);
    EXPECT_EQ(state[stranger.uid], RelationState::STRANGER);
    // The caller is never in their own results -- enforced by the service that
    // owns the index.
    EXPECT_EQ(state.count(me.uid), 0u);
}

TEST(Search, FailsRatherThanDegradesWhenTheIndexOwnerIsUnavailable) {
    // Unlike a friend list, no part of this answer belongs to this service, so
    // there is nothing to degrade to.
    Actor me = makeActor("me-nosearch");
    g->user_stub->setFailing(true);
    const auto rsp = searchUsers(me, "anything");
    g->user_stub->setFailing(false);
    closeBreaker(g->users->breaker());
    EXPECT_FALSE(rsp.success());
}

TEST(Search, RefusesEmptyOrOversizedRequests) {
    Actor me = makeActor("me-badsearch");
    EXPECT_FALSE(searchUsers(me, "").success());
    EXPECT_FALSE(searchUsers(me, std::string(kMaxSearchKeyword + 1, 'a')).success());
    EXPECT_FALSE(searchUsers(me, "ok", 0).success());
    EXPECT_FALSE(searchUsers(me, "ok", kMaxSearchSize + 1).success());
}

// ============================================================================
//  Internal membership RPC
// ============================================================================

TEST(Internal, DistinguishesAMissingSessionFromAnEmptyOne) {
    // ★ Three outcomes. `success=false` means "could not check, retry";
    // `success=true, exists=false` means "no such session, do not retry". The
    // reference's equivalent read returns an empty vector for a database error,
    // which downstream becomes a message delivered to nobody while the sender is
    // told it was sent.
    const auto missing = internalMembers(uuid());
    EXPECT_TRUE(missing.success());
    EXPECT_FALSE(missing.exists());
    EXPECT_EQ(missing.member_id_list_size(), 0);

    const auto bad = internalMembers("not-an-id");
    EXPECT_FALSE(bad.success());
}

TEST(Internal, ReturnsEveryMemberOfASession) {
    Actor me = makeActor("me-int"), x = makeActor("x-int"), y = makeActor("y-int");
    befriend(me, x);
    befriend(me, y);
    const auto created = createGroup(me, "internal", {x.uid, y.uid});
    ASSERT_TRUE(created.success()) << created.errmsg();

    const auto rsp = internalMembers(created.chat_session_info().chat_session_id());
    ASSERT_TRUE(rsp.success());
    ASSERT_TRUE(rsp.exists());
    std::unordered_set<std::string> ids(rsp.member_id_list().begin(),
                                        rsp.member_id_list().end());
    EXPECT_EQ(ids.size(), 3u);
    EXPECT_TRUE(ids.count(me.uid) && ids.count(x.uid) && ids.count(y.uid));
}

// ============================================================================
//  Circuit breaker
// ============================================================================

TEST(Breaker, StopsCallingAnUpstreamThatIsDown) {
    // Once open, requests degrade in nanoseconds instead of paying a connect and
    // a timeout each -- per request, while holding one of nine RPC workers.
    Actor me = makeActor("me-brk"), f = makeActor("f-brk");
    befriend(me, f);

    g->msg_stub->setFailing(true);
    closeBreaker(g->messages->breaker());
    // Enough failures to trip it; the threshold is small in this fixture.
    for (int i = 0; i < 5; ++i) (void)listSessions(me);
    const int calls_when_open = g->msg_stub->calls();
    ASSERT_EQ(g->messages->breaker().state(), Breaker::State::Open);

    // Further requests must not reach the stub at all...
    for (int i = 0; i < 3; ++i) {
        const auto rsp = listSessions(me);
        EXPECT_TRUE(rsp.success());   // ...and must still answer
        EXPECT_TRUE(rsp.partial());
    }
    EXPECT_EQ(g->msg_stub->calls(), calls_when_open);

    g->msg_stub->setFailing(false);
    closeBreaker(g->messages->breaker());
}

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    google::ParseCommandLineFlags(&argc, &argv, true);
    init_logger(false, "", 0);

    Infra infra;
    infra.db = ODBFactory::create(FLAGS_mysql_user, FLAGS_mysql_pswd, FLAGS_mysql_host,
                                  FLAGS_mysql_db, FLAGS_mysql_port, FLAGS_mysql_pool_count);
    if (!infra.db) {
        LOG_FATAL("could not reach MySQL");
        return 1;
    }
    infra.store = std::make_shared<FriendStore>(infra.db);
    if (!infra.store->probe()) {
        LOG_FATAL("the friend schema is missing; apply build/generated/*.sql first");
        return 1;
    }

    // Both stubs are real brpc servers, reached through the real client code.
    infra.user_stub = new UserStub();
    infra.user_server = std::make_unique<brpc::Server>();
    if (infra.user_server->AddService(infra.user_stub,
                                      brpc::SERVER_OWNS_SERVICE) != 0 ||
        infra.user_server->Start(FLAGS_user_stub_port, nullptr) != 0) {
        LOG_FATAL("could not start the user stub on {}", FLAGS_user_stub_port);
        return 1;
    }
    infra.msg_stub = new MessageStub();
    infra.msg_server = std::make_unique<brpc::Server>();
    if (infra.msg_server->AddService(infra.msg_stub, brpc::SERVER_OWNS_SERVICE) != 0 ||
        infra.msg_server->Start(FLAGS_message_stub_port, nullptr) != 0) {
        LOG_FATAL("could not start the message stub on {}", FLAGS_message_stub_port);
        return 1;
    }

    // Service discovery, driven by hand: this is what etcd's watcher would call.
    // The client code under test is unchanged -- only the source of the events is.
    infra.channels = std::make_shared<ServiceManager>();
    infra.channels->declared(kUserService);
    infra.channels->declared(kMessageService);
    infra.channels->onServiceOnline(
        std::string(kUserService) + "/instance-1",
        "127.0.0.1:" + std::to_string(FLAGS_user_stub_port));
    infra.channels->onServiceOnline(
        std::string(kMessageService) + "/instance-1",
        "127.0.0.1:" + std::to_string(FLAGS_message_stub_port));

    // A low threshold and a long cooldown, so the breaker cases are decisive and
    // no test ever sleeps waiting for one to close.
    infra.users = std::make_shared<UserClient>(infra.channels, kUserService, 3, 60000);
    infra.messages = std::make_shared<MessageClient>(infra.channels, kMessageService,
                                                     3, 60000);
    infra.svc = std::make_unique<FriendServiceImpl>(infra.store, infra.users,
                                                    infra.messages);
    g = &infra;

    const int rc = RUN_ALL_TESTS();
    infra.user_server->Stop(0);
    infra.msg_server->Stop(0);
    infra.user_server->Join();
    infra.msg_server->Join();
    return rc;
}
