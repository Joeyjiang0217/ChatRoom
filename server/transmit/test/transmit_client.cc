// End-to-end tests for the transmit service, through etcd service discovery.
//
// ★ This suite tests the SEAM, which is the part neither service's own tests
// can reach. The transmit service's direct tests prove it publishes the right
// bytes to a queue it was told about; the storage service's tests prove it
// stores whatever arrives on a queue it declared itself. Neither proves the two
// agree -- and they have to agree on the exchange name, the routing key, the
// durability flags, the dead-letter arguments and the envelope schema, all of
// which are fixed at declaration time and fail with PRECONDITION_FAILED (or,
// worse, route into nothing) when they do not.
//
// So the flow under test is the real one:
//     transmit RPC -> RabbitMQ -> storage service -> readable via GetRecentMsg
//
// ⚠️ There is not one IP address in this file. Both services are located
// through etcd, which is itself part of what is being tested.
//
// Prerequisites (see transmit/README section of server/README.md):
//     etcd, MySQL, RabbitMQ, Elasticsearch running
//     ./message_server  --flagfile=../message/message.conf
//     ./transmit_server --flagfile=../transmit/transmit.conf
#include <gtest/gtest.h>
#include <gflags/gflags.h>

#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "base.pb.h"
#include "channel.hpp"
#include "etcd.hpp"
#include "logger.hpp"
#include "message.pb.h"
#include "mysql.hpp"
#include "session_member_table.hpp"
#include "transmit.pb.h"
#include "utils.hpp"

DEFINE_string(registry_host, "http://127.0.0.1:2379", "service registry address");
DEFINE_string(base_service, "/service", "root directory for service registration");
DEFINE_string(transmit_service, "/service/transmit_service", "transmit service name");
DEFINE_string(message_service, "/service/message_service", "storage service name");

DEFINE_string(mysql_host, "127.0.0.1", "MySQL host");
DEFINE_int32(mysql_port, 3306, "MySQL port");
DEFINE_string(mysql_user, "chat_im", "MySQL user");
DEFINE_string(mysql_pswd, "", "MySQL password (pass via --flagfile)");
DEFINE_string(mysql_db, "chat_im", "MySQL database");

// A second, disposable transmit instance, used only by the shutdown test.
DEFINE_string(transmit_bin, "./transmit_server", "path to the transmit server binary");
DEFINE_string(transmit_conf, "../transmit/transmit.conf", "flagfile for the spare instance");
DEFINE_int32(spare_port, 20104, "port for the spare transmit instance");
DEFINE_string(spare_instance, "/transmit_service/instance-spare", "etcd key for the spare");

using namespace chat_im;

namespace {

struct Harness {
    ServiceManager::ptr channels;
    Discovery::ptr      discovery;
    std::shared_ptr<odb::core::database> db;
    ChatSessionMemberTable::ptr members;
};
Harness *g_h = nullptr;

// Records when the spare instance's key appears and disappears, so the shutdown
// test can measure withdrawal latency rather than guess at it.
std::atomic<long long> g_spare_online_ms{0};
std::atomic<long long> g_spare_offline_ms{0};

template <typename F>
bool waitUntil(F f, int timeout_ms, int step_ms = 100) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (f()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));
    }
    return f();
}

std::string uniqueSession(const char *tag) {
    static std::atomic<int> n{0};
    return std::string("e-") + std::string(tag).substr(0, 12) + "-" +
           std::to_string(::time(nullptr)) + "-" + std::to_string(n.fetch_add(1));
}

// Every call resolves the service again, as production code does: a channel
// cached at startup keeps pointing at an instance that may have gone away.
bool send(const std::string &ssid, const std::string &uid, const std::string &cmid,
          const std::string &body, GetTransmitTargetRsp *rsp) {
    auto channel = g_h->channels->choose(FLAGS_transmit_service);
    if (!channel) return false;
    MsgTransmitService_Stub stub(channel.get());
    NewMessageReq req;
    req.set_request_id("e2e-" + cmid);
    req.set_user_id(uid);
    req.set_chat_session_id(ssid);
    req.set_client_msg_id(cmid);
    req.mutable_content()->mutable_text()->set_content(body);
    brpc::Controller cntl;
    // ★ The service has a side effect, so the framework must not retry it. The
    // derived message id makes a retry HARMLESS; this makes it not happen at
    // all. Both, because they cover different sources of duplication: brpc's
    // default max_retry=3 fires on ECONNRESET and friends, while a user pressing
    // send again is not something any channel setting can prevent.
    cntl.set_max_retry(0);
    stub.GetTransmitTarget(&cntl, &req, rsp, nullptr);
    return cntl.Failed() == false;
}

bool recent(const std::string &ssid, const std::string &uid, GetRecentMsgRsp *rsp) {
    auto channel = g_h->channels->choose(FLAGS_message_service);
    if (!channel) return false;
    MsgStorageService_Stub stub(channel.get());
    GetRecentMsgReq req;
    req.set_request_id("e2e-recent");
    req.set_user_id(uid);
    req.set_chat_session_id(ssid);
    req.set_count(20);
    brpc::Controller cntl;
    stub.GetRecentMsg(&cntl, &req, rsp, nullptr);
    return cntl.Failed() == false;
}

// Waits for the asynchronous leg to catch up. Storage happens off a queue, so a
// message is not readable the instant the RPC returns -- that gap IS the design,
// and a test that assumed otherwise would be asserting the wrong contract.
int storedCount(const std::string &ssid, const std::string &uid) {
    GetRecentMsgRsp rsp;
    if (recent(ssid, uid, &rsp) == false || rsp.success() == false) return -1;
    return rsp.msg_list_size();
}

class E2ETest : public testing::Test {
protected:
    void SetUp() override {
        _ssid = uniqueSession(testing::UnitTest::GetInstance()->current_test_info()->name());
        _uid  = "u-" + _ssid;
        ASSERT_TRUE(g_h->members->add(_ssid, _uid));
    }
    std::string _ssid, _uid;
};

}  // namespace

// ============================================================================
//  Discovery
// ============================================================================

TEST(Discovery, BothServicesAreReachedThroughEtcdAloneWithNoAddressConfigured) {
    EXPECT_TRUE(waitUntil([]() { return g_h->channels->choose(FLAGS_transmit_service) != nullptr; }, 5000))
        << "transmit service not discovered -- is transmit_server running?";
    EXPECT_TRUE(waitUntil([]() { return g_h->channels->choose(FLAGS_message_service) != nullptr; }, 5000))
        << "storage service not discovered -- is message_server running?";
}

// ============================================================================
//  The full pipeline
// ============================================================================

TEST_F(E2ETest, ASentMessageTravelsThroughTheQueueAndBecomesReadable) {
    GetTransmitTargetRsp rsp;
    ASSERT_TRUE(send(_ssid, _uid, "c-1", "let us have noodles", &rsp));
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    const std::string mid = rsp.message().message_id();

    // The gap between "sent" and "stored" is the asynchronous leg. Polling for
    // it, rather than sleeping, is also what makes this test a check that the
    // two services' queue topologies actually match: a mismatch shows up here
    // as a message that never arrives.
    ASSERT_TRUE(waitUntil([&]() { return storedCount(_ssid, _uid) == 1; }, 8000))
        << "the message never reached the storage service";

    GetRecentMsgRsp stored;
    ASSERT_TRUE(recent(_ssid, _uid, &stored));
    ASSERT_EQ(stored.msg_list_size(), 1);
    EXPECT_EQ(stored.msg_list(0).message_id(), mid)
        << "the id assigned on the synchronous leg must be the one persisted";
    EXPECT_EQ(stored.msg_list(0).content().text().content(), "let us have noodles");
    EXPECT_EQ(stored.msg_list(0).sender().user_id(), _uid);
}

TEST_F(E2ETest, ResendingWithTheSameClientKeyStoresExactlyOneMessage) {
    // ★★ The payoff of the derived message id, end to end and across two
    // processes.
    //
    // Both sends are accepted, both are published, and the storage service
    // stores ONE row -- because both carry the same derived id, so the second
    // insert hits the UNIQUE constraint on message_id, is classified as
    // Duplicate, and is folded into success.
    //
    // With a random id minted inside the handler (which is what the reference
    // implementation does, and what a resend would produce) this test would find
    // two messages: the unique key would never be consulted, and the idempotency
    // machinery already present in the storage service would never once fire.
    GetTransmitTargetRsp first, second;
    ASSERT_TRUE(send(_ssid, _uid, "c-dup", "sent twice", &first));
    ASSERT_TRUE(first.success()) << first.errmsg();
    ASSERT_TRUE(send(_ssid, _uid, "c-dup", "sent twice", &second));
    ASSERT_TRUE(second.success()) << second.errmsg();
    ASSERT_EQ(first.message().message_id(), second.message().message_id());

    ASSERT_TRUE(waitUntil([&]() { return storedCount(_ssid, _uid) >= 1; }, 8000));
    // Give the second delivery time to be processed and discarded, so that
    // "exactly one" is a real assertion and not a race the test happened to win.
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    EXPECT_EQ(storedCount(_ssid, _uid), 1) << "a resend must not become a second message";
}

TEST_F(E2ETest, TwoDistinctSendsBecomeTwoMessages) {
    // The complement: deduplication is of the SEND, not of the content.
    GetTransmitTargetRsp a, b;
    ASSERT_TRUE(send(_ssid, _uid, "c-a", "same words", &a));
    ASSERT_TRUE(send(_ssid, _uid, "c-b", "same words", &b));
    ASSERT_TRUE(a.success());
    ASSERT_TRUE(b.success());
    EXPECT_TRUE(waitUntil([&]() { return storedCount(_ssid, _uid) == 2; }, 8000));
}

TEST_F(E2ETest, AnAttachmentReferenceSurvivesTheWholePipeline) {
    auto channel = g_h->channels->choose(FLAGS_transmit_service);
    ASSERT_TRUE(channel != nullptr);
    MsgTransmitService_Stub stub(channel.get());
    NewMessageReq req;
    req.set_request_id("e2e-img");
    req.set_user_id(_uid);
    req.set_chat_session_id(_ssid);
    req.set_client_msg_id("c-img");
    req.mutable_content()->mutable_image()->set_file_id("f-e2e-image");
    GetTransmitTargetRsp rsp;
    brpc::Controller cntl;
    cntl.set_max_retry(0);
    stub.GetTransmitTarget(&cntl, &req, &rsp, nullptr);
    ASSERT_FALSE(cntl.Failed());
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();

    ASSERT_TRUE(waitUntil([&]() { return storedCount(_ssid, _uid) == 1; }, 8000));
    GetRecentMsgRsp stored;
    ASSERT_TRUE(recent(_ssid, _uid, &stored));
    ASSERT_EQ(stored.msg_list_size(), 1);
    EXPECT_EQ(stored.msg_list(0).content().image().file_id(), "f-e2e-image");
}

// ============================================================================
//  Refusals -- and that a refusal leaves nothing behind
// ============================================================================

TEST_F(E2ETest, ANonMemberIsDeniedByTheServerAndStoresNothing) {
    GetTransmitTargetRsp rsp;
    ASSERT_TRUE(send(_ssid, "u-outsider", "c-x", "let me in", &rsp));
    EXPECT_FALSE(rsp.success());
    EXPECT_EQ(rsp.errmsg().find(_ssid), std::string::npos)
        << "the refusal must not echo the session id back";

    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    EXPECT_EQ(storedCount(_ssid, _uid), 0) << "a denied send must not be persisted";
}

TEST_F(E2ETest, AnOversizedBodyIsRefusedOnTheSynchronousLeg) {
    // Where the sender can see it. Without the producer-side limit the message
    // would be accepted, reported as sent, and then dead-lettered by the storage
    // service when MySQL rejects it -- a failure nobody is told about.
    GetTransmitTargetRsp rsp;
    ASSERT_TRUE(send(_ssid, _uid, "c-big", std::string(9 * 1024, 'x'), &rsp));
    EXPECT_FALSE(rsp.success());
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    EXPECT_EQ(storedCount(_ssid, _uid), 0);
}

// ============================================================================
//  Shutdown
// ============================================================================

TEST(Shutdown, AGracefulStopWithdrawsFromEtcdWithoutWaitingForTheLease) {
    // A spare instance, so the shutdown path can be exercised without taking
    // down the one the other tests use.
    //
    // ★ The transmit service tears down in the OPPOSITE order to the storage
    // service: RPC first, queue client last, because every in-flight request
    // still has a publish ahead of it. This test does not observe that ordering
    // directly -- it observes that a planned stop removes the etcd key promptly
    // rather than leaving callers to route at a dying instance until the lease
    // expires.
    g_spare_online_ms.store(0);
    g_spare_offline_ms.store(0);

    const std::string flagfile = "--flagfile=" + FLAGS_transmit_conf;
    const std::string port     = "--listen_port=" + std::to_string(FLAGS_spare_port);
    const std::string access   = "--access_host=127.0.0.1:" + std::to_string(FLAGS_spare_port);
    const std::string instance = "--instance_name=" + FLAGS_spare_instance;

    const pid_t pid = ::fork();
    if (pid == 0) {
        // Die with the parent. Without this an interrupted run -- Ctrl-C, a
        // timeout, a failed assertion -- orphans the child, which keeps holding
        // its port, and the NEXT run fails to bind with an error that points
        // nowhere near the real cause.
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        std::vector<const char *> argv = {FLAGS_transmit_bin.c_str(), flagfile.c_str(),
                                          port.c_str(), access.c_str(),
                                          instance.c_str(), nullptr};
        ::execv(FLAGS_transmit_bin.c_str(), const_cast<char *const *>(argv.data()));
        ::_exit(127);
    }
    ASSERT_GT(pid, 0);

    ASSERT_TRUE(waitUntil([]() { return g_spare_online_ms.load() != 0; }, 10000))
        << "the spare instance never registered";

    // SIGTERM, not SIGKILL: this is a PLANNED stop, the kind docker stop and
    // kubectl delete send. brpc only handles it because main() turns on
    // graceful_quit_on_sigterm, which defaults to FALSE -- without that line the
    // process is terminated outright and none of the shutdown sequence runs.
    const auto sent = nowMs();
    ::kill(pid, SIGTERM);

    const bool withdrawn = waitUntil([]() { return g_spare_offline_ms.load() != 0; }, 10000);
    int status = 0;
    ::waitpid(pid, &status, 0);  // reap, or it lingers as a zombie
    ASSERT_TRUE(withdrawn) << "the etcd key was never withdrawn";

    const long long elapsed = g_spare_offline_ms.load() - sent;
    LOG_INFO("etcd withdrawal took {} ms", elapsed);
    // The lease TTL is 3s. Anything near it means the key expired rather than
    // being deleted, which is the failure this test exists to catch -- and it is
    // exactly how the missing graceful_quit_on_sigterm was found: the assertion
    // passed while the process was in fact being killed outright.
    EXPECT_LT(elapsed, 1500) << "this looks like lease expiry, not an active withdrawal";
}

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    google::ParseCommandLineFlags(&argc, &argv, true);
    init_logger(false, "", 0);

    Harness h;
    h.channels = std::make_shared<ServiceManager>();
    h.channels->declared(FLAGS_transmit_service);
    h.channels->declared(FLAGS_message_service);

    auto online = [&h](const std::string &name, const std::string &host) {
        h.channels->onServiceOnline(name, host);
        if (name.find(FLAGS_spare_instance) != std::string::npos) {
            g_spare_online_ms.store(nowMs());
        }
    };
    auto offline = [&h](const std::string &name, const std::string &host) {
        h.channels->onServiceOffline(name, host);
        if (name.find(FLAGS_spare_instance) != std::string::npos) {
            g_spare_offline_ms.store(nowMs());
        }
    };
    h.discovery = std::make_shared<Discovery>(FLAGS_registry_host, FLAGS_base_service,
                                              online, offline);

    // Session membership is written directly: it belongs to the friend service,
    // which does not exist, so there is no RPC to create it with.
    h.db = ODBFactory::create(FLAGS_mysql_user, FLAGS_mysql_pswd, FLAGS_mysql_host,
                              FLAGS_mysql_db, FLAGS_mysql_port, 4);
    h.members = std::make_shared<ChatSessionMemberTable>(h.db);
    if (h.members->probe() == false) {
        LOG_FATAL("chat_session_member is not reachable");
        return 1;
    }

    g_h = &h;
    std::this_thread::sleep_for(std::chrono::milliseconds(500));  // let discovery settle
    return RUN_ALL_TESTS();
}
