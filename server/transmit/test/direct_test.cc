// Integration tests against real MySQL and RabbitMQ, but WITHOUT etcd: the
// business path is validated before service discovery is layered on top, so a
// failure here is unambiguously a bug in this service rather than in how it was
// found.
//
// ★ What makes this suite different from the storage service's: the subject is
// a PRODUCER. Nothing it does is observable from a database afterwards -- its
// entire output is a message handed to a broker. So the test stands up its own
// CONSUMER on a per-run queue and reads back the bytes. Asserting on the RPC
// response alone would leave the actual product of the service untested, and
// "it returned success" is exactly the claim that was wrong in the reference
// implementation.
//
// Test isolation: every case mints its own chat_session_id and its own AMQP
// entities. Nothing is shared, so any case can be run alone with --gtest_filter.
#include <gtest/gtest.h>
#include <gflags/gflags.h>
#include <brpc/server.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "logger.hpp"
#include "mq.hpp"
#include "mysql.hpp"
#include "session_member_table.hpp"
#include "transmit_service.hpp"
#include "utils.hpp"

DEFINE_string(mysql_host, "127.0.0.1", "MySQL host");
DEFINE_int32(mysql_port, 3306, "MySQL port");
DEFINE_string(mysql_user, "chat_im", "MySQL user");
DEFINE_string(mysql_pswd, "", "MySQL password (pass via --flagfile)");
DEFINE_string(mysql_db, "chat_im", "MySQL database");
DEFINE_int32(mysql_pool_count, 4, "MySQL connection pool size");
DEFINE_string(mq_host, "127.0.0.1:5672", "RabbitMQ host");
DEFINE_string(mq_user, "guest", "RabbitMQ user");
DEFINE_string(mq_pswd, "guest", "RabbitMQ password");

using namespace chat_im;

namespace {

std::shared_ptr<odb::core::database> g_db;
ChatSessionMemberTable::ptr          g_members;

// A queue nobody consumes, for the cases that only care about the RPC response.
// Cases that need to inspect what was published stand up their own Collector.
MQClient::ptr g_mq;
std::string   g_exchange, g_binding;

std::string uniqueName(const char *tag) {
    static std::atomic<int> n{0};
    return std::string("t-") + std::string(tag).substr(0, 12) + "-" +
           std::to_string(::time(nullptr)) + "-" + std::to_string(n.fetch_add(1));
}

// Stands up a private exchange/queue pair and collects whatever the service
// publishes to it. This is the only way to see the service's actual output.
class Collector {
public:
    explicit Collector(const char *tag) {
        const std::string sfx = uniqueName(tag);
        _exchange = "tx_ex_" + sfx;
        _queue    = "tx_q_" + sfx;
        _key      = "k";
        _mq = std::make_shared<MQClient>(FLAGS_mq_user, FLAGS_mq_pswd, FLAGS_mq_host);
        _mq->declareComponents(_exchange, _queue, _key,
                               "tx_dlx_" + sfx, "tx_dlq_" + sfx);
        _mq->consume(_queue, [this](const char *body, std::size_t n) {
            MessageEnvelope env;
            if (env.ParseFromArray(body, static_cast<int>(n))) {
                std::lock_guard<std::mutex> lock(_mutex);
                _received.push_back(env);
            }
            return ConsumeResult::Ok;
        });
        // The declarations and the consume are asynchronous on the AMQP event
        // loop; publishing before they land would route into nothing.
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }

    ~Collector() { _mq->stop(); }

    TransmitServiceImpl makeService() const {
        return TransmitServiceImpl(g_members, _mq, _exchange, _key);
    }

    // Waits up to `ms` for at least `n` envelopes rather than sleeping a fixed
    // amount: a fixed sleep is either slow or flaky, usually both.
    std::vector<MessageEnvelope> await(std::size_t n, int ms = 2000) {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < deadline) {
            {
                std::lock_guard<std::mutex> lock(_mutex);
                if (_received.size() >= n) return _received;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        std::lock_guard<std::mutex> lock(_mutex);
        return _received;
    }

    std::size_t count() {
        std::lock_guard<std::mutex> lock(_mutex);
        return _received.size();
    }

private:
    std::string _exchange, _queue, _key;
    MQClient::ptr _mq;
    std::mutex _mutex;
    std::vector<MessageEnvelope> _received;
};

NewMessageReq textReq(const std::string &ssid, const std::string &uid,
                      const std::string &cmid, const std::string &body) {
    NewMessageReq req;
    req.set_request_id("rid-" + cmid);
    req.set_user_id(uid);
    req.set_chat_session_id(ssid);
    req.set_client_msg_id(cmid);
    req.mutable_content()->mutable_text()->set_content(body);
    return req;
}

GetTransmitTargetRsp call(TransmitServiceImpl &svc, const NewMessageReq &req) {
    GetTransmitTargetRsp rsp;
    svc.GetTransmitTarget(nullptr, &req, &rsp, nullptr);
    return rsp;
}

class TransmitTest : public testing::Test {
protected:
    void SetUp() override {
        _ssid = uniqueName(testing::UnitTest::GetInstance()->current_test_info()->name());
        _uid  = "u-" + _ssid;
        ASSERT_TRUE(g_members->add(_ssid, _uid));
    }
    std::string _ssid, _uid;
};

}  // namespace

// ============================================================================
//  Happy path -- and what actually reaches the queue
// ============================================================================

TEST_F(TransmitTest, PublishesAWellFormedEnvelopeAndReturnsEveryMember) {
    const std::string peer = "u-peer-" + _ssid;
    ASSERT_TRUE(g_members->add(_ssid, peer));

    Collector col("publish");
    auto svc = col.makeService();
    const long long before = nowMs();
    auto rsp = call(svc, textReq(_ssid, _uid, "c-1", "let us have noodles"));
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();

    // The response side.
    EXPECT_EQ(rsp.message().chat_session_id(), _ssid);
    EXPECT_EQ(rsp.message().sender().user_id(), _uid);
    EXPECT_EQ(rsp.message().content().text().content(), "let us have noodles");
    EXPECT_FALSE(rsp.message().message_id().empty());
    // Milliseconds, not seconds. A value in seconds would be ~1000x smaller and
    // still "work" everywhere -- it would just sort wrongly against everything
    // else, forever.
    EXPECT_GE(rsp.message().timestamp(), before);
    EXPECT_LE(rsp.message().timestamp(), nowMs());

    // ★ The sender is included in the target list on purpose: the same user may
    // be online on other devices, which do need the message. Only the gateway
    // knows which connection the request arrived on, so only the gateway can
    // exclude it.
    ASSERT_EQ(rsp.target_id_list_size(), 2);
    std::vector<std::string> targets(rsp.target_id_list().begin(),
                                     rsp.target_id_list().end());
    std::sort(targets.begin(), targets.end());
    std::vector<std::string> want = {_uid, peer};
    std::sort(want.begin(), want.end());
    EXPECT_EQ(targets, want);

    // The queue side: the actual product of the service.
    auto got = col.await(1);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].message().message_id(), rsp.message().message_id());
    EXPECT_EQ(got[0].message().content().text().content(), "let us have noodles");
    // ★ The envelope carries request_id, which MessageInfo does not. Without it
    // the correlation id is lost the instant the message enters the queue, and
    // the asynchronous leg can only be traced by message_id -- with nothing
    // recording that the two belong to the same send.
    EXPECT_EQ(got[0].request_id(), "rid-c-1");
}

TEST_F(TransmitTest, AttachmentMessagesTravelAsAnIdWithNoBytes) {
    Collector col("attach");
    auto svc = col.makeService();
    NewMessageReq req = textReq(_ssid, _uid, "c-img", "");
    req.mutable_content()->mutable_image()->set_file_id("f-abcdef");
    auto rsp = call(svc, req);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();

    auto got = col.await(1);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].message().content().image().file_id(), "f-abcdef");
    // The whole envelope stays tiny because the payload never enters it: the
    // client uploaded to the file service and sent a reference.
    EXPECT_LT(got[0].ByteSizeLong(), 512u);
}

// ============================================================================
//  Idempotency -- the point of the derived id
// ============================================================================

TEST_F(TransmitTest, ResendingWithTheSameClientKeyYieldsTheSameMessageId) {
    // ★ The property that makes the storage service's UNIQUE constraint fire.
    // Both sends are published -- this service does not deduplicate, and should
    // not: it has no memory. It only has to make the repeat RECOGNISABLE, which
    // it does by deriving the id instead of minting one. A random id here would
    // make the downstream unique key unreachable, so it would never once catch a
    // duplicate.
    Collector col("resend");
    auto svc = col.makeService();
    auto first  = call(svc, textReq(_ssid, _uid, "c-same", "sent once"));
    auto second = call(svc, textReq(_ssid, _uid, "c-same", "sent once"));
    ASSERT_TRUE(first.success());
    ASSERT_TRUE(second.success());
    EXPECT_EQ(first.message().message_id(), second.message().message_id());

    auto got = col.await(2);
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].message().message_id(), got[1].message().message_id())
        << "the consumer must see the same id twice, or its unique key is useless";
}

TEST_F(TransmitTest, DifferentClientKeysAreDifferentMessages) {
    // Deduplication is of the SEND, not of the content: saying the same thing
    // twice on purpose is normal.
    Collector col("distinct");
    auto svc = col.makeService();
    auto a = call(svc, textReq(_ssid, _uid, "c-a", "ok"));
    auto b = call(svc, textReq(_ssid, _uid, "c-b", "ok"));
    ASSERT_TRUE(a.success());
    ASSERT_TRUE(b.success());
    EXPECT_NE(a.message().message_id(), b.message().message_id());
}

TEST_F(TransmitTest, AMissingClientKeyStillWorksButWithoutProtection) {
    // Backward compatibility with callers that predate the field. Two sends must
    // not collide into one id (that would make them a single message), and they
    // must not be deduplicated either -- they simply have no protection, which
    // the service logs.
    Collector col("nokey");
    auto svc = col.makeService();
    auto a = call(svc, textReq(_ssid, _uid, "", "no key"));
    auto b = call(svc, textReq(_ssid, _uid, "", "no key"));
    ASSERT_TRUE(a.success());
    ASSERT_TRUE(b.success());
    EXPECT_NE(a.message().message_id(), b.message().message_id());
}

// ============================================================================
//  Authorization -- the half the reference implementation left out
// ============================================================================

TEST_F(TransmitTest, ANonMemberCannotPostAndNothingIsPublished) {
    // ★ The reference implementation runs exactly the query that would answer
    // this and uses only the delivery half of the answer, so any logged-in user
    // who learns a chat_session_id can post into a group they do not belong to --
    // persisted, and pushed to every real member.
    Collector col("nonmember");
    auto svc = col.makeService();
    auto rsp = call(svc, textReq(_ssid, "u-outsider", "c-x", "let me in"));
    EXPECT_FALSE(rsp.success());

    // The refusal must not leak whether the session exists: a caller that can
    // tell "no such session" from "not your session" can enumerate session ids.
    EXPECT_EQ(rsp.errmsg().find(_ssid), std::string::npos)
        << "the error must not echo the session id";

    // Nothing may have been queued. A denial that still persists the message
    // would be worse than no check at all.
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    EXPECT_EQ(col.count(), 0u);
}

TEST_F(TransmitTest, RequestsWithoutAnAuthenticatedUserAreRejected) {
    Collector col("noauth");
    auto svc = col.makeService();
    NewMessageReq req = textReq(_ssid, "", "c-x", "hello");
    auto rsp = call(svc, req);
    EXPECT_FALSE(rsp.success());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(col.count(), 0u);
}

TEST_F(TransmitTest, AnUnreachableDatabaseIsReportedAsUnavailableNotAsDenial) {
    // ★ The distinction that the reference implementation loses. Its member
    // lookup catches the exception and returns an empty vector, indistinguishable
    // from an empty session, and nothing downstream checks -- so a database blip
    // produces success=true with an empty delivery list. The sender is told the
    // message went out, it is persisted, and no recipient is notified. Success
    // rate stays at 100%.
    //
    // Here the two stay apart all the way to the client, because the correct
    // client behaviour is opposite: a denial must not be retried, this must.
    auto broken_db = ODBFactory::create(FLAGS_mysql_user, FLAGS_mysql_pswd,
                                        FLAGS_mysql_host, FLAGS_mysql_db,
                                        FLAGS_mysql_port + 7777, 1);
    auto broken_members = std::make_shared<ChatSessionMemberTable>(broken_db);

    Collector col("dbdown");
    TransmitServiceImpl svc(broken_members, g_mq, g_exchange, g_binding);
    auto rsp = call(svc, textReq(_ssid, _uid, "c-x", "hello"));
    EXPECT_FALSE(rsp.success());
    EXPECT_NE(rsp.errmsg().find("temporarily unavailable"), std::string::npos)
        << "must read as retryable, not as a permission denial; got: " << rsp.errmsg();
}

// ============================================================================
//  Input limits -- moving a silent loss onto the synchronous path
// ============================================================================

TEST_F(TransmitTest, AnOversizedTextBodyIsRefusedBeforeItCanBeLost) {
    // Without this check the body reaches MySQL on the consumer side, the insert
    // fails with 1406, that classifies as permanent, and the message is
    // dead-lettered -- after the sender was told it was sent. Refusing here is
    // the same failure moved to where somebody can see it.
    Collector col("toobig");
    auto svc = col.makeService();
    auto rsp = call(svc, textReq(_ssid, _uid, "c-big",
                                 std::string(kMaxTextBytes + 1, 'x')));
    EXPECT_FALSE(rsp.success());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(col.count(), 0u) << "a refused message must not reach the queue";
}

TEST_F(TransmitTest, AnEmptyMessageIsRefused) {
    Collector col("empty");
    auto svc = col.makeService();
    NewMessageReq req = textReq(_ssid, _uid, "c-e", "");
    req.mutable_content()->clear_body();
    auto rsp = call(svc, req);
    EXPECT_FALSE(rsp.success());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(col.count(), 0u);
}

// ============================================================================
//  Concurrency
// ============================================================================

TEST_F(TransmitTest, ConcurrentSendsAllArriveWithDistinctIds) {
    // ★ This case found a real bug, and it is the guard against it coming back.
    //
    // brpc dispatches RPCs across several worker threads, so the handler --
    // and therefore publish() -- is called concurrently. AMQP-CPP is
    // single-threaded by design: publishing writes frames into one shared output
    // buffer while the event-loop thread parses incoming frames on the same
    // connection. Calling the channel straight from the handler produced an
    // interleaved, malformed AMQP stream; the broker closed the channel, its
    // state left state_ready, and from then on EVERY publish returned false.
    //
    // Note the shape of the failure: not a crash, not a corrupt message -- a
    // service that quietly stops producing after the first burst of concurrency.
    // The fix hands publishing to the loop thread; if anyone ever puts the
    // channel call back in the handler, this assertion goes from 60 to about 4.
    constexpr int kThreads = 4, kPer = 15;
    Collector col("concurrent");
    auto svc = col.makeService();

    std::vector<std::thread> ts;
    std::atomic<int> ok{0};
    for (int t = 0; t < kThreads; ++t) {
        ts.emplace_back([&, t]() {
            for (int i = 0; i < kPer; ++i) {
                auto rsp = call(svc, textReq(_ssid, _uid,
                                             "c-" + std::to_string(t) + "-" + std::to_string(i),
                                             "body"));
                if (rsp.success()) ++ok;
            }
        });
    }
    for (auto &th : ts) th.join();
    ASSERT_EQ(ok.load(), kThreads * kPer);

    auto got = col.await(kThreads * kPer, 5000);
    ASSERT_EQ(got.size(), static_cast<std::size_t>(kThreads * kPer));
    std::set<std::string> ids;
    for (const auto &e : got) ids.insert(e.message().message_id());
    EXPECT_EQ(ids.size(), static_cast<std::size_t>(kThreads * kPer))
        << "distinct client keys must never collide";
}

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    google::ParseCommandLineFlags(&argc, &argv, true);
    init_logger(false, "", 0);

    g_db = ODBFactory::create(FLAGS_mysql_user, FLAGS_mysql_pswd, FLAGS_mysql_host,
                              FLAGS_mysql_db, FLAGS_mysql_port, FLAGS_mysql_pool_count);
    g_members = std::make_shared<ChatSessionMemberTable>(g_db);
    if (g_members->probe() == false) {
        LOG_FATAL("chat_session_member is not reachable");
        return 1;
    }

    // A shared publish target for the cases that never inspect what was sent.
    const std::string sfx = uniqueName("shared");
    g_exchange = "tx_ex_" + sfx;
    g_binding  = "k";
    g_mq = std::make_shared<MQClient>(FLAGS_mq_user, FLAGS_mq_pswd, FLAGS_mq_host);
    g_mq->declareComponents(g_exchange, "tx_q_" + sfx, g_binding,
                            "tx_dlx_" + sfx, "tx_dlq_" + sfx);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    const int rc = RUN_ALL_TESTS();
    g_mq->stop();
    return rc;
}
