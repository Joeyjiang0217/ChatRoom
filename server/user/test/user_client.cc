// Tier three: the user service reached through etcd service discovery, over a
// real socket, exactly as another service would reach it.
//
// ★ There is no ip address anywhere in this file. Finding the service is part
// of what is being tested, so a hard-coded address would remove the thing under
// test. What this tier adds over user_direct_test is everything that only
// exists once the service is a separate process: discovery, the wire contract,
// concurrency across real connections, and orderly withdrawal on shutdown.
#include <gtest/gtest.h>

// ⚠️ brpc must precede anything that pulls in hiredis; see common/redis.hpp.
#include <brpc/channel.h>
#include <brpc/controller.h>

#include <gflags/gflags.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <map>
#include <set>
#include <chrono>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "channel.hpp"
#include "etcd.hpp"
#include "logger.hpp"
#include "user.pb.h"
#include "utils.hpp"

using namespace chat_im;

DEFINE_string(registry_host, "http://127.0.0.1:2379", "service registry address");
DEFINE_string(base_service, "/service", "root directory for service registration");
DEFINE_string(user_service, "/service/user_service", "the service under test");
DEFINE_int32(rpc_timeout_ms, 5000, "per-call deadline");

// A second, disposable instance, used only by the withdrawal test.
DEFINE_string(user_bin, "./user_server", "path to the user server binary");
DEFINE_string(user_conf, "../user/user.conf", "flagfile for the spare instance");
DEFINE_int32(spare_port, 20105, "port for the spare instance");
DEFINE_string(spare_instance, "/user_service/instance-spare", "etcd key for the spare");
DEFINE_int32(lb_port, 20106, "port for the second instance used by the balancing test");
DEFINE_string(lb_instance, "/user_service/instance-lb", "etcd key for that instance");

namespace {

struct Harness {
    ServiceManager::ptr channels;
    Discovery::ptr      discovery;
};
Harness *g_h = nullptr;

std::atomic<long long> g_spare_online_ms{0};
std::atomic<long long> g_spare_offline_ms{0};
std::atomic<long long> g_lb_online_ms{0};

// Starts a second user_server as a child process. Returns 0 on fork failure.
pid_t forkInstance(int port, const std::string &instance) {
    const pid_t pid = fork();
    if (pid != 0) return pid;
    // ⚠️ Die with the parent. Without this, a run interrupted by Ctrl-C, a
    // timeout or a failed assertion leaves this child orphaned and holding its
    // port, and the NEXT run fails with "failed to listen" -- an error that
    // points nowhere near the real cause.
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    const std::string p = "--listen_port=" + std::to_string(port);
    const std::string a = "--access_host=127.0.0.1:" + std::to_string(port);
    const std::string i = "--instance_name=" + instance;
    const std::string c = "--flagfile=" + FLAGS_user_conf;
    execl(FLAGS_user_bin.c_str(), FLAGS_user_bin.c_str(), c.c_str(), p.c_str(),
          a.c_str(), i.c_str(), (char *)nullptr);
    _exit(127);
}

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

int runBase() {
    static const int base = [] {
        std::random_device rd;
        return static_cast<int>(rd() % 900000000u);
    }();
    return base;
}
std::atomic<int> g_seq{0};
std::string uniqueName() {
    return "e" + std::to_string(runBase() % 100000) + "x" + std::to_string(++g_seq);
}

// Every call resolves the service again, as production code does: a channel
// cached at startup keeps pointing at an instance that may have gone away.
#define CALL(Method, req, rsp)                                                       \
    do {                                                                             \
        auto channel = g_h->channels->choose(FLAGS_user_service);                    \
        if (!channel) { ADD_FAILURE() << "no user service instance found"; return; } \
        UserService_Stub stub(channel.get());                                        \
        brpc::Controller cntl;                                                       \
        cntl.set_timeout_ms(FLAGS_rpc_timeout_ms);                                   \
        stub.Method(&cntl, &(req), &(rsp), nullptr);                                 \
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();                             \
    } while (0)

// Non-fatal variant for helpers that report rather than assert.
template <typename Req, typename Rsp, typename Fn>
bool invoke(Fn fn, const Req &req, Rsp *rsp) {
    auto channel = g_h->channels->choose(FLAGS_user_service);
    if (!channel) return false;
    UserService_Stub stub(channel.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(FLAGS_rpc_timeout_ms);
    fn(stub, &cntl, req, rsp);
    return !cntl.Failed();
}

struct Account { std::string uid, ssid, username, password; };

bool makeAccount(Account *a) {
    a->username = uniqueName();
    a->password = "passphrase-" + a->username;

    UserRegisterReq rreq;
    UserRegisterRsp rrsp;
    rreq.set_request_id("e2e-reg");
    rreq.set_username(a->username);
    rreq.set_password(a->password);
    if (!invoke([](UserService_Stub &s, brpc::Controller *c, const UserRegisterReq &q,
                   UserRegisterRsp *r) { s.UserRegister(c, &q, r, nullptr); },
                rreq, &rrsp) ||
        !rrsp.success()) {
        return false;
    }
    a->uid = rrsp.user_id();

    UserLoginReq lreq;
    UserLoginRsp lrsp;
    lreq.set_request_id("e2e-login");
    lreq.set_username(a->username);
    lreq.set_password(a->password);
    if (!invoke([](UserService_Stub &s, brpc::Controller *c, const UserLoginReq &q,
                   UserLoginRsp *r) { s.UserLogin(c, &q, r, nullptr); },
                lreq, &lrsp) ||
        !lrsp.success()) {
        return false;
    }
    a->ssid = lrsp.login_session_id();
    return true;
}

}  // namespace

// ============================================================================
//  The path every other service takes
// ============================================================================

TEST(UserE2E, RegisterLoginAndReadProfileOverDiscovery) {
    Account a;
    ASSERT_TRUE(makeAccount(&a));
    EXPECT_FALSE(a.uid.empty());
    EXPECT_FALSE(a.ssid.empty());

    GetUserInfoReq req;
    GetUserInfoRsp rsp;
    req.set_request_id("e2e-info");
    req.set_session_id(a.ssid);
    CALL(GetUserInfo, req, rsp);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    EXPECT_EQ(rsp.user_info().user_id(), a.uid);
}

// ★ The contract the message service has been built and tested against since
// before this service existed. If this passes over the wire, the stub it used
// can be swapped for the real thing without touching that service.
TEST(UserE2E, BatchProfileLookupHonoursTheFrozenContract) {
    Account a, b;
    ASSERT_TRUE(makeAccount(&a));
    ASSERT_TRUE(makeAccount(&b));

    GetMultiUserInfoReq req;
    GetMultiUserInfoRsp rsp;
    req.set_request_id("e2e-multi");
    req.add_user_id_list(a.uid);
    req.add_user_id_list(b.uid);
    req.add_user_id_list("deadbeef-01234567-0a1b");  // never existed
    CALL(GetMultiUserInfo, req, rsp);

    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    EXPECT_EQ(rsp.users_info().size(), 2);
    ASSERT_TRUE(rsp.users_info().count(a.uid));
    EXPECT_EQ(rsp.users_info().at(a.uid).user_id(), a.uid);
    // Absent, not present-and-blank. A caller using operator[] would otherwise
    // ship a message with no sender and call it a success.
    EXPECT_EQ(rsp.users_info().count("deadbeef-01234567-0a1b"), 0u);
}

TEST(UserE2E, ProfilesCarryAnAvatarIdNeverImageBytes) {
    Account a;
    ASSERT_TRUE(makeAccount(&a));

    SetUserAvatarReq sreq;
    SetUserAvatarRsp srsp;
    sreq.set_request_id("e2e-avatar");
    sreq.set_session_id(a.ssid);
    sreq.set_avatar_id("0123abcd-01234567-0a1b");
    CALL(SetUserAvatar, sreq, srsp);
    ASSERT_TRUE(srsp.success()) << srsp.errmsg();

    GetUserInfoReq req;
    GetUserInfoRsp rsp;
    req.set_request_id("e2e-info");
    req.set_session_id(a.ssid);
    CALL(GetUserInfo, req, rsp);
    ASSERT_TRUE(rsp.success());
    EXPECT_EQ(rsp.user_info().avatar_id(), "0123abcd-01234567-0a1b");
    // The response is small because it carries a reference. The reference
    // implementation inlines the image, so a twenty-message page drags every
    // sender's avatar across the wire on every refresh.
    EXPECT_LT(rsp.ByteSizeLong(), size_t(1024));
}

// ============================================================================
//  Authentication over the wire
// ============================================================================

TEST(UserE2E, AuthenticateSessionIsTheOnlyWayToNameAUser) {
    Account a;
    ASSERT_TRUE(makeAccount(&a));

    AuthenticateSessionReq req;
    AuthenticateSessionRsp rsp;
    req.set_request_id("e2e-auth");
    req.set_session_id(a.ssid);
    CALL(AuthenticateSession, req, rsp);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    EXPECT_EQ(rsp.user_id(), a.uid);
}

TEST(UserE2E, ForgedSessionsAreRefusedAsBusinessErrorsNotTransportErrors) {
    AuthenticateSessionReq req;
    AuthenticateSessionRsp rsp;
    req.set_request_id("e2e-forged");
    req.set_session_id(std::string(48, 'a'));
    // ★ The call itself must SUCCEED at the transport layer and report the
    // refusal in the body. A controller error would put this in brpc's retry
    // path, so a rejected credential would be retried against other instances.
    CALL(AuthenticateSession, req, rsp);
    EXPECT_FALSE(rsp.success());
    EXPECT_TRUE(rsp.user_id().empty());
}

TEST(UserE2E, EvictedSessionsStopWorkingImmediatelyAcrossConnections) {
    Account a;
    ASSERT_TRUE(makeAccount(&a));
    const std::string first = a.ssid;

    UserLoginReq lreq;
    UserLoginRsp lrsp;
    lreq.set_request_id("e2e-relogin");
    lreq.set_username(a.username);
    lreq.set_password(a.password);
    CALL(UserLogin, lreq, lrsp);
    ASSERT_TRUE(lrsp.success()) << lrsp.errmsg();
    ASSERT_NE(lrsp.login_session_id(), first);

    AuthenticateSessionReq req;
    AuthenticateSessionRsp rsp;
    req.set_request_id("e2e-old");
    req.set_session_id(first);
    CALL(AuthenticateSession, req, rsp);
    EXPECT_FALSE(rsp.success()) << "the evicted session still authenticates";
}

// ============================================================================
//  Concurrency across real connections
// ============================================================================

TEST(UserE2E, ConcurrentRegistrationsProduceDistinctAccounts) {
    constexpr int kThreads = 8;
    std::vector<std::string> uids(kThreads);
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&uids, i] {
            Account a;
            if (makeAccount(&a)) uids[i] = a.uid;
        });
    }
    for (auto &t : threads) t.join();

    std::set<std::string> distinct;
    for (const auto &u : uids) {
        EXPECT_FALSE(u.empty());
        distinct.insert(u);
    }
    // No id collisions under concurrency: ids are minted per request with no
    // central allocator, so this is the property that makes that safe.
    EXPECT_EQ(distinct.size(), size_t(kThreads));
}

// ============================================================================
//  Load balancing
// ============================================================================

// ★ The other half of "the client contains no address": having found the
// service, requests must actually be spread over the instances that are
// registered, not pinned to whichever one was discovered first.
//
// Which instance answered is read from the controller's remote_side rather than
// from anything in the response, so this needs no cooperation from the service
// and cannot be faked by it.
TEST(UserE2E, RequestsAreSpreadAcrossRegisteredInstances) {
    const pid_t pid = forkInstance(FLAGS_lb_port, FLAGS_lb_instance);
    ASSERT_GT(pid, 0);

    const bool up = waitUntil([] { return g_lb_online_ms.load() != 0; }, 15000);
    if (!up) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);
        FAIL() << "the second instance never registered";
    }

    std::map<int, int> served;  // port -> calls answered
    constexpr int kCalls = 40;
    for (int i = 0; i < kCalls; ++i) {
        auto channel = g_h->channels->choose(FLAGS_user_service);
        ASSERT_TRUE(channel != nullptr);
        UserService_Stub stub(channel.get());
        AuthenticateSessionReq req;
        AuthenticateSessionRsp rsp;
        brpc::Controller cntl;
        cntl.set_timeout_ms(FLAGS_rpc_timeout_ms);
        req.set_request_id("e2e-lb");
        // A session that was never issued: the ANSWER is irrelevant here, only
        // which instance produced it. Using an invalid session keeps this test
        // from depending on any shared state between the two processes.
        req.set_session_id(std::string(48, 'd'));
        stub.AuthenticateSession(&cntl, &req, &rsp, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        served[cntl.remote_side().port]++;
    }

    ::kill(pid, SIGTERM);
    ::waitpid(pid, nullptr, 0);

    EXPECT_GE(served.size(), size_t(2))
        << "every request went to one instance; the balancer is not rotating";
    for (const auto &kv : served) {
        LOG_INFO("instance on port {} answered {} of {} calls", kv.first, kv.second,
                 kCalls);
        // Round robin, so with two instances each should take about half. A
        // loose bound: the point is that neither is starved, not that the split
        // is exact.
        EXPECT_GT(kv.second, kCalls / 10);
    }
}

// ============================================================================
//  Withdrawal
// ============================================================================

// ★ Measures what a rolling deploy actually depends on: that a stopping
// instance is removed from the registry PROMPTLY, rather than lingering until
// its lease expires while callers keep routing to a closed port.
TEST(UserE2E, AStoppingInstanceIsWithdrawnFarFasterThanItsLeaseWouldExpire) {
    const std::string spare_key = FLAGS_base_service + FLAGS_spare_instance;

    const pid_t pid = forkInstance(FLAGS_spare_port, FLAGS_spare_instance);
    ASSERT_GT(pid, 0);

    ASSERT_TRUE(waitUntil([] { return g_spare_online_ms.load() != 0; }, 15000))
        << "the spare instance never registered";

    const long long t0 = nowMs();
    // SIGTERM, not SIGINT: this is what docker stop, kubectl delete and
    // systemctl stop send, and brpc ignores it unless graceful_quit_on_sigterm
    // was turned on explicitly.
    ASSERT_EQ(::kill(pid, SIGTERM), 0);

    const bool withdrawn = waitUntil([] { return g_spare_offline_ms.load() != 0; }, 10000);
    int status = 0;
    ::waitpid(pid, &status, 0);
    ASSERT_TRUE(withdrawn) << "the instance was never withdrawn from the registry";

    const long long elapsed = g_spare_offline_ms.load() - t0;
    LOG_INFO("withdrawal observed after {} ms", elapsed);
    // The registry lease is three seconds. Anything at or above that means the
    // key expired on its own and the ordered shutdown never ran -- which is
    // exactly what happens when SIGTERM is left to the default action.
    EXPECT_LT(elapsed, 2500) << "withdrawal took " << elapsed
                             << " ms, which is lease expiry, not an active removal";
}

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    google::ParseCommandLineFlags(&argc, &argv, true);
    init_logger(false, "", 0);

    Harness h;
    h.channels = std::make_shared<ServiceManager>();
    h.channels->declared(FLAGS_user_service);

    auto online = [&h](const std::string &name, const std::string &host) {
        h.channels->onServiceOnline(name, host);
        if (name.find(FLAGS_spare_instance) != std::string::npos) {
            g_spare_online_ms.store(nowMs());
        }
        if (name.find(FLAGS_lb_instance) != std::string::npos) {
            g_lb_online_ms.store(nowMs());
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
    g_h = &h;

    if (!waitUntil([&h] { return h.channels->choose(FLAGS_user_service) != nullptr; },
                   10000)) {
        LOG_FATAL("no user service instance was discovered; is user_server running?");
        return 1;
    }
    return RUN_ALL_TESTS();
}
