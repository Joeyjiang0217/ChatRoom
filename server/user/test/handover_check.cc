// Contract handover: the message service, talking to the REAL user service.
//
// Before this service existed, server/proto/user.proto declared exactly one RPC
// -- GetMultiUserInfo -- and the message service was built and tested against a
// stub of it (message/test/fake_user_service.hpp). The claim written into that
// file was that the message service reaches its upstream only through the proto
// contract plus etcd discovery, so when the real service landed, nothing on
// that side would change.
//
// Its own suite cannot check that: it starts the stub itself. This binary is
// the check. It puts a message from a REAL account into storage, asks the
// message service for it, and requires the sender profile to come back with the
// real account's nickname -- which is only possible if the message service
// resolved it through the real user service, over discovery, with no code
// change on its side.
//
// Preconditions:
//   * user_server and message_server are both running
//   * the fake stub is NOT registered (any answer from it fails this check)
//
//     ./handover_check --flagfile=../message/test.conf
#include <gtest/gtest.h>

// ⚠️ brpc first; see common/redis.hpp for why.
#include <brpc/channel.h>
#include <brpc/controller.h>

#include <gflags/gflags.h>

#include <chrono>
#include <memory>
#include <random>
#include <string>
#include <thread>

#include "channel.hpp"
#include "etcd.hpp"
#include "logger.hpp"
#include "message.pb.h"
#include "message_table.hpp"
#include "mysql.hpp"
#include "session_member_table.hpp"
#include "user.pb.h"
#include "utils.hpp"

using namespace chat_im;

DEFINE_string(registry_host, "http://127.0.0.1:2379", "service registry address");
DEFINE_string(base_service, "/service", "root directory for service registration");
DEFINE_string(user_service, "/service/user_service", "the real user service");
DEFINE_string(message_service, "/service/message_service", "the message service");
DEFINE_int32(rpc_timeout_ms, 5000, "per-call deadline");
DEFINE_string(mysql_host, "127.0.0.1", "MySQL host");
DEFINE_int32(mysql_port, 3306, "MySQL port");
DEFINE_string(mysql_user, "chat_im", "MySQL user");
DEFINE_string(mysql_pswd, "", "MySQL password (pass via --flagfile)");
DEFINE_string(mysql_db, "chat_im", "MySQL database");

namespace {

struct Harness {
    ServiceManager::ptr channels;
    Discovery::ptr      discovery;
    std::shared_ptr<odb::core::database> db;
    MessageTable::ptr           messages;
    ChatSessionMemberTable::ptr members;
};
Harness *g_h = nullptr;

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

std::string uniqueName() {
    static const int base = [] {
        std::random_device rd;
        return static_cast<int>(rd() % 900000000u);
    }();
    static std::atomic<int> n{0};
    return "h" + std::to_string(base % 100000) + "x" + std::to_string(++n);
}

}  // namespace

TEST(Handover, MessageServiceResolvesSendersThroughTheRealUserService) {
    // 1. A real account, created through the real user service.
    const std::string username = uniqueName();
    std::string uid;
    {
        auto channel = g_h->channels->choose(FLAGS_user_service);
        ASSERT_TRUE(channel != nullptr) << "no user service instance registered";
        UserService_Stub stub(channel.get());
        UserRegisterReq req;
        UserRegisterRsp rsp;
        brpc::Controller cntl;
        cntl.set_timeout_ms(FLAGS_rpc_timeout_ms);
        req.set_request_id("handover-reg");
        req.set_username(username);
        req.set_password("passphrase-" + username);
        stub.UserRegister(&cntl, &req, &rsp, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_TRUE(rsp.success()) << rsp.errmsg();
        uid = rsp.user_id();
    }
    ASSERT_FALSE(uid.empty());

    // 2. A session that account belongs to. Membership belongs to the friend
    //    service, which does not exist, so it is written directly -- the same
    //    thing the message and transmit suites do.
    const std::string ssid = "hs-" + uid;
    ASSERT_TRUE(g_h->members->add(ssid, uid));

    // 3. A message from that account, written straight to storage. Going
    //    through the queue would test the transmit service instead; what is
    //    under test here is only how the message service resolves a sender.
    const std::string mid = uuid();
    Message msg(mid, ssid, uid, static_cast<unsigned char>(TEXT), nowMs());
    msg.content("handover check");
    ASSERT_EQ(g_h->messages->insertWithRetry(msg), DbResult::Ok);

    // 4. Read it back through the message service, repeatedly.
    //
    // ★ Every call must show the real nickname. One is not enough: if the test
    //    stub were also registered, round robin would send some calls to it and
    //    a single sample could miss them.
    constexpr int kCalls = 10;
    for (int i = 0; i < kCalls; ++i) {
        auto channel = g_h->channels->choose(FLAGS_message_service);
        ASSERT_TRUE(channel != nullptr) << "no message service instance registered";
        MsgStorageService_Stub stub(channel.get());
        GetRecentMsgReq req;
        GetRecentMsgRsp rsp;
        brpc::Controller cntl;
        cntl.set_timeout_ms(FLAGS_rpc_timeout_ms);
        req.set_request_id("handover-read");
        req.set_user_id(uid);
        req.set_chat_session_id(ssid);
        req.set_count(1);
        stub.GetRecentMsg(&cntl, &req, &rsp, nullptr);

        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_TRUE(rsp.success()) << rsp.errmsg();
        ASSERT_EQ(rsp.msg_list_size(), 1);

        const UserInfo &sender = rsp.msg_list(0).sender();
        EXPECT_EQ(sender.user_id(), uid);
        // The real service returns the account's own nickname, which defaults
        // to the username. The stub returns "nick-<uid>" -- so this assertion
        // fails loudly if anything answered from the double.
        EXPECT_EQ(sender.nickname(), username)
            << "call " << i << " was answered by something that is not the real "
            << "user service (a stub returns \"nick-\" + uid)";
        EXPECT_NE(sender.nickname(), "nick-" + uid);
    }
}

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    google::ParseCommandLineFlags(&argc, &argv, true);
    init_logger(false, "", 0);

    Harness h;
    h.channels = std::make_shared<ServiceManager>();
    h.channels->declared(FLAGS_user_service);
    h.channels->declared(FLAGS_message_service);
    auto online = [&h](const std::string &n, const std::string &host) {
        h.channels->onServiceOnline(n, host);
    };
    auto offline = [&h](const std::string &n, const std::string &host) {
        h.channels->onServiceOffline(n, host);
    };
    h.discovery = std::make_shared<Discovery>(FLAGS_registry_host, FLAGS_base_service,
                                              online, offline);

    h.db = ODBFactory::create(FLAGS_mysql_user, FLAGS_mysql_pswd, FLAGS_mysql_host,
                              FLAGS_mysql_db, FLAGS_mysql_port, 4);
    h.messages = std::make_shared<MessageTable>(h.db);
    h.members  = std::make_shared<ChatSessionMemberTable>(h.db);
    g_h = &h;

    if (!waitUntil([&h] { return h.channels->choose(FLAGS_user_service) != nullptr; },
                   10000)) {
        LOG_FATAL("no user service instance discovered; start user_server first");
        return 1;
    }
    if (!waitUntil([&h] { return h.channels->choose(FLAGS_message_service) != nullptr; },
                   10000)) {
        LOG_FATAL("no message service instance discovered; start message_server first");
        return 1;
    }
    return RUN_ALL_TESTS();
}
