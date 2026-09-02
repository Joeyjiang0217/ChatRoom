// End-to-end tests against a RUNNING message service, reached only through
// service discovery.
//
// What this layer adds over direct_test, which exercised the same service
// in-process:
//   - the service is a separate process, so everything crosses a real socket
//     and a real serialization boundary;
//   - this binary is given NO address for it. The only endpoint it knows is
//     etcd; the message service's host and port come out of the registry. That
//     is the property being tested -- a client with a hardcoded ip:port would
//     pass every functional test here and still be undeployable.
//   - the write path goes through the real broker: this binary publishes to
//     RabbitMQ exactly as the transmit service would, and never calls the
//     consumer directly.
//   - the user service stub is a CHILD PROCESS this test starts and kills, so
//     an upstream outage is a real one: a dead port, a lease that expires, a
//     discovery event that has to propagate.
//
// Prerequisites (see server/README.md):
//   etcd, MySQL, Elasticsearch and RabbitMQ running, and
//   ./message_server --flagfile=../message/message.conf [--flagfile=../message/test.conf]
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
#include "message.pb.h"

#include "breaker.hpp"
#include "channel.hpp"
#include "etcd.hpp"
#include "logger.hpp"
#include "message_table.hpp"
#include "mq.hpp"
#include "mysql.hpp"
#include "utils.hpp"

DEFINE_string(registry_host, "http://127.0.0.1:2379", "service registry address");
DEFINE_string(base_service, "/service", "root directory for service registration");
DEFINE_string(message_service, "/service/message_service", "service under test");
DEFINE_string(user_service, "/service/user_service", "the service under test's upstream");

// Used to seed session membership, which the friend service would own.
DEFINE_string(mysql_host, "127.0.0.1", "MySQL host");
DEFINE_int32(mysql_port, 3306, "MySQL port");
DEFINE_string(mysql_user, "chat_im", "MySQL user");
DEFINE_string(mysql_pswd, "", "MySQL password (pass via --flagfile)");
DEFINE_string(mysql_db, "chat_im", "MySQL database");

// Must match what the service under test is consuming from.
DEFINE_string(mq_host, "127.0.0.1:5672", "RabbitMQ host");
DEFINE_string(mq_user, "guest", "RabbitMQ user");
DEFINE_string(mq_pswd, "guest", "RabbitMQ password");
DEFINE_string(mq_exchange, "chat_im_msg_exchange_v2", "exchange the service is bound to");
DEFINE_string(mq_binding_key, "chat_im_msg", "binding key");

DEFINE_string(fake_user_bin, "./message_fake_user", "path to the user service stub binary");
DEFINE_int32(fake_user_port, 20014, "port for the stub child process");
DEFINE_string(fake_user_instance, "/service/user_service/instance-test",
              "etcd key the stub registers under");

using namespace chat_im;

namespace {

// ============================================================================
//  Shared state
// ============================================================================

struct Harness {
    ServiceManager::ptr channels;
    Discovery::ptr      discovery;
    MQClient::ptr       mq;
    std::shared_ptr<odb::core::database> db;
    MessageTable::ptr           messages;
    ChatSessionMemberTable::ptr members;
};

Harness *g_h = nullptr;

// Timestamp of the last discovery event for the user service, used to measure
// how quickly a departing instance becomes invisible.
std::atomic<long long> g_user_offline_ms{0};
std::atomic<long long> g_user_online_ms{0};

// Polls `f` until it is true or the deadline passes. Every wait in this file
// goes through here: an unconditional sleep long enough to be reliable is also
// long enough to make the suite unpleasant, and a short one is flaky.
template <typename F>
bool waitUntil(F f, int timeout_ms, int step_ms = 200) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (f()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));
    }
    return f();
}

// ============================================================================
//  The user service stub, as a child process
// ============================================================================

// A test double that can be killed is worth more than one that can be
// configured: "the upstream went away" is not a mode a mock can enter
// convincingly. Here the process really dies, the port really closes, and the
// etcd lease really expires.
class UserStub {
public:
    void start() {
        if (_pid > 0) return;
        // Cleared so that "it is registered again" is something a test can wait
        // for, rather than a flag left true by the previous incarnation.
        g_user_online_ms.store(0);
        const std::string port = "--listen_port=" + std::to_string(FLAGS_fake_user_port);
        const std::string access = "--access_host=127.0.0.1:" + std::to_string(FLAGS_fake_user_port);
        const std::string instance = "--instance_name=" + FLAGS_fake_user_instance;
        const std::string registry = "--registry_host=" + FLAGS_registry_host;

        const pid_t pid = ::fork();
        if (pid == 0) {
            // Die with the parent. Without this, a test run that is interrupted
            // -- Ctrl-C, a timeout, a crashed assertion -- leaves the stub
            // orphaned and holding its port, and the NEXT run fails to start
            // one with an error that says nothing about why. (Which is exactly
            // how this line came to be here.)
            ::prctl(PR_SET_PDEATHSIG, SIGKILL);
            std::vector<const char *> argv = {FLAGS_fake_user_bin.c_str(),
                                              port.c_str(), access.c_str(),
                                              instance.c_str(), registry.c_str(),
                                              nullptr};
            ::execv(FLAGS_fake_user_bin.c_str(), const_cast<char *const *>(argv.data()));
            ::_exit(127);  // exec failed; the parent notices via the health check
        }
        _pid = pid;
    }

    // `sig` chooses the KIND of departure: SIGTERM is a planned shutdown (brpc
    // catches it, the stub withdraws its key), SIGKILL is a crash (nothing is
    // withdrawn and the lease has to expire on its own).
    void stop(int sig) {
        if (_pid <= 0) return;
        ::kill(_pid, sig);
        int status = 0;
        ::waitpid(_pid, &status, 0);  // reap, or the child lingers as a zombie
        _pid = -1;
    }

    bool running() const { return _pid > 0; }

private:
    pid_t _pid = -1;
};

UserStub g_stub;

// ============================================================================
//  Calls through the discovered channel
// ============================================================================

// Every call resolves the service again, exactly as production code does. A
// channel cached at startup would keep pointing at an instance that has since
// gone away.
bool callRecent(const std::string &ssid, const std::string &uid,
                GetRecentMsgRsp *rsp, int count = 20) {
    auto channel = g_h->channels->choose(FLAGS_message_service);
    if (!channel) return false;
    MsgStorageService_Stub stub(channel.get());
    GetRecentMsgReq req;
    req.set_request_id("it-recent");
    req.set_user_id(uid);
    req.set_chat_session_id(ssid);
    req.set_count(count);
    brpc::Controller cntl;
    stub.GetRecentMsg(&cntl, &req, rsp, nullptr);
    return cntl.Failed() == false;
}

bool callSearch(const std::string &ssid, const std::string &uid,
                const std::string &key, MsgSearchRsp *rsp, int count = 20) {
    auto channel = g_h->channels->choose(FLAGS_message_service);
    if (!channel) return false;
    MsgStorageService_Stub stub(channel.get());
    MsgSearchReq req;
    req.set_request_id("it-search");
    req.set_user_id(uid);
    req.set_chat_session_id(ssid);
    req.set_search_key(key);
    req.set_count(count);
    brpc::Controller cntl;
    stub.MsgSearch(&cntl, &req, rsp, nullptr);
    return cntl.Failed() == false;
}

// ============================================================================
//  Publishing, as the transmit service would
// ============================================================================

MessageEnvelope makeText(const std::string &ssid, const std::string &uid,
                         const std::string &mid, const std::string &body) {
    MessageEnvelope env;
    env.set_request_id("it-" + mid);
    MessageInfo *m = env.mutable_message();
    m->set_message_id(mid);
    m->set_chat_session_id(ssid);
    // nowMs(), not ::time(): MessageInfo.timestamp is milliseconds. A value in
    // seconds would still validate, still store and still sort -- just wrongly
    // against everything else.
    m->set_timestamp(nowMs());
    m->mutable_sender()->set_user_id(uid);
    m->mutable_content()->mutable_text()->set_content(body);
    return env;
}

bool publish(const std::string &payload) {
    return g_h->mq->publish(FLAGS_mq_exchange, payload, FLAGS_mq_binding_key);
}

// Waits for a published message to come back out of the service. This is the
// only honest way to observe an asynchronous write path: there is no
// acknowledgement to the publisher, so "it arrived" is a poll, not a return
// value.
bool waitForMessage(const std::string &ssid, const std::string &uid,
                    const std::string &body, int timeout_ms = 8000) {
    return waitUntil(
        [&]() {
            GetRecentMsgRsp rsp;
            if (callRecent(ssid, uid, &rsp) == false || rsp.success() == false) return false;
            for (const auto &m : rsp.msg_list())
                if (m.content().text().content() == body) return true;
            return false;
        },
        timeout_ms);
}

// Ids are VARCHAR(64) and derived user ids add a prefix, so the tag is bounded.
std::string uniqueSession(const char *tag) {
    static std::atomic<int> n{0};
    return std::string("i-") + std::string(tag).substr(0, 12) + "-" +
           std::to_string(::time(nullptr)) + "-" + std::to_string(n.fetch_add(1));
}

class MessageClientTest : public testing::Test {
protected:
    void SetUp() override {
        _ssid = uniqueSession(testing::UnitTest::GetInstance()->current_test_info()->name());
        _uid = "u-" + _ssid;
        ASSERT_TRUE(g_h->members->add(_ssid, _uid));
    }
    void TearDown() override { g_h->messages->removeSession(_ssid); }

    std::string _ssid, _uid;
};

}  // namespace

// ============================================================================
//  Discovery
// ============================================================================

TEST_F(MessageClientTest, TheServiceIsReachedThroughEtcdAloneWithNoAddressConfigured) {
    // Nothing in this binary's configuration names the message service's host
    // or port; the only address it was given is the registry. If discovery is
    // wired up correctly there is a channel here, and if it is not, no amount
    // of the service running would produce one.
    auto channel = g_h->channels->choose(FLAGS_message_service);
    ASSERT_TRUE(channel != nullptr)
        << "no instance of " << FLAGS_message_service << " in etcd -- is message_server running?";

    GetRecentMsgRsp rsp;
    ASSERT_TRUE(callRecent(_ssid, _uid, &rsp)) << "rpc through the discovered channel failed";
    EXPECT_TRUE(rsp.success()) << rsp.errmsg();
}

// ============================================================================
//  Write path: publish -> broker -> service -> storage -> read RPC
// ============================================================================

TEST_F(MessageClientTest, APublishedMessageIsStoredAndReadableThroughTheService) {
    const std::string body = "dinner at seven?";
    ASSERT_TRUE(publish(makeText(_ssid, _uid, _ssid + "-m1", body).SerializeAsString()));
    ASSERT_TRUE(waitForMessage(_ssid, _uid, body)) << "the message never came back out";

    GetRecentMsgRsp rsp;
    ASSERT_TRUE(callRecent(_ssid, _uid, &rsp));
    ASSERT_EQ(rsp.msg_list_size(), 1);
    EXPECT_EQ(rsp.msg_list(0).sender().user_id(), _uid);
    // The stub is up, so the sender was enriched and nothing is missing.
    EXPECT_EQ(rsp.msg_list(0).sender().nickname(), "nick-" + _uid);
    EXPECT_FALSE(rsp.partial());
}

TEST_F(MessageClientTest, APublishedMessageBecomesSearchable) {
    const std::string body = "the manuscript is with the editor";
    ASSERT_TRUE(publish(makeText(_ssid, _uid, _ssid + "-s1", body).SerializeAsString()));
    ASSERT_TRUE(waitForMessage(_ssid, _uid, body));

    // No refresh is forced here, unlike in the in-process tests: this binary
    // has no Elasticsearch client, and more to the point a real client does not
    // have one either. Waiting is what a caller actually experiences -- the
    // index is near-real-time, so a message is searchable about a second after
    // it is stored.
    const bool found = waitUntil(
        [&]() {
            MsgSearchRsp rsp;
            if (callSearch(_ssid, _uid, "manuscript", &rsp) == false) return false;
            return rsp.success() && rsp.msg_list_size() == 1;
        },
        8000);
    EXPECT_TRUE(found) << "the message was stored but never became searchable";
}

TEST_F(MessageClientTest, PoisonInTheQueueDoesNotStopTheMessagesBehindIt) {
    // Straight into the real broker, ahead of a perfectly good message. If the
    // consumer requeued this instead of dead-lettering it, the good one behind
    // it would never be processed and this test would time out.
    ASSERT_TRUE(publish("this is not a protobuf"));
    const std::string body = "still here";
    ASSERT_TRUE(publish(makeText(_ssid, _uid, _ssid + "-p1", body).SerializeAsString()));

    EXPECT_TRUE(waitForMessage(_ssid, _uid, body))
        << "a poison message blocked the queue";
}

// ============================================================================
//  Authorization
// ============================================================================

TEST_F(MessageClientTest, ANonMemberIsDeniedByTheServer) {
    ASSERT_TRUE(publish(makeText(_ssid, _uid, _ssid + "-a1", "private").SerializeAsString()));
    ASSERT_TRUE(waitForMessage(_ssid, _uid, "private"));

    // A different, perfectly authenticated user who simply is not in this
    // session. Authentication happens at the gateway; whether this user may
    // read this conversation can only be answered here.
    GetRecentMsgRsp rsp;
    ASSERT_TRUE(callRecent(_ssid, "u-outsider", &rsp));
    EXPECT_FALSE(rsp.success());
    EXPECT_EQ(rsp.msg_list_size(), 0);
    // The refusal must not confirm that the session exists.
    EXPECT_EQ(rsp.errmsg().find(_ssid), std::string::npos);
}

// ============================================================================
//  Upstream outage
// ============================================================================

TEST_F(MessageClientTest, TheWritePathKeepsWorkingWhileTheUserServiceIsDown) {
    g_stub.stop(SIGKILL);  // a crash: no withdrawal, the lease has to expire

    // Reads degrade first -- that is how this test knows the service under test
    // has actually noticed, since nothing else here can observe its channels.
    const std::string probe_body = "written during the outage";
    ASSERT_TRUE(publish(makeText(_ssid, _uid, _ssid + "-o1", probe_body).SerializeAsString()));

    const bool degraded = waitUntil(
        [&]() {
            GetRecentMsgRsp rsp;
            if (callRecent(_ssid, _uid, &rsp) == false) return false;
            return rsp.success() && rsp.partial();
        },
        15000);
    ASSERT_TRUE(degraded) << "reads should still succeed, marked partial, with the upstream gone";

    // The point of the test: the message written while the upstream was dead is
    // there in full. The write path has no synchronous dependency on anything
    // but its own stores, so a user service outage cannot cost a message.
    GetRecentMsgRsp rsp;
    ASSERT_TRUE(callRecent(_ssid, _uid, &rsp));
    ASSERT_EQ(rsp.msg_list_size(), 1);
    EXPECT_EQ(rsp.msg_list(0).content().text().content(), probe_body);
    EXPECT_EQ(rsp.msg_list(0).sender().user_id(), _uid) << "the id is ours; only the profile is missing";
    EXPECT_TRUE(rsp.msg_list(0).sender().nickname().empty())
        << "with no upstream there is nothing to fill the profile in from";

    g_stub.start();  // leave the world as we found it
}

TEST_F(MessageClientTest, RestartingTheUserServiceRestoresFullProfiles) {
    ASSERT_TRUE(publish(makeText(_ssid, _uid, _ssid + "-r1", "before").SerializeAsString()));
    ASSERT_TRUE(waitForMessage(_ssid, _uid, "before"));

    g_stub.stop(SIGKILL);
    ASSERT_TRUE(waitUntil(
        [&]() {
            GetRecentMsgRsp rsp;
            return callRecent(_ssid, _uid, &rsp) && rsp.success() && rsp.partial();
        },
        15000)) << "the service never noticed the upstream was gone";

    g_stub.start();

    // Recovery has to be automatic. Discovery puts the instance back and the
    // breaker closes again on its own after its cooldown -- neither needs the
    // message service to be restarted, which is the difference between a
    // dependency outage and an incident.
    const bool restored = waitUntil(
        [&]() {
            GetRecentMsgRsp rsp;
            if (callRecent(_ssid, _uid, &rsp) == false || rsp.success() == false) return false;
            return rsp.partial() == false && rsp.msg_list_size() == 1 &&
                   rsp.msg_list(0).sender().nickname() == "nick-" + _uid;
        },
        20000);
    EXPECT_TRUE(restored) << "profiles never came back after the upstream returned";
}

// ============================================================================
//  Graceful shutdown
// ============================================================================

TEST_F(MessageClientTest, AGracefulStopWithdrawsFromEtcdWithoutWaitingForTheLease) {
    ASSERT_TRUE(g_stub.running());
    // Make sure the instance is visible to this binary's own discovery before
    // timing how long it takes to disappear.
    ASSERT_TRUE(waitUntil([]() { return g_user_online_ms.load() > 0; }, 10000));

    g_user_offline_ms.store(0);
    const long long sent = steadyNowMs();
    g_stub.stop(SIGTERM);  // planned: brpc catches it and the stub withdraws its key

    ASSERT_TRUE(waitUntil([]() { return g_user_offline_ms.load() > 0; }, 10000, 50))
        << "the withdrawal never reached this watcher";
    const long long noticed = g_user_offline_ms.load() - sent;

    // The lease TTL is 3s, so a crash takes up to that long to be noticed. An
    // explicit withdrawal is a delete event: watchers hear about it in one round
    // trip, measured here at around 50ms. The bound is deliberately far looser
    // than that -- what is being tested is that this does not wait for a
    // timeout, not that etcd is fast on any particular machine.
    //
    // This assertion is also what caught brpc's --graceful_quit_on_sigterm
    // defaulting to false: with the default, SIGTERM terminated the process
    // outright, the withdrawal never ran, and the offline event that eventually
    // arrived was the lease expiring at ~2.3s. It passed the earlier, looser
    // bound while testing nothing at all.
    LOG_INFO("[ TIMING ] graceful withdrawal noticed after {}ms (lease ttl is 3000ms)", noticed);
    EXPECT_LT(noticed, 1000) << "a planned shutdown should not wait for the lease to expire";

    g_stub.start();
}

// ============================================================================
//  Setup
// ============================================================================

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    google::ParseCommandLineFlags(&argc, &argv, true);
    init_logger(false, "", 0);

    Harness h;
    h.db = ODBFactory::create(FLAGS_mysql_user, FLAGS_mysql_pswd, FLAGS_mysql_host,
                              FLAGS_mysql_db, FLAGS_mysql_port, 2);
    h.messages = std::make_shared<MessageTable>(h.db);
    h.members  = std::make_shared<ChatSessionMemberTable>(h.db);

    h.channels = std::make_shared<ServiceManager>();
    h.channels->declared(FLAGS_message_service);
    // The upstream is declared too, not because this binary calls it, but so
    // that its come-and-go events can be observed and timed.
    h.channels->declared(FLAGS_user_service);

    auto online = [&h](const std::string &name, const std::string &host) {
        h.channels->onServiceOnline(name, host);
        if (name.rfind(FLAGS_user_service, 0) == 0) g_user_online_ms.store(steadyNowMs());
    };
    auto offline = [&h](const std::string &name, const std::string &host) {
        h.channels->onServiceOffline(name, host);
        if (name.rfind(FLAGS_user_service, 0) == 0) g_user_offline_ms.store(steadyNowMs());
    };
    h.discovery = std::make_shared<Discovery>(FLAGS_registry_host, FLAGS_base_service,
                                              online, offline);

    // Publishes only; the exchange and queue are declared by the service under
    // test. Re-declaring them here would either be redundant or, if any
    // argument disagreed, fail outright -- queue arguments are fixed at
    // declaration time.
    h.mq = std::make_shared<MQClient>(FLAGS_mq_user, FLAGS_mq_pswd, FLAGS_mq_host);

    g_h = &h;

    if (h.channels->choose(FLAGS_message_service) == nullptr) {
        // Give discovery a moment; the watcher may still be catching up.
        waitUntil([&]() { return h.channels->choose(FLAGS_message_service) != nullptr; }, 5000);
    }
    if (h.channels->choose(FLAGS_message_service) == nullptr) {
        LOG_FATAL("no instance of {} is registered -- start message_server first",
                  FLAGS_message_service);
        return 1;
    }

    g_stub.start();
    if (waitUntil([]() { return g_user_online_ms.load() > 0; }, 10000) == false) {
        LOG_FATAL("the user service stub ({}) never registered", FLAGS_fake_user_bin);
        g_stub.stop(SIGKILL);
        return 1;
    }
    // The service under test has to see the stub too, through its own watcher.
    std::this_thread::sleep_for(std::chrono::seconds(1));

    const int rc = RUN_ALL_TESTS();

    g_stub.stop(SIGTERM);
    h.mq->stop();
    return rc;
}
