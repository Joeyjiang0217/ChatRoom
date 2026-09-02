// Local unit tests for the gateway: the connection registry and the pure
// decisions in gateway_policy.hpp.
//
// No HTTP server, no WebSocket server, no upstream, no network. Everything the
// gateway can get WRONG rather than merely fail at lives here -- who gets told
// about an event, what each of them is told, and what a failure looks like from
// outside.
#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <thread>
#include <vector>

#include "connection_registry.hpp"
#include "gateway_policy.hpp"

using namespace chat_im;

namespace {

// A stand-in for a websocketpp connection. `connection_hdl` is a weak_ptr to
// void, so any shared_ptr will do: the registry only ever compares control
// blocks, it never dereferences one.
struct FakeConn {
    std::shared_ptr<int> owner = std::make_shared<int>(0);
    websocketpp::connection_hdl hdl() const { return websocketpp::connection_hdl(owner); }
};

UserInfo profile(const std::string &id, const std::string &nick,
                 const std::string &avatar) {
    UserInfo u;
    u.set_user_id(id);
    u.set_nickname(nick);
    u.set_avatar_id(avatar);
    return u;
}

}  // namespace

// ===========================================================================
//  Connection registry
// ===========================================================================

TEST(Registry, BindsAndFindsBothWays) {
    ConnectionRegistry reg;
    FakeConn c;
    EXPECT_FALSE(reg.bind(c.hdl(), "u-1", "s-1").evicted);

    ConnectionRegistry::hdl_t got;
    ASSERT_TRUE(reg.handleOf("u-1", &got));
    EXPECT_FALSE(got.owner_before(c.hdl()) || c.hdl().owner_before(got));

    std::string uid;
    ASSERT_TRUE(reg.userOf(c.hdl(), &uid));
    EXPECT_EQ(uid, "u-1");
    EXPECT_EQ(reg.size(), 1u);
}

TEST(Registry, AnUnknownUserIsOfflineNotAnError) {
    ConnectionRegistry reg;
    ConnectionRegistry::hdl_t got;
    EXPECT_FALSE(reg.handleOf("nobody", &got));
}

TEST(Registry, ASecondConnectionForTheSameUserEvictsTheFirst) {
    // ★ The single-connection model. Mirrors the user service, where a new login
    // invalidates the previous session -- keeping both sockets would mean
    // pushing to one whose credential has already been revoked.
    ConnectionRegistry reg;
    FakeConn first, second;
    reg.bind(first.hdl(), "u-1", "s-old");

    const auto res = reg.bind(second.hdl(), "u-1", "s-new");
    ASSERT_TRUE(res.evicted);
    EXPECT_FALSE(res.evicted_hdl.owner_before(first.hdl()) ||
                 first.hdl().owner_before(res.evicted_hdl));

    EXPECT_FALSE(reg.isBound(first.hdl()));
    EXPECT_TRUE(reg.isBound(second.hdl()));
    EXPECT_EQ(reg.size(), 1u);
}

TEST(Registry, RebindingTheSameHandleIsNotAnEviction) {
    ConnectionRegistry reg;
    FakeConn c;
    reg.bind(c.hdl(), "u-1", "s-1");
    EXPECT_FALSE(reg.bind(c.hdl(), "u-1", "s-2").evicted);
    EXPECT_EQ(reg.size(), 1u);
}

TEST(Registry, TheEvictedSocketsCloseHandlerDoesNotUnregisterTheLiveOne) {
    // ⚠️ REGRESSION. The order is: user reconnects -> bind() evicts and repoints
    // the user at the new socket -> only THEN does the old socket's close
    // handler run. An unbind that erased by user id would take the LIVE
    // connection out, and the user would stop receiving anything while
    // apparently connected.
    ConnectionRegistry reg;
    FakeConn first, second;
    reg.bind(first.hdl(), "u-1", "s-old");
    reg.bind(second.hdl(), "u-1", "s-new");

    reg.unbind(first.hdl());  // the late close handler

    ConnectionRegistry::hdl_t got;
    ASSERT_TRUE(reg.handleOf("u-1", &got));
    EXPECT_FALSE(got.owner_before(second.hdl()) || second.hdl().owner_before(got));
    EXPECT_EQ(reg.size(), 1u);
}

TEST(Registry, UnbindingAnUnknownHandleIsHarmless) {
    ConnectionRegistry reg;
    FakeConn c, other;
    reg.bind(c.hdl(), "u-1", "s-1");
    reg.unbind(other.hdl());
    EXPECT_EQ(reg.size(), 1u);
    reg.unbind(c.hdl());
    reg.unbind(c.hdl());  // twice
    EXPECT_EQ(reg.size(), 0u);
}

TEST(Registry, SnapshotCarriesTheSessionSoTheSweepCanRevalidate) {
    ConnectionRegistry reg;
    FakeConn a, b;
    reg.bind(a.hdl(), "u-a", "s-a");
    reg.bind(b.hdl(), "u-b", "s-b");

    const auto snap = reg.snapshot();
    ASSERT_EQ(snap.size(), 2u);
    std::vector<std::string> pairs;
    for (const auto &c : snap) pairs.push_back(c.user_id + "/" + c.session_id);
    std::sort(pairs.begin(), pairs.end());
    EXPECT_EQ(pairs[0], "u-a/s-a");
    EXPECT_EQ(pairs[1], "u-b/s-b");
}

TEST(Registry, SurvivesConcurrentBindsAndUnbinds) {
    // The HTTP threads push, the WebSocket thread binds and unbinds, and the
    // sweep thread snapshots -- all at once. This is the only shared mutable
    // state in the process.
    ConnectionRegistry reg;
    std::atomic<bool> stop{false};
    std::thread reader([&] {
        while (!stop.load()) {
            ConnectionRegistry::hdl_t h;
            (void)reg.handleOf("u-7", &h);
            (void)reg.snapshot();
        }
    });

    std::vector<std::thread> writers;
    for (int t = 0; t < 4; ++t) {
        writers.emplace_back([&, t] {
            for (int i = 0; i < 200; ++i) {
                FakeConn c;
                const auto res = reg.bind(c.hdl(), "u-" + std::to_string(i % 8), "s");
                (void)res;
                reg.unbind(c.hdl());
            }
        });
    }
    for (auto &w : writers) w.join();
    stop.store(true);
    reader.join();
    SUCCEED();  // no crash, no deadlock, no torn state
}

// ===========================================================================
//  Failure classification and correlation ids
// ===========================================================================

TEST(Status, EachFailureClassGetsItsOwnHttpCode) {
    // ★ The reference answers 200 to every one of these, so a client cannot
    // implement "log in again" or "retry later" without matching error strings.
    EXPECT_EQ(httpStatusFor(GwStatus::Ok), 200);
    EXPECT_EQ(httpStatusFor(GwStatus::BadBody), 400);
    EXPECT_EQ(httpStatusFor(GwStatus::Unauthenticated), 401);
    EXPECT_EQ(httpStatusFor(GwStatus::PayloadTooLarge), 413);
    EXPECT_EQ(httpStatusFor(GwStatus::Unavailable), 503);
}

TEST(RequestId, KeepsAUsableClientSuppliedId) {
    EXPECT_EQ(normalizeRequestId("abc-123"), "abc-123");
}

TEST(RequestId, MintsOneWhenTheClientSuppliesNothingUsable) {
    EXPECT_FALSE(normalizeRequestId("").empty());
    EXPECT_NE(normalizeRequestId(""), normalizeRequestId(""));
    // Too long: it ends up in every log line this request produces.
    EXPECT_NE(normalizeRequestId(std::string(kMaxRequestIdLen + 1, 'x')).size(),
              kMaxRequestIdLen + 1);
    // ⚠️ Control characters are attacker-controlled log injection: a newline in
    // a correlation id forges a log line.
    EXPECT_NE(normalizeRequestId("ok\nFATAL fake"), "ok\nFATAL fake");
    EXPECT_NE(normalizeRequestId(std::string("a\0b", 3)), std::string("a\0b", 3));
}

// ===========================================================================
//  Notification assembly
// ===========================================================================

TEST(Notify, FriendApplyTellsTheRespondentAndCarriesTheEventId) {
    FriendAddReq req;
    req.set_respondent_id("u-bob");
    FriendAddRsp rsp;
    rsp.set_success(true);
    rsp.set_event_id("ev-1");

    const auto out = pushesForFriendAdd("r-1", req, rsp, profile("u-alice", "Alice", "av-a"));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].recipient, "u-bob");
    EXPECT_EQ(out[0].message.type(), NotifyType::FRIEND_ADD_APPLY);
    EXPECT_EQ(out[0].message.request_id(), "r-1");
    EXPECT_GT(out[0].message.sent_at_ms(), 0);
    EXPECT_EQ(out[0].message.friend_add_apply().applicant().nickname(), "Alice");
    // Without the event id the client has to page the pending list to find the
    // request it was just told about.
    EXPECT_EQ(out[0].message.friend_add_apply().event_id(), "ev-1");
}

TEST(Notify, NothingIsPushedWhenTheCallDidNotSucceed) {
    FriendAddReq req;
    req.set_respondent_id("u-bob");
    FriendAddRsp rsp;
    rsp.set_success(false);
    EXPECT_TRUE(pushesForFriendAdd("r-1", req, rsp, profile("u-a", "A", "")).empty());

    FriendRemoveReq rreq;
    rreq.set_peer_id("u-bob");
    FriendRemoveRsp rrsp;
    rrsp.set_success(false);
    EXPECT_TRUE(pushesForFriendRemove("r-1", rreq, rrsp, "u-alice").empty());

    ChatSessionCreateReq creq;
    creq.add_member_id_list("u-bob");
    ChatSessionCreateRsp crsp;
    crsp.set_success(false);
    EXPECT_TRUE(pushesForChatSessionCreate("r-1", creq, crsp, "u-alice").empty());

    GetTransmitTargetRsp trsp;
    trsp.set_success(false);
    trsp.add_target_id_list("u-bob");
    EXPECT_TRUE(pushesForNewMessage("r-1", trsp, "u-alice").empty());
}

TEST(Notify, AcceptedApplicationProducesThreePushesNamedPerRecipient) {
    // ★ The SAME conversation, announced twice under two different names: a
    // one-to-one chat is displayed as the OTHER person, and there are two of
    // those in it. Broadcasting one identical message would give one of the two
    // a conversation named after themselves.
    FriendAddProcessRsp rsp;
    rsp.set_success(true);
    rsp.set_agreed(true);
    rsp.set_applicant_id("u-alice");
    rsp.set_chat_session_id("css-1");

    const auto out = pushesForFriendAddProcess(
        "r-1", rsp, profile("u-alice", "Alice", "av-a"), profile("u-bob", "Bob", "av-b"));
    ASSERT_EQ(out.size(), 3u);

    EXPECT_EQ(out[0].recipient, "u-alice");
    EXPECT_EQ(out[0].message.type(), NotifyType::FRIEND_ADD_PROCESS);
    EXPECT_TRUE(out[0].message.friend_add_process().agreed());
    EXPECT_EQ(out[0].message.friend_add_process().respondent().nickname(), "Bob");

    // Alice's copy of the new conversation is called "Bob"...
    EXPECT_EQ(out[1].recipient, "u-alice");
    EXPECT_EQ(out[1].message.type(), NotifyType::CHAT_SESSION_CREATE);
    const auto &for_alice = out[1].message.new_chat_session().chat_session_info();
    EXPECT_EQ(for_alice.chat_session_id(), "css-1");
    EXPECT_EQ(for_alice.kind(), SessionKind::SINGLE);
    EXPECT_EQ(for_alice.name(), "Bob");
    EXPECT_EQ(for_alice.avatar_id(), "av-b");
    EXPECT_EQ(for_alice.peer_id(), "u-bob");

    // ...and Bob's copy of the very same conversation is called "Alice".
    EXPECT_EQ(out[2].recipient, "u-bob");
    const auto &for_bob = out[2].message.new_chat_session().chat_session_info();
    EXPECT_EQ(for_bob.chat_session_id(), "css-1");
    EXPECT_EQ(for_bob.name(), "Alice");
    EXPECT_EQ(for_bob.avatar_id(), "av-a");
    EXPECT_EQ(for_bob.peer_id(), "u-alice");
}

TEST(Notify, ARejectionTellsOnlyTheApplicantAndCreatesNoConversation) {
    FriendAddProcessRsp rsp;
    rsp.set_success(true);
    rsp.set_agreed(false);
    rsp.set_applicant_id("u-alice");

    const auto out = pushesForFriendAddProcess(
        "r-1", rsp, profile("u-alice", "Alice", ""), profile("u-bob", "Bob", ""));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].recipient, "u-alice");
    EXPECT_FALSE(out[0].message.friend_add_process().agreed());
}

TEST(Notify, ARetryThatLostToAnEarlierRejectAnnouncesTheReject) {
    // ⚠️ The push must report what the application IS (rsp.agreed()), not what
    // the call asked for. A client retrying an accept after a timeout, where the
    // first attempt was actually a reject, must not tell the applicant they were
    // accepted.
    FriendAddProcessRsp rsp;
    rsp.set_success(true);
    rsp.set_agreed(false);  // settled earlier, as a reject
    rsp.set_applicant_id("u-alice");
    rsp.set_chat_session_id("");

    const auto out = pushesForFriendAddProcess(
        "r-1", rsp, profile("u-alice", "Alice", ""), profile("u-bob", "Bob", ""));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_FALSE(out[0].message.friend_add_process().agreed());
}

TEST(Notify, AnApplicationWithNoApplicantIdIsNotGuessedAt) {
    // The id comes from the friend service. If a deployment predates that field,
    // the correct behaviour is to push nothing rather than to invent a recipient.
    FriendAddProcessRsp rsp;
    rsp.set_success(true);
    rsp.set_agreed(true);
    rsp.set_chat_session_id("css-1");
    EXPECT_TRUE(pushesForFriendAddProcess("r-1", rsp, UserInfo(), UserInfo()).empty());
}

TEST(Notify, RemovalTellsThePeerWhoDroppedThem) {
    FriendRemoveReq req;
    req.set_peer_id("u-bob");
    FriendRemoveRsp rsp;
    rsp.set_success(true);

    const auto out = pushesForFriendRemove("r-1", req, rsp, "u-alice");
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].recipient, "u-bob");
    EXPECT_EQ(out[0].message.type(), NotifyType::FRIEND_REMOVE);
    EXPECT_EQ(out[0].message.friend_remove().peer_id(), "u-alice");
}

TEST(Notify, RemovingYourselfNotifiesNobody) {
    FriendRemoveReq req;
    req.set_peer_id("u-alice");
    FriendRemoveRsp rsp;
    rsp.set_success(true);
    EXPECT_TRUE(pushesForFriendRemove("r-1", req, rsp, "u-alice").empty());
}

TEST(Notify, GroupCreationTellsEveryMemberExceptTheCreator) {
    ChatSessionCreateReq req;
    req.set_name("team");
    req.add_member_id_list("u-bob");
    req.add_member_id_list("u-carol");
    req.add_member_id_list("u-alice");  // the friend service adds the creator anyway
    req.add_member_id_list("u-bob");    // a client may repeat an id
    ChatSessionCreateRsp rsp;
    rsp.set_success(true);
    auto *info = rsp.mutable_chat_session_info();
    info->set_chat_session_id("css-g");
    info->set_kind(SessionKind::GROUP);
    info->set_name("team");

    const auto out = pushesForChatSessionCreate("r-1", req, rsp, "u-alice");
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0].recipient, "u-bob");
    EXPECT_EQ(out[1].recipient, "u-carol");
    // A group is called the same thing for everyone, unlike a single chat.
    EXPECT_EQ(out[0].message.new_chat_session().chat_session_info().name(), "team");
    EXPECT_EQ(out[1].message.new_chat_session().chat_session_info().name(), "team");
}

TEST(Notify, ANewMessageGoesToEveryoneButTheSender) {
    // ★ transmit.proto returns the sender in target_id_list on purpose and
    // leaves the filtering here, because only the gateway knows which connection
    // the request came in on. With one connection per user, the sender simply
    // drops out.
    GetTransmitTargetRsp rsp;
    rsp.set_success(true);
    rsp.mutable_message()->set_message_id("m-1");
    rsp.add_target_id_list("u-alice");
    rsp.add_target_id_list("u-bob");
    rsp.add_target_id_list("u-carol");
    rsp.add_target_id_list("u-bob");

    const auto out = pushesForNewMessage("r-1", rsp, "u-alice");
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0].recipient, "u-bob");
    EXPECT_EQ(out[1].recipient, "u-carol");
    EXPECT_EQ(out[0].message.type(), NotifyType::CHAT_MESSAGE);
    // The whole message, not a "come and fetch it" ping: a ping would cost a
    // round trip against the storage service per delivered message.
    EXPECT_EQ(out[0].message.new_message().message().message_id(), "m-1");
}

TEST(Notify, ASoloConversationNotifiesNobody) {
    // Every member of the session is the sender.
    GetTransmitTargetRsp rsp;
    rsp.set_success(true);
    rsp.add_target_id_list("u-alice");
    EXPECT_TRUE(pushesForNewMessage("r-1", rsp, "u-alice").empty());
}

int main(int argc, char *argv[]) {
    testing::InitGoogleTest(&argc, argv);
    chat_im::init_logger(false, "", 0);
    return RUN_ALL_TESTS();
}
