// Tier three: the friend service reached through etcd service discovery, over a
// real socket, against the REAL user, message and transmit services.
//
// ★ No address in this file is ever used to REACH anything -- the only one that
// appears is handed to a spare instance so it can advertise itself. Finding the
// service is part of what is being tested, so a hard-coded target would remove
// the thing under test.
//
// What this tier adds over friend_direct_test:
//
//   · the user-service seam for real: sessions issued by the real user service,
//     profiles that come back with real nicknames. The direct tier proves the
//     logic; only this one proves the CONTRACT matches.
//   · ★★ the borrowed-table hand-over, in the direction that matters: the
//     transmit service authorizes a send by reading `chat_session_member`, and
//     the rows it reads are now written by THIS service. A message sent into a
//     session the friend service created, stored by the message service, and read
//     back as a conversation preview is the only test that covers all of that.
//   · discovery, round-robin across instances, and orderly withdrawal.
//
// Preconditions -- all four services running, plus MySQL, Redis, ES, RabbitMQ:
//
//     ./user_server     --flagfile=../user/user.conf     &
//     ./message_server  --flagfile=../message/message.conf &
//     ./transmit_server --flagfile=../transmit/transmit.conf &
//     ./friend_server   --flagfile=../friend/friend.conf  &
//     ./friend_client   --flagfile=../friend/friend.conf
#include <gtest/gtest.h>

#include <brpc/channel.h>
#include <brpc/controller.h>

#include <gflags/gflags.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "channel.hpp"
#include "etcd.hpp"
#include "friend.pb.h"
#include "logger.hpp"
#include "message.pb.h"
#include "transmit.pb.h"
#include "user.pb.h"
#include "utils.hpp"

using namespace chat_im;

DEFINE_string(registry_host, "http://127.0.0.1:2379", "service registry address");
DEFINE_string(base_service, "/service", "root directory for service registration");
DEFINE_string(friend_service, "/service/friend_service", "the service under test");
DEFINE_string(user_service, "/service/user_service", "used to create real accounts");
DEFINE_string(transmit_service, "/service/transmit_service",
              "used to put a real message into a session this service created");
DEFINE_int32(rpc_timeout_ms, 5000, "per-call deadline");

// A second, disposable instance, used only by the balancing and withdrawal tests.
DEFINE_string(friend_bin, "./friend_server", "path to the friend server binary");
DEFINE_string(friend_conf, "../friend/friend.conf", "flagfile for spare instances");
DEFINE_int32(spare_port, 20116, "port for the spare instance");
DEFINE_string(spare_instance, "/friend_service/instance-spare", "etcd key for the spare");
DEFINE_int32(lb_port, 20117, "port for the second instance used by the balancing test");
DEFINE_string(lb_instance, "/friend_service/instance-lb", "etcd key for that instance");

namespace {

struct Harness {
    ServiceManager::ptr channels;
    Discovery::ptr      discovery;
};
Harness *g_h = nullptr;

std::atomic<long long> g_spare_online_ms{0};
std::atomic<long long> g_spare_offline_ms{0};
std::atomic<long long> g_lb_online_ms{0};

bool waitUntil(const std::function<bool()> &pred, int timeout_ms) {
    const long long deadline = nowMs() + timeout_ms;
    while (nowMs() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return pred();
}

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
    const std::string c = "--flagfile=" + FLAGS_friend_conf;
    execl(FLAGS_friend_bin.c_str(), FLAGS_friend_bin.c_str(), c.c_str(), p.c_str(),
          a.c_str(), i.c_str(), (char *)nullptr);
    _exit(127);
}

// --- accounts on the REAL user service --------------------------------------

std::string uniqueName(const std::string &prefix) {
    static std::atomic<int> seq{0};
    static const int base = [] {
        std::random_device rd;
        return static_cast<int>(rd() % 1000000u);
    }();
    return prefix + std::to_string(base) + "x" + std::to_string(++seq);
}

struct Account {
    std::string user_id;
    std::string session;
    std::string nickname;
};

// Registers and logs in through the real user service. The nickname comes back
// through the friend service later, which is what makes the seam observable.
Account makeAccount(const std::string &prefix) {
    Account acc;
    acc.nickname = uniqueName(prefix);

    auto channel = g_h->channels->choose(FLAGS_user_service);
    EXPECT_TRUE(channel != nullptr) << "user service was not discovered";
    if (!channel) return acc;
    UserService_Stub stub(channel.get());

    UserRegisterReq reg;
    UserRegisterRsp reg_rsp;
    brpc::Controller c1;
    c1.set_timeout_ms(FLAGS_rpc_timeout_ms);
    reg.set_request_id(uuid());
    reg.set_username(acc.nickname);
    reg.set_password("a-real-passphrase-for-tests");
    reg.set_nickname(acc.nickname);
    stub.UserRegister(&c1, &reg, &reg_rsp, nullptr);
    EXPECT_FALSE(c1.Failed()) << c1.ErrorText();
    EXPECT_TRUE(reg_rsp.success()) << reg_rsp.errmsg();
    acc.user_id = reg_rsp.user_id();

    UserLoginReq log;
    UserLoginRsp log_rsp;
    brpc::Controller c2;
    c2.set_timeout_ms(FLAGS_rpc_timeout_ms);
    log.set_request_id(uuid());
    log.set_username(acc.nickname);
    log.set_password("a-real-passphrase-for-tests");
    stub.UserLogin(&c2, &log, &log_rsp, nullptr);
    EXPECT_FALSE(c2.Failed()) << c2.ErrorText();
    EXPECT_TRUE(log_rsp.success()) << log_rsp.errmsg();
    acc.session = log_rsp.login_session_id();
    return acc;
}

// --- calls to the service under test ----------------------------------------

template <typename Req, typename Rsp, typename Method>
bool callFriend(Method method, Req *req, Rsp *rsp) {
    auto channel = g_h->channels->choose(FLAGS_friend_service);
    if (!channel) return false;
    FriendService_Stub stub(channel.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(FLAGS_rpc_timeout_ms);
    (stub.*method)(&cntl, req, rsp, nullptr);
    if (cntl.Failed()) {
        LOG_ERROR("friend call failed at the transport level: {}", cntl.ErrorText());
        return false;
    }
    return true;
}

FriendAddRsp sendRequest(const Account &from, const std::string &to) {
    FriendAddReq req;
    FriendAddRsp rsp;
    req.set_request_id(uuid());
    req.set_session_id(from.session);
    req.set_respondent_id(to);
    EXPECT_TRUE(callFriend(&FriendService_Stub::FriendAdd, &req, &rsp));
    return rsp;
}

GetPendingFriendEventListRsp listInbox(const Account &who) {
    GetPendingFriendEventListReq req;
    GetPendingFriendEventListRsp rsp;
    req.set_request_id(uuid());
    req.set_session_id(who.session);
    req.set_size(20);
    EXPECT_TRUE(callFriend(&FriendService_Stub::GetPendingFriendEventList, &req, &rsp));
    return rsp;
}

FriendAddProcessRsp settleRequest(const Account &who, const std::string &eid, bool agree) {
    FriendAddProcessReq req;
    FriendAddProcessRsp rsp;
    req.set_request_id(uuid());
    req.set_session_id(who.session);
    req.set_event_id(eid);
    req.set_agree(agree);
    EXPECT_TRUE(callFriend(&FriendService_Stub::FriendAddProcess, &req, &rsp));
    return rsp;
}

GetFriendListRsp listFriends(const Account &who) {
    GetFriendListReq req;
    GetFriendListRsp rsp;
    req.set_request_id(uuid());
    req.set_session_id(who.session);
    req.set_size(20);
    EXPECT_TRUE(callFriend(&FriendService_Stub::GetFriendList, &req, &rsp));
    return rsp;
}

GetChatSessionListRsp listSessions(const Account &who) {
    GetChatSessionListReq req;
    GetChatSessionListRsp rsp;
    req.set_request_id(uuid());
    req.set_session_id(who.session);
    req.set_size(20);
    EXPECT_TRUE(callFriend(&FriendService_Stub::GetChatSessionList, &req, &rsp));
    return rsp;
}

GetSessionMembersRsp internalMembers(const std::string &ssid) {
    GetSessionMembersReq req;
    GetSessionMembersRsp rsp;
    req.set_request_id(uuid());
    req.set_chat_session_id(ssid);
    EXPECT_TRUE(callFriend(&FriendService_Stub::GetSessionMembers, &req, &rsp));
    return rsp;
}

// Two real accounts, made friends through the real service. Returns their
// session id.
std::string befriend(const Account &a, const Account &b) {
    const auto add = sendRequest(a, b.user_id);
    EXPECT_TRUE(add.success()) << add.errmsg();
    const auto ok = settleRequest(b, add.event_id(), true);
    EXPECT_TRUE(ok.success()) << ok.errmsg();
    return ok.chat_session_id();
}

}  // namespace

// ============================================================================
//  The user-service seam
// ============================================================================

TEST(FriendE2E, RealSessionsResolveAndRealProfilesComeBack) {
    Account a = makeAccount("e2e-a-"), b = makeAccount("e2e-b-");
    ASSERT_FALSE(a.session.empty());
    ASSERT_FALSE(b.session.empty());

    const auto add = sendRequest(a, b.user_id);
    ASSERT_TRUE(add.success()) << add.errmsg();

    const auto in = listInbox(b);
    ASSERT_TRUE(in.success()) << in.errmsg();
    ASSERT_EQ(in.events_size(), 1);
    EXPECT_EQ(in.events(0).event_id(), add.event_id());
    // ★ The nickname was minted by the real user service and travelled back
    // through the friend service's batch lookup. Nothing in this file told the
    // friend service what it was.
    EXPECT_EQ(in.events(0).applicant().nickname(), a.nickname);

    ASSERT_TRUE(settleRequest(b, add.event_id(), true).success());

    const auto list = listFriends(a);
    ASSERT_TRUE(list.success()) << list.errmsg();
    ASSERT_EQ(list.friend_list_size(), 1);
    EXPECT_EQ(list.friend_list(0).user_id(), b.user_id);
    EXPECT_EQ(list.friend_list(0).nickname(), b.nickname);
    EXPECT_FALSE(list.partial());
}

TEST(FriendE2E, ForgedSessionsAreRefusedAsBusinessErrorsNotTransportErrors) {
    // A controller error would be retried by brpc on other instances -- pure
    // amplification for an answer that will never change.
    auto channel = g_h->channels->choose(FLAGS_friend_service);
    ASSERT_TRUE(channel != nullptr);
    FriendService_Stub stub(channel.get());
    GetFriendListReq req;
    GetFriendListRsp rsp;
    brpc::Controller cntl;
    cntl.set_timeout_ms(FLAGS_rpc_timeout_ms);
    req.set_request_id(uuid());
    req.set_session_id(std::string(48, 'd'));  // well shaped, never issued
    req.set_size(10);
    stub.GetFriendList(&cntl, &req, &rsp, nullptr);
    EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
    EXPECT_FALSE(rsp.success());
}

TEST(FriendE2E, AcceptingTwiceOverSeparateCallsYieldsOneSession) {
    Account a = makeAccount("e2e-i1-"), b = makeAccount("e2e-i2-");
    const auto add = sendRequest(a, b.user_id);
    ASSERT_TRUE(add.success()) << add.errmsg();

    const auto first = settleRequest(b, add.event_id(), true);
    const auto again = settleRequest(b, add.event_id(), true);
    ASSERT_TRUE(first.success());
    ASSERT_TRUE(again.success()) << again.errmsg();
    EXPECT_TRUE(again.agreed());
    EXPECT_EQ(first.chat_session_id(), again.chat_session_id());

    // One conversation, not two.
    const auto list = listSessions(a);
    ASSERT_TRUE(list.success());
    ASSERT_EQ(list.chat_session_info_list_size(), 1);
    EXPECT_EQ(list.chat_session_info_list(0).peer_id(), b.user_id);
    EXPECT_EQ(list.chat_session_info_list(0).name(), b.nickname);
}

// ============================================================================
//  ★★ The borrowed-table hand-over
// ============================================================================

TEST(FriendE2E, AMessageSentIntoASessionThisServiceCreatedBecomesItsPreview) {
    // This is the case worth having. It crosses four services and proves the
    // thing no single service's own suite can:
    //
    //   1. the friend service creates a session and its membership rows;
    //   2. the TRANSMIT service authorizes a send by reading those very rows --
    //      the table it still reads directly through common/session_member_table
    //      -- so the hand-over of ownership actually holds;
    //   3. the MESSAGE service consumes and stores the message;
    //   4. the friend service reads it back through GetSessionsLastMsg, the batch
    //      RPC added while building the message service, and renders it as the
    //      conversation preview.
    Account a = makeAccount("e2e-m1-"), b = makeAccount("e2e-m2-");
    const std::string ssid = befriend(a, b);
    ASSERT_FALSE(ssid.empty());

    auto tchannel = g_h->channels->choose(FLAGS_transmit_service);
    ASSERT_TRUE(tchannel != nullptr) << "transmit service was not discovered";
    MsgTransmitService_Stub tstub(tchannel.get());
    NewMessageReq treq;
    GetTransmitTargetRsp trsp;
    brpc::Controller tcntl;
    tcntl.set_timeout_ms(FLAGS_rpc_timeout_ms);
    // ⚠️ max_retry(0): this RPC has a side effect. Its derived message id makes a
    // retry harmless rather than impossible, but not asking for one is cheaper.
    tcntl.set_max_retry(0);
    treq.set_request_id(uuid());
    treq.set_user_id(a.user_id);
    treq.set_chat_session_id(ssid);
    treq.set_client_msg_id(uuid());
    treq.mutable_content()->mutable_text()->set_content("handover works");
    tstub.GetTransmitTarget(&tcntl, &treq, &trsp, nullptr);
    ASSERT_FALSE(tcntl.Failed()) << tcntl.ErrorText();
    // ★ If this fails with an authorization error, the membership rows this
    // service wrote are not the ones the transmit service reads.
    ASSERT_TRUE(trsp.success()) << trsp.errmsg();
    // Both members are delivery targets, computed from the same rows.
    std::unordered_set<std::string> targets(trsp.target_id_list().begin(),
                                            trsp.target_id_list().end());
    EXPECT_EQ(targets.size(), 2u);
    EXPECT_TRUE(targets.count(a.user_id));
    EXPECT_TRUE(targets.count(b.user_id));

    // Storage is asynchronous (transmit publishes, message consumes), so the
    // preview appears when the consumer has caught up -- polled, never slept for
    // a fixed interval.
    std::string preview;
    const bool arrived = waitUntil(
        [&] {
            const auto list = listSessions(b);
            if (!list.success()) return false;
            for (const auto &s : list.chat_session_info_list()) {
                if (s.chat_session_id() != ssid) continue;
                if (!s.has_last_message()) return false;
                preview = s.last_message().content().text().content();
                return true;
            }
            return false;
        },
        15000);
    ASSERT_TRUE(arrived) << "the message never became a conversation preview";
    EXPECT_EQ(preview, "handover works");
}

TEST(FriendE2E, TheInternalMembershipRpcAnswersOverTheWire) {
    // The replacement for the direct table read that message and transmit still
    // perform. Exercised here so the migration target is known to work before
    // anything depends on it.
    Account a = makeAccount("e2e-int1-"), b = makeAccount("e2e-int2-");
    const std::string ssid = befriend(a, b);

    const auto rsp = internalMembers(ssid);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    ASSERT_TRUE(rsp.exists());
    std::unordered_set<std::string> ids(rsp.member_id_list().begin(),
                                        rsp.member_id_list().end());
    EXPECT_EQ(ids.size(), 2u);
    EXPECT_TRUE(ids.count(a.user_id) && ids.count(b.user_id));

    // ...and a session nobody created is reported as absent rather than as an
    // error, so a caller knows not to retry.
    const auto missing = internalMembers(uuid());
    EXPECT_TRUE(missing.success());
    EXPECT_FALSE(missing.exists());
}

// ============================================================================
//  Discovery, balancing, withdrawal
// ============================================================================

TEST(FriendE2E, RequestsAreSpreadAcrossRegisteredInstances) {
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
        auto channel = g_h->channels->choose(FLAGS_friend_service);
        ASSERT_TRUE(channel != nullptr);
        FriendService_Stub stub(channel.get());
        GetSessionMembersReq req;
        GetSessionMembersRsp rsp;
        brpc::Controller cntl;
        cntl.set_timeout_ms(FLAGS_rpc_timeout_ms);
        req.set_request_id(uuid());
        // A session that does not exist: the ANSWER is irrelevant, only which
        // instance produced it. Using a non-existent id keeps this case free of
        // any shared state between the two processes.
        req.set_chat_session_id(uuid());
        stub.GetSessionMembers(&cntl, &req, &rsp, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        served[cntl.remote_side().port]++;
    }

    ::kill(pid, SIGTERM);
    ::waitpid(pid, nullptr, 0);

    EXPECT_GE(served.size(), size_t(2))
        << "every request went to one instance; the balancer is not rotating";
    for (const auto &kv : served) {
        LOG_INFO("instance on port {} answered {} of {} calls", kv.first, kv.second, kCalls);
        EXPECT_GT(kv.second, kCalls / 10);
    }
}

TEST(FriendE2E, AStoppingInstanceIsWithdrawnFarFasterThanItsLeaseWouldExpire) {
    const pid_t pid = forkInstance(FLAGS_spare_port, FLAGS_spare_instance);
    ASSERT_GT(pid, 0);

    ASSERT_TRUE(waitUntil([] { return g_spare_online_ms.load() != 0; }, 15000))
        << "the spare instance never registered";

    const long long t0 = nowMs();
    // SIGTERM, not SIGINT: this is what docker stop, kubectl delete and systemctl
    // stop send, and brpc ignores it unless graceful_quit_on_sigterm was turned
    // on explicitly -- which friend_server.cc does, for exactly this reason.
    ASSERT_EQ(::kill(pid, SIGTERM), 0);

    const bool withdrawn = waitUntil([] { return g_spare_offline_ms.load() != 0; }, 10000);
    ::waitpid(pid, nullptr, 0);
    ASSERT_TRUE(withdrawn) << "the instance was never withdrawn from the registry";

    const long long elapsed = g_spare_offline_ms.load() - t0;
    LOG_INFO("withdrawal observed after {} ms", elapsed);
    // The registry lease is three seconds. At or above that means the key
    // expired on its own and the ordered shutdown never ran.
    EXPECT_LT(elapsed, 2500) << "withdrawal took " << elapsed
                             << " ms, which is lease expiry, not an active removal";
}

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    google::ParseCommandLineFlags(&argc, &argv, true);
    init_logger(false, "", 0);

    Harness h;
    h.channels = std::make_shared<ServiceManager>();
    h.channels->declared(FLAGS_friend_service);
    h.channels->declared(FLAGS_user_service);
    h.channels->declared(FLAGS_transmit_service);

    auto online = [&h](const std::string &name, const std::string &host) {
        h.channels->onServiceOnline(name, host);
        if (name.find(FLAGS_spare_instance) != std::string::npos)
            g_spare_online_ms.store(nowMs());
        if (name.find(FLAGS_lb_instance) != std::string::npos)
            g_lb_online_ms.store(nowMs());
    };
    auto offline = [&h](const std::string &name, const std::string &host) {
        h.channels->onServiceOffline(name, host);
        if (name.find(FLAGS_spare_instance) != std::string::npos)
            g_spare_offline_ms.store(nowMs());
    };
    h.discovery = std::make_shared<Discovery>(FLAGS_registry_host, FLAGS_base_service,
                                              online, offline);
    g_h = &h;

    // Each precondition named separately: "no instance discovered" is a setup
    // mistake, and saying WHICH service is missing is the difference between a
    // one-line fix and a session with a debugger.
    if (!waitUntil([&h] { return h.channels->choose(FLAGS_friend_service) != nullptr; },
                   10000)) {
        LOG_FATAL("no friend service instance discovered; is friend_server running?");
        return 1;
    }
    if (!waitUntil([&h] { return h.channels->choose(FLAGS_user_service) != nullptr; },
                   10000)) {
        LOG_FATAL("no user service instance discovered; is user_server running?");
        return 1;
    }
    if (!waitUntil([&h] { return h.channels->choose(FLAGS_transmit_service) != nullptr; },
                   10000)) {
        LOG_FATAL("no transmit service instance discovered; is transmit_server running?");
        return 1;
    }
    return RUN_ALL_TESTS();
}
