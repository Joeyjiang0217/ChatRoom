// Integration tests against real MySQL, Elasticsearch and RabbitMQ, but WITHOUT
// etcd: the storage and query paths are validated before service discovery is
// layered on top. Splitting it this way means a failure here is unambiguously a
// bug in this service, not in how it found its upstream.
//
// Test isolation: every case mints its own chat_session_id and cleans up after
// itself. The three backing stores are shared and persistent, so leaning on
// state left by an earlier case would make --gtest_filter runs behave
// differently from full runs -- the kind of order dependency that only shows up
// once someone tries to debug a single test.
#include <gtest/gtest.h>
#include <gflags/gflags.h>
#include <brpc/server.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "logger.hpp"
#include "mysql.hpp"
#include "es.hpp"
#include "mq.hpp"
#include "channel.hpp"
#include "message_service.hpp"
#include "fake_user_service.hpp"

DEFINE_string(mysql_host, "127.0.0.1", "MySQL host");
DEFINE_int32(mysql_port, 3306, "MySQL port");
DEFINE_string(mysql_user, "chat_im", "MySQL user");
DEFINE_string(mysql_pswd, "", "MySQL password (pass via --flagfile)");
DEFINE_string(mysql_db, "chat_im", "MySQL database");
DEFINE_int32(mysql_pool_count, 4, "MySQL connection pool size");
DEFINE_string(es_host, "http://127.0.0.1:9200/", "Elasticsearch URL");
DEFINE_string(es_index, "chat_im_message_test", "Elasticsearch index for tests");
DEFINE_string(mq_host, "127.0.0.1:5672", "RabbitMQ host");
DEFINE_string(mq_user, "guest", "RabbitMQ user");
DEFINE_string(mq_pswd, "guest", "RabbitMQ password");
DEFINE_int32(fake_user_port, 20004, "port for the in-process user service stub");

using namespace chat_im;

// ============================================================================
//  Shared fixture
// ============================================================================

namespace {

struct Infra {
    std::shared_ptr<odb::core::database>  db;
    std::shared_ptr<elasticlient::Client> es;
    MessageTable::ptr           messages;
    ChatSessionMemberTable::ptr members;
    IndexBacklogTable::ptr      backlog;
    ServiceManager::ptr         channels;
    std::unique_ptr<MessageServiceImpl> svc;

    // The user service stub runs as a real brpc server on a loopback port, so
    // the call under test goes through an actual channel rather than a direct
    // method call -- otherwise the transport-failure path could never be
    // exercised.
    FakeUserService *fake_user = nullptr;
    std::unique_ptr<brpc::Server> fake_server;
};

Infra *g_infra = nullptr;
const char *kUserService = "/service/user_service";

// Ids are VARCHAR(64), and derived user ids add a prefix on top, so the tag has
// to be bounded -- a gtest name is easily 50 characters and would otherwise push
// the value past the column width. (Which is how this helper was first caught:
// the insert failed with error 1406, classified as a permanent Reject, exactly
// as intended.)
std::string uniqueSession(const char *tag) {
    static std::atomic<int> n{0};
    return std::string("t-") + std::string(tag).substr(0, 12) + "-" +
           std::to_string(::time(nullptr)) + "-" + std::to_string(n.fetch_add(1));
}

// Base timestamp for every message these tests construct. MILLISECONDS since the
// epoch, matching MessageInfo.timestamp -- cases that care about ordering offset
// from this rather than writing bare literals, so the unit is stated once and the
// intervals between messages stay readable.
constexpr long long kTsBase = 1700000000000;

// Builds the queue payload the transmit service would publish.
MessageEnvelope makeText(const std::string &ssid, const std::string &uid,
                         const std::string &mid, const std::string &body,
                         long long ts = kTsBase) {
    MessageEnvelope env;
    env.set_request_id("rid-" + mid);
    MessageInfo *m = env.mutable_message();
    m->set_message_id(mid);
    m->set_chat_session_id(ssid);
    m->set_timestamp(ts);
    m->mutable_sender()->set_user_id(uid);
    m->mutable_content()->mutable_text()->set_content(body);
    return env;
}

// The "On" variants take the service explicitly: a few cases need one built
// with different settings (a shorter breaker cooldown, an unverified index)
// while sharing the same tables and the same stub.
ConsumeResult feedOn(MessageServiceImpl &svc, const MessageEnvelope &env) {
    const std::string bytes = env.SerializeAsString();
    return svc.onMessage(bytes.data(), bytes.size());
}

ConsumeResult feed(const MessageEnvelope &env) { return feedOn(*g_infra->svc, env); }

GetRecentMsgRsp recentOn(MessageServiceImpl &svc, const std::string &ssid,
                         const std::string &uid, int count = 20,
                         const MsgCursor *cursor = nullptr) {
    GetRecentMsgReq req;
    GetRecentMsgRsp rsp;
    req.set_request_id("rid-recent");
    req.set_user_id(uid);
    req.set_chat_session_id(ssid);
    req.set_count(count);
    if (cursor) req.mutable_cursor()->CopyFrom(*cursor);
    svc.GetRecentMsg(nullptr, &req, &rsp, nullptr);
    return rsp;
}

GetRecentMsgRsp recent(const std::string &ssid, const std::string &uid, int count = 20,
                       const MsgCursor *cursor = nullptr) {
    return recentOn(*g_infra->svc, ssid, uid, count, cursor);
}

// A service sharing the infrastructure but with its own breaker settings, and
// optionally its own Elasticsearch endpoint (a dead one, to test what happens
// when the index cannot be reached).
std::unique_ptr<MessageServiceImpl> makeService(
    int breaker_threshold, long long breaker_cooldown_ms,
    std::shared_ptr<elasticlient::Client> es = nullptr) {
    return std::make_unique<MessageServiceImpl>(
        g_infra->messages, g_infra->members, g_infra->backlog,
        es ? es : g_infra->es, FLAGS_es_index, g_infra->channels, kUserService,
        breaker_threshold, breaker_cooldown_ms);
}

class MessageTest : public testing::Test {
protected:
    void SetUp() override {
        _ssid = uniqueSession(testing::UnitTest::GetInstance()
                                  ->current_test_info()->name());
        _uid = "u-" + _ssid;
        ASSERT_TRUE(g_infra->members->add(_ssid, _uid));
    }
    void TearDown() override { g_infra->messages->removeSession(_ssid); }

    std::string _ssid, _uid;
};

}  // namespace

// ============================================================================
//  Write path
// ============================================================================

TEST_F(MessageTest, StoresATextMessageAndMakesItSearchable) {
    ASSERT_EQ(feed(makeText(_ssid, _uid, _ssid + "-m1", "let us have noodles")),
              ConsumeResult::Ok);

    auto rsp = recent(_ssid, _uid);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    ASSERT_EQ(rsp.msg_list_size(), 1);
    EXPECT_EQ(rsp.msg_list(0).content().text().content(), "let us have noodles");

    // Elasticsearch is near-real-time: without an explicit refresh a document
    // just indexed is not yet visible to search, and the test would fail for
    // reasons that look like a broken query.
    ASSERT_TRUE(esRefresh(g_infra->es, FLAGS_es_index));

    MsgSearchReq req;
    MsgSearchRsp sr;
    req.set_request_id("rid-search");
    req.set_user_id(_uid);
    req.set_chat_session_id(_ssid);
    req.set_search_key("noodles");
    req.set_count(10);
    g_infra->svc->MsgSearch(nullptr, &req, &sr, nullptr);
    ASSERT_TRUE(sr.success()) << sr.errmsg();
    ASSERT_EQ(sr.msg_list_size(), 1);
    EXPECT_EQ(sr.msg_list(0).message_id(), _ssid + "-m1");
}

TEST_F(MessageTest, EmojiSurvivesTheWholePath) {
    // MySQL's "utf8" is utf8mb3 and cannot encode a 4-byte character, so a chat
    // backend configured with it rejects every emoji with error 1366 -- at the
    // connection layer, even when the column is utf8mb4.
    const std::string body = "\xE5\x8D\x88\xE9\xA5\xAD \xF0\x9F\x98\x82\xF0\x9F\x8D\x9C";
    ASSERT_EQ(feed(makeText(_ssid, _uid, _ssid + "-e1", body)), ConsumeResult::Ok);

    auto rsp = recent(_ssid, _uid);
    ASSERT_EQ(rsp.msg_list_size(), 1);
    EXPECT_EQ(rsp.msg_list(0).content().text().content(), body);
}

TEST_F(MessageTest, StoresFileMetadataWithoutEverTouchingTheBytes) {
    MessageEnvelope env = makeText(_ssid, _uid, _ssid + "-f1", "x");
    auto *f = env.mutable_message()->mutable_content()->mutable_file();
    f->set_file_id("file-abc-123");
    f->set_file_name("annual report.pdf");
    f->set_file_size(2097152);
    ASSERT_EQ(feed(env), ConsumeResult::Ok);

    auto rsp = recent(_ssid, _uid);
    ASSERT_EQ(rsp.msg_list_size(), 1);
    const auto &got = rsp.msg_list(0).content().file();
    EXPECT_EQ(got.file_id(), "file-abc-123");
    EXPECT_EQ(got.file_name(), "annual report.pdf");
    EXPECT_EQ(got.file_size(), 2097152);
}

TEST_F(MessageTest, RedeliveryIsIdempotent) {
    // At-least-once delivery guarantees this happens. The UNIQUE index on
    // message_id turns the second attempt into a no-op rather than a duplicate
    // row -- and the consumer must read that as success, or the message would
    // bounce between the queue and the database forever.
    const auto env = makeText(_ssid, _uid, _ssid + "-dup", "sent once");
    ASSERT_EQ(feed(env), ConsumeResult::Ok);
    ASSERT_EQ(feed(env), ConsumeResult::Ok);
    ASSERT_EQ(feed(env), ConsumeResult::Ok);

    auto rsp = recent(_ssid, _uid);
    EXPECT_EQ(rsp.msg_list_size(), 1);
}

TEST_F(MessageTest, MalformedBytesAreRejectedNotRetried) {
    const std::string junk = "this is definitely not a protobuf";
    EXPECT_EQ(g_infra->svc->onMessage(junk.data(), junk.size()), ConsumeResult::Reject);
    // Reject, never Retry: the defect is in the message, so redelivering it
    // reproduces the failure forever and would spin the single-threaded
    // consumer at thousands of attempts per second.
    EXPECT_EQ(recent(_ssid, _uid).msg_list_size(), 0);
}

TEST_F(MessageTest, ParsableButInvalidMessagesAreAlsoPoison) {
    // proto3 has no `required`, so this deserializes perfectly and would become
    // a row no query can return and no user can see.
    MessageEnvelope env;
    env.mutable_message()->set_message_id("only-an-id");
    const std::string bytes = env.SerializeAsString();
    EXPECT_EQ(g_infra->svc->onMessage(bytes.data(), bytes.size()), ConsumeResult::Reject);
    EXPECT_EQ(recent(_ssid, _uid).msg_list_size(), 0);
}

TEST_F(MessageTest, OnePoisonMessageDoesNotBlockTheOnesBehindIt) {
    // The assertion that matters most in this file. Without dead-lettering, a
    // single malformed message requeues forever and every message behind it --
    // including plain text ones -- never gets stored at all.
    const std::string junk = "\xff\xfe\xfd garbage";
    EXPECT_EQ(g_infra->svc->onMessage(junk.data(), junk.size()), ConsumeResult::Reject);
    EXPECT_EQ(feed(makeText(_ssid, _uid, _ssid + "-after", "still works")),
              ConsumeResult::Ok);
    auto rsp = recent(_ssid, _uid);
    ASSERT_EQ(rsp.msg_list_size(), 1);
    EXPECT_EQ(rsp.msg_list(0).content().text().content(), "still works");
}

TEST_F(MessageTest, IndexFailureLeavesTheMessageStoredAndRecordsRepairWork) {
    // A service whose Elasticsearch is unreachable. The message must still be
    // persisted, the delivery must still be acknowledged, and the gap must be
    // written down somewhere countable.
    auto dead_es = ESClientFactory::create({"http://127.0.0.1:59999/"});
    MessageServiceImpl broken(g_infra->messages, g_infra->members, g_infra->backlog,
                              dead_es, FLAGS_es_index, g_infra->channels, kUserService);

    const std::string mid = _ssid + "-noidx";
    const auto env = makeText(_ssid, _uid, mid, "indexed nowhere");
    const std::string bytes = env.SerializeAsString();

    // Ok, not Retry: requeueing would re-run the insert, and with ES actually
    // down every message would bounce forever -- a search outage escalating
    // into total loss of persistence.
    EXPECT_EQ(broken.onMessage(bytes.data(), bytes.size()), ConsumeResult::Ok);

    auto rsp = recent(_ssid, _uid);
    ASSERT_EQ(rsp.msg_list_size(), 1) << "message must survive an index failure";
    EXPECT_GT(g_infra->backlog->pending(), 0u) << "the gap must be recorded, not just logged";
    g_infra->backlog->clear(mid);
}

// ============================================================================
//  Read path
// ============================================================================

TEST_F(MessageTest, AnEmptyConversationIsNotAnError) {
    auto rsp = recent(_ssid, _uid);
    EXPECT_TRUE(rsp.success()) << rsp.errmsg();
    EXPECT_EQ(rsp.msg_list_size(), 0);
    EXPECT_FALSE(rsp.has_more());
}

TEST_F(MessageTest, ResultsComeBackOldestFirst) {
    for (int i = 1; i <= 5; ++i)
        ASSERT_EQ(feed(makeText(_ssid, _uid, _ssid + "-o" + std::to_string(i),
                                "body " + std::to_string(i), kTsBase + i)),
                  ConsumeResult::Ok);
    auto rsp = recent(_ssid, _uid);
    ASSERT_EQ(rsp.msg_list_size(), 5);
    for (int i = 0; i < 5; ++i)
        EXPECT_EQ(rsp.msg_list(i).message_id(), _ssid + "-o" + std::to_string(i + 1));
}

TEST_F(MessageTest, PagingMessagesSharingATimestampLosesNothing) {
    // create_time is not unique, so ordering on it alone is not a total order,
    // and a cursor over a non-total order is broken both ways: `<` skips every
    // message sharing the cursor's timestamp, `<=` returns them all again. The
    // tie-breaker on message_id is what fixes it.
    //
    // Note this case did NOT become obsolete when timestamps moved from seconds
    // to milliseconds. Finer resolution makes collisions rarer, not impossible --
    // and "rarer" is the worst thing a correctness bug can be, because it passes
    // every test run and then shows up in the busiest conversations. The test
    // forces the collision instead of hoping for one.
    const long long shared_ts = kTsBase + 9999;
    for (int i = 1; i <= 5; ++i)
        ASSERT_EQ(feed(makeText(_ssid, _uid, _ssid + "-s" + std::to_string(i),
                                "b", shared_ts)), ConsumeResult::Ok);

    std::vector<std::string> seen;
    MsgCursor cursor;
    bool first = true;
    for (int page = 0; page < 6; ++page) {
        auto rsp = recent(_ssid, _uid, 2, first ? nullptr : &cursor);
        ASSERT_TRUE(rsp.success()) << rsp.errmsg();
        for (const auto &m : rsp.msg_list()) seen.push_back(m.message_id());
        if (rsp.has_more() == false) break;
        cursor = rsp.next_cursor();
        first = false;
    }
    std::sort(seen.begin(), seen.end());
    EXPECT_EQ(seen.size(), 5u) << "every message must appear exactly once";
    EXPECT_EQ(std::adjacent_find(seen.begin(), seen.end()), seen.end()) << "no duplicates";
}

TEST_F(MessageTest, HistoryRangeIsInclusiveOnBothEnds) {
    for (int i = 0; i < 5; ++i)
        ASSERT_EQ(feed(makeText(_ssid, _uid, _ssid + "-h" + std::to_string(i),
                                "b", kTsBase + 100 + i)), ConsumeResult::Ok);

    GetHistoryMsgReq req;
    GetHistoryMsgRsp rsp;
    req.set_request_id("rid-hist");
    req.set_user_id(_uid);
    req.set_chat_session_id(_ssid);
    req.set_start_time(kTsBase + 101);
    req.set_over_time(kTsBase + 103);
    req.set_count(20);
    g_infra->svc->GetHistoryMsg(nullptr, &req, &rsp, nullptr);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    EXPECT_EQ(rsp.msg_list_size(), 3) << "both endpoints are inclusive";
}

TEST_F(MessageTest, PageSizeIsClampedServerSide) {
    for (int i = 0; i < 5; ++i)
        ASSERT_EQ(feed(makeText(_ssid, _uid, _ssid + "-c" + std::to_string(i),
                                "b", kTsBase + 200 + i)), ConsumeResult::Ok);
    auto rsp = recent(_ssid, _uid, 1000000);  // caller asks for everything
    EXPECT_LE(rsp.msg_list_size(), kMaxPageSize);
}

TEST_F(MessageTest, SearchDoesNotLeakAcrossSessions) {
    const std::string other = uniqueSession("other");
    ASSERT_TRUE(g_infra->members->add(other, _uid));
    ASSERT_EQ(feed(makeText(_ssid, _uid, _ssid + "-mine", "shared secret word")),
              ConsumeResult::Ok);
    ASSERT_EQ(feed(makeText(other, _uid, other + "-theirs", "shared secret word")),
              ConsumeResult::Ok);
    ASSERT_TRUE(esRefresh(g_infra->es, FLAGS_es_index));

    MsgSearchReq req;
    MsgSearchRsp rsp;
    req.set_request_id("rid-leak");
    req.set_user_id(_uid);
    req.set_chat_session_id(_ssid);
    req.set_search_key("secret");
    req.set_count(20);
    g_infra->svc->MsgSearch(nullptr, &req, &rsp, nullptr);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    for (const auto &m : rsp.msg_list())
        EXPECT_EQ(m.chat_session_id(), _ssid) << "a filter on the wrong field would match both";
    g_infra->messages->removeSession(other);
}

TEST_F(MessageTest, SearchIsNotSilentlyTruncatedAtTen) {
    // Elasticsearch returns 10 hits when a query omits `size`, so a wrapper that
    // never sets it caps every result set at 10 with no error and no log line.
    for (int i = 0; i < 15; ++i)
        ASSERT_EQ(feed(makeText(_ssid, _uid, _ssid + "-t" + std::to_string(i),
                                "distinctive haystack token", kTsBase + 300 + i)),
                  ConsumeResult::Ok);
    ASSERT_TRUE(esRefresh(g_infra->es, FLAGS_es_index));

    MsgSearchReq req;
    MsgSearchRsp rsp;
    req.set_request_id("rid-trunc");
    req.set_user_id(_uid);
    req.set_chat_session_id(_ssid);
    req.set_search_key("haystack");
    req.set_count(15);
    g_infra->svc->MsgSearch(nullptr, &req, &rsp, nullptr);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    EXPECT_EQ(rsp.msg_list_size(), 15) << "would be 10 if size were left to the default";
}

// ============================================================================
//  Authorization
// ============================================================================

TEST_F(MessageTest, NonMembersAreDeniedAndLearnNothing) {
    ASSERT_EQ(feed(makeText(_ssid, _uid, _ssid + "-priv", "private conversation")),
              ConsumeResult::Ok);

    auto rsp = recent(_ssid, "u-somebody-else");
    EXPECT_FALSE(rsp.success());
    EXPECT_EQ(rsp.msg_list_size(), 0) << "denial must not still return the data";
    // The message deliberately does not distinguish "no such session" from "not
    // a member": doing so would let a caller enumerate which sessions exist.
    EXPECT_EQ(rsp.errmsg().find(_ssid), std::string::npos)
        << "the error must not echo the session id back";
}

TEST_F(MessageTest, RequestsWithoutAnAuthenticatedUserAreRejected) {
    auto rsp = recent(_ssid, "");
    EXPECT_FALSE(rsp.success());
}

// ============================================================================
//  Upstream degradation
// ============================================================================

TEST_F(MessageTest, SenderProfilesAreFetchedInOneBatchCall) {
    // Twenty messages, two distinct senders -- what a one-to-one chat looks
    // like. Deduplicating before the call is what keeps the batch small; without
    // it this page would ask for twenty ids to get two answers.
    const std::string peer = "u-peer-" + _ssid;
    ASSERT_TRUE(g_infra->members->add(_ssid, peer));
    for (int i = 0; i < 20; ++i) {
        auto env = makeText(_ssid, (i % 2) ? peer : _uid,
                            _ssid + "-b" + std::to_string(i), "b", kTsBase + 400 + i);
        ASSERT_EQ(feed(env), ConsumeResult::Ok);
    }

    const int before = g_infra->fake_user->calls();
    auto rsp = recent(_ssid, _uid, 20);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    ASSERT_EQ(rsp.msg_list_size(), 20);
    EXPECT_EQ(g_infra->fake_user->calls() - before, 1)
        << "one call for the whole page, not one per message";
    EXPECT_EQ(rsp.msg_list(0).sender().nickname().empty(), false);
    EXPECT_FALSE(rsp.partial());
}

TEST_F(MessageTest, AnUpstreamOutageDegradesInsteadOfFailing) {
    ASSERT_EQ(feed(makeText(_ssid, _uid, _ssid + "-d1", "still readable")),
              ConsumeResult::Ok);

    g_infra->fake_user->setMode(FakeUserService::Mode::Transport);
    auto rsp = recent(_ssid, _uid);
    g_infra->fake_user->setMode(FakeUserService::Mode::Normal);

    // The messages are this service's own data and are perfectly good; only the
    // display names are missing. Failing the whole request would blank a chat
    // window because a profile lookup timed out.
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    ASSERT_EQ(rsp.msg_list_size(), 1);
    EXPECT_EQ(rsp.msg_list(0).content().text().content(), "still readable");
    EXPECT_EQ(rsp.msg_list(0).sender().user_id(), _uid) << "the id is still known";
    EXPECT_TRUE(rsp.msg_list(0).sender().nickname().empty());
    EXPECT_TRUE(rsp.partial()) << "degradation must be announced, not silent";
}

TEST_F(MessageTest, ABusinessLevelUpstreamErrorAlsoDegrades) {
    // Distinct from the transport failure above: the call got through and the
    // service answered "no". Checking only one of the two levels would read this
    // as a successful empty result.
    ASSERT_EQ(feed(makeText(_ssid, _uid, _ssid + "-d2", "body")), ConsumeResult::Ok);
    g_infra->fake_user->setMode(FakeUserService::Mode::Business);
    auto rsp = recent(_ssid, _uid);
    g_infra->fake_user->setMode(FakeUserService::Mode::Normal);

    ASSERT_TRUE(rsp.success());
    EXPECT_TRUE(rsp.partial());
}

TEST_F(MessageTest, PartialBatchResponsesAreReportedNotPapperedOver) {
    // A batch call answering only some of the requested ids is legal. Filling
    // the gaps with operator[] would default-construct blank profiles and ship
    // messages with no sender at all -- success=true, nothing logged, and a
    // client with no way to tell.
    const std::string peer = "u-peer2-" + _ssid;
    ASSERT_TRUE(g_infra->members->add(_ssid, peer));
    ASSERT_EQ(feed(makeText(_ssid, _uid, _ssid + "-p1", "a", kTsBase + 500)), ConsumeResult::Ok);
    ASSERT_EQ(feed(makeText(_ssid, peer, _ssid + "-p2", "b", kTsBase + 501)), ConsumeResult::Ok);

    g_infra->fake_user->setMode(FakeUserService::Mode::Partial);
    auto rsp = recent(_ssid, _uid);
    g_infra->fake_user->setMode(FakeUserService::Mode::Normal);

    ASSERT_TRUE(rsp.success());
    ASSERT_EQ(rsp.msg_list_size(), 2);
    EXPECT_TRUE(rsp.partial()) << "a partially answered batch is a degraded response";
    for (const auto &m : rsp.msg_list())
        EXPECT_FALSE(m.sender().user_id().empty()) << "the id is always known";
}

// ============================================================================
//  Circuit breaking -- what a KNOWN-bad upstream is allowed to cost
// ============================================================================

TEST_F(MessageTest, RepeatedTransportFailuresStopTheCallsAltogether) {
    // Degrading is only half the answer. Each degraded read above still paid a
    // full connect-and-timeout before giving up, on an RPC worker thread -- so
    // an upstream outage still consumes this service's capacity even though its
    // own data is fine. The breaker is what stops the paying.
    auto svc = makeService(/*threshold*/ 2, /*cooldown_ms*/ 60000);
    ASSERT_EQ(feedOn(*svc, makeText(_ssid, _uid, _ssid + "-cb1", "body")), ConsumeResult::Ok);

    g_infra->fake_user->setMode(FakeUserService::Mode::Transport);
    const int before = g_infra->fake_user->calls();
    for (int i = 0; i < 8; ++i) {
        auto rsp = recentOn(*svc, _ssid, _uid);
        ASSERT_TRUE(rsp.success()) << "the breaker must degrade reads, never fail them";
        EXPECT_TRUE(rsp.partial());
    }
    g_infra->fake_user->setMode(FakeUserService::Mode::Normal);

    // Two failures to learn it is down, then nothing: the remaining six reads
    // never touched the network.
    EXPECT_EQ(g_infra->fake_user->calls() - before, 2)
        << "an open breaker must not keep calling a dead upstream";
    EXPECT_EQ(svc->userBreaker().state(), Breaker::State::Open);
}

TEST_F(MessageTest, ABusinessErrorDoesNotTripTheBreaker) {
    // Reachable and answering, just refusing. Nothing is piling up, so there is
    // nothing to protect against -- and tripping here would let one malformed
    // request disable a healthy dependency for every other caller.
    auto svc = makeService(/*threshold*/ 2, /*cooldown_ms*/ 60000);
    ASSERT_EQ(feedOn(*svc, makeText(_ssid, _uid, _ssid + "-cb2", "body")), ConsumeResult::Ok);

    g_infra->fake_user->setMode(FakeUserService::Mode::Business);
    const int before = g_infra->fake_user->calls();
    for (int i = 0; i < 5; ++i) EXPECT_TRUE(recentOn(*svc, _ssid, _uid).partial());
    g_infra->fake_user->setMode(FakeUserService::Mode::Normal);

    EXPECT_EQ(g_infra->fake_user->calls() - before, 5) << "every call must still go out";
    EXPECT_EQ(svc->userBreaker().state(), Breaker::State::Closed);
}

TEST_F(MessageTest, TheBreakerRecoversOnItsOwnOnceTheUpstreamReturns) {
    auto svc = makeService(/*threshold*/ 2, /*cooldown_ms*/ 300);
    ASSERT_EQ(feedOn(*svc, makeText(_ssid, _uid, _ssid + "-cb3", "body")), ConsumeResult::Ok);

    g_infra->fake_user->setMode(FakeUserService::Mode::Transport);
    for (int i = 0; i < 4; ++i) recentOn(*svc, _ssid, _uid);
    ASSERT_EQ(svc->userBreaker().state(), Breaker::State::Open);

    g_infra->fake_user->setMode(FakeUserService::Mode::Normal);
    // Still open: the breaker does not know anything changed, and that is the
    // cost of the design -- recovery is detected, not announced.
    EXPECT_TRUE(recentOn(*svc, _ssid, _uid).partial());

    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    auto rsp = recentOn(*svc, _ssid, _uid);  // this one is the probe
    EXPECT_FALSE(rsp.partial()) << "the probe should have succeeded and closed the breaker";
    ASSERT_EQ(rsp.msg_list_size(), 1);
    EXPECT_EQ(rsp.msg_list(0).sender().nickname(), "nick-" + _uid);
    EXPECT_EQ(svc->userBreaker().state(), Breaker::State::Closed);
}

// ============================================================================
//  Startup gate -- what is checked before the first message
// ============================================================================

TEST_F(MessageTest, AnUnverifiedIndexSendsTextToTheBacklogInsteadOfCreatingOne) {
    // Elasticsearch was unreachable at startup, so the index mapping was never
    // verified, and it is STILL unreachable here. Indexing anyway would not
    // fail: ES would CREATE the index, guessing every field's type -- ids as
    // analyzed text -- and that guess cannot be corrected without reindexing.
    // So the write is deliberately not attempted, and the work is queued.
    auto dead_es = ESClientFactory::create({"http://127.0.0.1:59999/"});
    auto svc = makeService(3, 5000, dead_es);
    svc->setIndexReady(false);

    const std::string mid = _ssid + "-gate";
    ASSERT_EQ(feedOn(*svc, makeText(_ssid, _uid, mid, "not indexed yet")), ConsumeResult::Ok);

    // Stored, acknowledged, and written down.
    EXPECT_EQ(recentOn(*svc, _ssid, _uid).msg_list_size(), 1);
    auto entry = g_infra->backlog->find(mid);
    ASSERT_TRUE(entry != nullptr) << "the skipped index write must be recoverable";
    EXPECT_NE(entry->last_error().find("not yet verified"), std::string::npos)
        << "the reason matters: a repair job handles this differently from a failed write";
    g_infra->backlog->clear(mid);
}

TEST_F(MessageTest, IndexingResumesByItselfOnceElasticsearchIsBack) {
    // The other side of the gate. Starting without a verified index must not be
    // a one-way door -- if it were, an Elasticsearch blip during a deployment
    // would mean every message stored from then until someone noticed is
    // unsearchable, and a restart would be the only cure.
    //
    // Here the cluster is reachable, so the first message that arrives pays one
    // creation attempt, finds the index, and indexing carries on normally. No
    // operator, no restart.
    auto svc = makeService(3, 5000);
    svc->setIndexReady(false);

    const std::string mid = _ssid + "-heal";
    ASSERT_EQ(feedOn(*svc, makeText(_ssid, _uid, mid, "searchable after all")),
              ConsumeResult::Ok);

    EXPECT_TRUE(g_infra->backlog->find(mid) == nullptr)
        << "the recheck succeeded, so there is no repair work to record";
    ASSERT_TRUE(esRefresh(g_infra->es, FLAGS_es_index));

    MsgSearchReq req;
    MsgSearchRsp rsp;
    req.set_request_id("rid-heal");
    req.set_user_id(_uid);
    req.set_chat_session_id(_ssid);
    req.set_search_key("searchable");
    req.set_count(10);
    svc->MsgSearch(nullptr, &req, &rsp, nullptr);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    EXPECT_EQ(rsp.msg_list_size(), 1);
}

TEST_F(MessageTest, TheTablesAreProbedBeforeAnythingIsConsumed) {
    // The startup gate itself. Cheap enough to run against every table, and it
    // turns "a message arrived and the schema is wrong" -- which classifies as
    // Systemic and takes the process down under load -- into a service that
    // simply refuses to start.
    EXPECT_TRUE(g_infra->messages->probe());
    EXPECT_TRUE(g_infra->members->probe());
    EXPECT_TRUE(g_infra->backlog->probe());
}

// ============================================================================
//  Conversation list -- the cross-service N+1 this batch RPC removes
// ============================================================================

TEST_F(MessageTest, LastMessageOfManySessionsTakesOneCall) {
    std::vector<std::string> sessions;
    for (int s = 0; s < 5; ++s) {
        const std::string ss = uniqueSession("multi");
        ASSERT_TRUE(g_infra->members->add(ss, _uid));
        sessions.push_back(ss);
        for (int i = 0; i < 3; ++i)
            ASSERT_EQ(feed(makeText(ss, _uid, ss + "-m" + std::to_string(i),
                                    "body " + std::to_string(i), kTsBase + 600 + i)),
                      ConsumeResult::Ok);
    }

    GetSessionsLastMsgReq req;
    GetSessionsLastMsgRsp rsp;
    req.set_request_id("rid-list");
    req.set_user_id(_uid);
    for (const auto &s : sessions) req.add_chat_session_id_list(s);

    const int before = g_infra->fake_user->calls();
    g_infra->svc->GetSessionsLastMsg(nullptr, &req, &rsp, nullptr);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    EXPECT_EQ(rsp.last_msg().size(), 5u);
    for (const auto &s : sessions) {
        ASSERT_EQ(rsp.last_msg().count(s), 1u);
        EXPECT_EQ(rsp.last_msg().at(s).message_id(), s + "-m2") << "newest of the session";
    }
    // The reference topology issues one GetRecentMsg per session, each of which
    // then makes its own upstream batch calls carrying a single element.
    EXPECT_EQ(g_infra->fake_user->calls() - before, 1);

    for (const auto &s : sessions) g_infra->messages->removeSession(s);
}

TEST_F(MessageTest, SessionsTheCallerDoesNotBelongToAreOmitted) {
    const std::string foreign = uniqueSession("foreign");
    ASSERT_TRUE(g_infra->members->add(foreign, "u-someone-else"));
    ASSERT_EQ(feed(makeText(foreign, "u-someone-else", foreign + "-x", "private")),
              ConsumeResult::Ok);

    GetSessionsLastMsgReq req;
    GetSessionsLastMsgRsp rsp;
    req.set_request_id("rid-foreign");
    req.set_user_id(_uid);
    req.add_chat_session_id_list(foreign);
    g_infra->svc->GetSessionsLastMsg(nullptr, &req, &rsp, nullptr);

    EXPECT_TRUE(rsp.success());
    EXPECT_EQ(rsp.last_msg().size(), 0u) << "a session the caller cannot see must not appear";
    g_infra->messages->removeSession(foreign);
}

// ============================================================================
//  Response size -- quantifying why attachments are not inlined
// ============================================================================

TEST_F(MessageTest, ResponsesCarryIdsRatherThanAttachmentBytes) {
    for (int i = 0; i < 20; ++i) {
        auto env = makeText(_ssid, _uid, _ssid + "-i" + std::to_string(i), "x",
                            kTsBase + 700 + i);
        env.mutable_message()->mutable_content()->mutable_image()
            ->set_file_id("file-" + std::to_string(i));
        ASSERT_EQ(feed(env), ConsumeResult::Ok);
    }
    auto rsp = recent(_ssid, _uid, 20);
    ASSERT_EQ(rsp.msg_list_size(), 20);
    const std::size_t actual = rsp.ByteSizeLong();

    // What the same page would weigh with 2 MB images inlined, as the reference
    // contract does. Not a strict assertion so much as a recorded number: the
    // gap is the entire argument for uploading attachments out of band.
    const std::size_t inlined = actual + 20ull * 2 * 1024 * 1024;
    EXPECT_LT(actual, 64ull * 1024)
        << "id-only page: " << actual << " bytes; inlined equivalent would be ~"
        << inlined / (1024 * 1024) << " MB, past brpc's 64 MB body limit";
    std::cout << "[ SIZE     ] 20 image messages: " << actual << " bytes with ids, ~"
              << inlined / (1024 * 1024) << " MB if bytes were inlined ("
              << (inlined / actual) << "x)\n";
}

// ============================================================================
//  Concurrency
// ============================================================================

TEST_F(MessageTest, ConcurrentWritesAllLandExactlyOnce) {
    constexpr int kThreads = 4, kPer = 25;
    std::vector<std::thread> ts;
    std::atomic<int> ok{0};
    for (int t = 0; t < kThreads; ++t) {
        ts.emplace_back([&, t]() {
            for (int i = 0; i < kPer; ++i) {
                auto env = makeText(_ssid, _uid,
                                    _ssid + "-w" + std::to_string(t) + "-" + std::to_string(i),
                                    "b", kTsBase + 800 + i);
                if (feed(env) == ConsumeResult::Ok) ++ok;
            }
        });
    }
    for (auto &th : ts) th.join();
    EXPECT_EQ(ok.load(), kThreads * kPer);

    auto rsp = recent(_ssid, _uid, kMaxPageSize);
    EXPECT_EQ(rsp.msg_list_size(), kThreads * kPer);
}

TEST_F(MessageTest, ConcurrentReadsDoNotCrashOrCorrupt) {
    for (int i = 0; i < 10; ++i)
        ASSERT_EQ(feed(makeText(_ssid, _uid, _ssid + "-r" + std::to_string(i),
                                "b", kTsBase + 900 + i)), ConsumeResult::Ok);
    std::vector<std::thread> ts;
    std::atomic<int> good{0};
    for (int t = 0; t < 8; ++t)
        ts.emplace_back([&]() {
            for (int i = 0; i < 10; ++i)
                if (recent(_ssid, _uid, 10).msg_list_size() == 10) ++good;
        });
    for (auto &th : ts) th.join();
    EXPECT_EQ(good.load(), 80);
}

// ============================================================================
//  Real queue round trip
// ============================================================================

// Everything above drives onMessage() directly, which isolates the logic. This
// one goes through RabbitMQ so the acknowledgement wiring itself is covered:
// that a poison message is dead-lettered rather than requeued, and that the
// messages behind it still arrive.
TEST_F(MessageTest, QueueRoundTripDeadLettersPoisonAndKeepsGoing) {
    const std::string sfx = std::to_string(::time(nullptr)) + "-" + _uid.substr(0, 8);
    const std::string ex = "t_ex_" + sfx, q = "t_q_" + sfx;
    const std::string dlx = "t_dlx_" + sfx, dlq = "t_dlq_" + sfx;

    MQClient mq(FLAGS_mq_user, FLAGS_mq_pswd, FLAGS_mq_host);
    mq.declareComponents(ex, q, "t", dlx, dlq);
    mq.setPrefetch(8);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    std::atomic<int> handled{0}, rejected{0};
    mq.consume(q, [&](const char *b, std::size_t n) {
        const ConsumeResult r = g_infra->svc->onMessage(b, n);
        if (r == ConsumeResult::Ok) ++handled; else ++rejected;
        return r;
    });

    ASSERT_TRUE(mq.publish(ex, "not a protobuf at all", "t"));
    ASSERT_TRUE(mq.publish(ex, makeText(_ssid, _uid, _ssid + "-q1", "first").SerializeAsString(), "t"));
    ASSERT_TRUE(mq.publish(ex, makeText(_ssid, _uid, _ssid + "-q2", "second", kTsBase + 1000).SerializeAsString(), "t"));
    std::this_thread::sleep_for(std::chrono::seconds(2));
    mq.stop();

    EXPECT_EQ(rejected.load(), 1);
    EXPECT_EQ(handled.load(), 2) << "the messages behind a poison one must still be stored";
    EXPECT_EQ(recent(_ssid, _uid).msg_list_size(), 2);
}

// ============================================================================
//  Entry point
// ============================================================================

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    google::ParseCommandLineFlags(&argc, &argv, true);
    init_logger(false, "", 0);

    // libcurl 7.81's curl_global_init is not thread safe (it became so only in
    // 7.84). elasticlient reaches Elasticsearch through cpr, which wraps curl,
    // so relying on the implicit init inside curl_easy_init would race on the
    // first concurrent requests. One explicit call up front removes that.
    curl_global_init(CURL_GLOBAL_ALL);

    Infra infra;
    infra.db = ODBFactory::create(FLAGS_mysql_user, FLAGS_mysql_pswd, FLAGS_mysql_host,
                                  FLAGS_mysql_db, FLAGS_mysql_port, FLAGS_mysql_pool_count);
    infra.es = ESClientFactory::create({FLAGS_es_host});
    infra.messages = std::make_shared<MessageTable>(infra.db);
    infra.members  = std::make_shared<ChatSessionMemberTable>(infra.db);
    infra.backlog  = std::make_shared<IndexBacklogTable>(infra.db);

    // The same mapping the server creates -- shared rather than restated, so
    // the tests cannot end up querying a differently shaped index than
    // production does.
    if (ensureMessageIndex(infra.es, FLAGS_es_index) == false) {
        LOG_FATAL("failed to prepare the test index");
        return 1;
    }

    // The user service stub, as a real brpc server on loopback so calls travel
    // through an actual channel.
    auto *fake = new FakeUserService();
    infra.fake_user = fake;
    infra.fake_server = std::make_unique<brpc::Server>();
    if (infra.fake_server->AddService(fake, brpc::SERVER_OWNS_SERVICE) != 0) {
        LOG_FATAL("failed to register the user service stub");
        return 1;
    }
    brpc::ServerOptions opts;
    opts.idle_timeout_sec = -1;
    if (infra.fake_server->Start(FLAGS_fake_user_port, &opts) != 0) {
        LOG_FATAL("failed to start the user service stub on port {}", FLAGS_fake_user_port);
        return 1;
    }

    // Discovery is what batch three adds; here the instance is handed to the
    // manager directly, which keeps this layer's failures unambiguous.
    infra.channels = std::make_shared<ServiceManager>();
    infra.channels->declared(kUserService);
    infra.channels->onServiceOnline(std::string(kUserService) + "/instance-1",
                                    "127.0.0.1:" + std::to_string(FLAGS_fake_user_port));

    infra.svc = std::make_unique<MessageServiceImpl>(
        infra.messages, infra.members, infra.backlog, infra.es, FLAGS_es_index,
        infra.channels, kUserService);

    g_infra = &infra;
    const int rc = RUN_ALL_TESTS();

    infra.fake_server->Stop(0);
    infra.fake_server->Join();
    curl_global_cleanup();
    return rc;
}
