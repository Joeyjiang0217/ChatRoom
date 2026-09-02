// Tier three: a CLIENT. Nothing else.
//
// ★ This binary knows exactly one address in the whole system -- the gateway's --
// and that is the point. Every other test in this project reaches a service
// through etcd; this one cannot, because a real client has no service discovery,
// no protobuf service stubs and no idea that six processes exist. If something
// here is unreachable, it is unreachable for a real user too.
//
// What this tier adds over gateway_direct_test:
//
//   · the CONTRACTS, not the logic. The direct tier proves the gateway forwards
//     and fans out correctly against stubs that agree with it by construction.
//     Only this one proves the real services accept what it sends -- an
//     injected user_id the message service actually authorizes with, a session
//     the friend service actually resolves.
//   · ★★ the whole system in one path: an HTTP request from one user becomes a
//     WebSocket frame at another user, through five processes and a queue.
//   · binary fidelity end to end. A file uploaded through HTTP + protobuf and
//     downloaded again, byte for byte, with 0x00 and 0xFF in it.
//   · a service that is simply not running, and what that does to the other
//     twenty-nine routes.
//
// Preconditions -- MySQL, Redis, Elasticsearch, RabbitMQ and etcd, plus:
//
//     ./user_server     --flagfile=../user/user.conf      &
//     ./friend_server   --flagfile=../friend/friend.conf   &
//     ./message_server  --flagfile=../message/message.conf &
//     ./transmit_server --flagfile=../transmit/transmit.conf &
//     ./file_server                                        &
//     ./gateway_server  --flagfile=../gateway/gateway.conf --ws_session_sweep_sec=2 &
//     ./gateway_client
//
// The speech service is deliberately NOT started: one case is about what a
// missing service does to the routes that do not need it.
#include <gtest/gtest.h>

#include <gflags/gflags.h>

#include <websocketpp/client.hpp>
#include <websocketpp/config/asio_no_tls_client.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include "httplib.h"

#include "file.pb.h"
#include "friend.pb.h"
#include "gateway.pb.h"
#include "message.pb.h"
#include "notify.pb.h"
#include "speech.pb.h"
#include "transmit.pb.h"
#include "user.pb.h"

#include "gateway_policy.hpp"
#include "logger.hpp"

using namespace chat_im;
using namespace std::chrono_literals;

DEFINE_string(gateway_host, "127.0.0.1", "the one address a client knows");
DEFINE_int32(gateway_http_port, 9000, "gateway HTTP port");
DEFINE_int32(gateway_ws_port, 9001, "gateway WebSocket port");
DEFINE_int32(delivery_timeout_ms, 8000, "how long to wait for a pushed event");
DEFINE_int32(storage_timeout_ms, 15000,
             "how long to wait for a sent message to become readable; it travels through "
             "RabbitMQ, so this is asynchronous by design");

namespace {

// ── HTTP ───────────────────────────────────────────────────────────────────

struct HttpResult {
    bool        sent = false;
    int         status = 0;
    std::string body;
};

HttpResult post(const std::string &path, const std::string &body,
                const std::string &session = "") {
    httplib::Client cli(FLAGS_gateway_host, FLAGS_gateway_http_port);
    cli.set_read_timeout(60, 0);
    cli.set_write_timeout(60, 0);
    httplib::Headers headers;
    if (!session.empty()) headers.emplace("Authorization", "Bearer " + session);
    auto res = cli.Post(path.c_str(), headers, body, kContentType);
    HttpResult out;
    if (!res) return out;
    out.sent = true;
    out.status = res->status;
    out.body = res->body;
    return out;
}

template <typename Req, typename Rsp>
int call(const std::string &path, const Req &req, Rsp *rsp, const std::string &session = "") {
    std::string body;
    req.SerializeToString(&body);
    const auto res = post(path, body, session);
    if (!res.sent) return -1;
    EXPECT_TRUE(rsp->ParseFromString(res.body))
        << path << " answered " << res.status << " with a body this route cannot parse";
    return res.status;
}

// ── WebSocket ──────────────────────────────────────────────────────────────

using ws_client_t = websocketpp::client<websocketpp::config::asio_client>;

class WsClient {
public:
    ~WsClient() { shutdown(); }

    bool open() {
        _client.clear_access_channels(websocketpp::log::alevel::all);
        _client.clear_error_channels(websocketpp::log::elevel::all);
        _client.init_asio();
        _client.set_open_handler([this](websocketpp::connection_hdl) {
            std::lock_guard<std::mutex> lock(_mutex);
            _open = true;
            _cv.notify_all();
        });
        auto gone = [this](websocketpp::connection_hdl) {
            std::lock_guard<std::mutex> lock(_mutex);
            _open = false;
            _closed = true;
            _cv.notify_all();
        };
        _client.set_close_handler(gone);
        _client.set_fail_handler(gone);
        _client.set_message_handler(
            [this](websocketpp::connection_hdl, ws_client_t::message_ptr m) {
                std::lock_guard<std::mutex> lock(_mutex);
                _inbox.push_back(m->get_payload());
                _cv.notify_all();
            });

        websocketpp::lib::error_code ec;
        auto con = _client.get_connection(
            "ws://" + FLAGS_gateway_host + ":" + std::to_string(FLAGS_gateway_ws_port), ec);
        if (ec) return false;
        _hdl = con->get_handle();
        _client.connect(con);
        _thread = std::thread([this] { _client.run(); });
        std::unique_lock<std::mutex> lock(_mutex);
        return _cv.wait_for(lock, 5s, [this] { return _open || _closed; }) && _open;
    }

    ClientAuthRsp authenticate(const std::string &ssid) {
        ClientAuthReq req;
        req.set_session_id(ssid);
        std::string payload;
        req.SerializeToString(&payload);
        websocketpp::lib::error_code ec;
        _client.send(_hdl, payload, websocketpp::frame::opcode::binary, ec);

        ClientAuthRsp rsp;
        std::string frame;
        if (next(&frame, 5000ms)) rsp.ParseFromString(frame);
        return rsp;
    }

    // Waits for a notification of a particular kind, discarding others: a real
    // client's socket carries whatever the system decides to send, and a test
    // that assumed strict ordering across INDEPENDENT events would be testing
    // the scheduler.
    bool await(NotifyType type, NotifyMessage *out) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(FLAGS_delivery_timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            std::string frame;
            if (!next(&frame, 200ms)) continue;
            NotifyMessage msg;
            if (!msg.ParseFromString(frame)) continue;
            if (msg.type() != type) continue;
            *out = msg;
            return true;
        }
        return false;
    }

    bool quietFor(std::chrono::milliseconds d) {
        std::unique_lock<std::mutex> lock(_mutex);
        return !_cv.wait_for(lock, d, [this] { return !_inbox.empty(); });
    }

    bool waitClosed(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(_mutex);
        return _cv.wait_for(lock, timeout, [this] { return _closed; });
    }

    void shutdown() {
        if (_done.exchange(true)) return;
        websocketpp::lib::error_code ec;
        _client.close(_hdl, websocketpp::close::status::normal, "", ec);
        {
            std::unique_lock<std::mutex> lock(_mutex);
            _cv.wait_for(lock, 2s, [this] { return _closed; });
        }
        _client.stop();
        if (_thread.joinable()) _thread.join();
    }

private:
    bool next(std::string *out, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(_mutex);
        if (!_cv.wait_for(lock, timeout, [this] { return !_inbox.empty(); })) return false;
        *out = _inbox.front();
        _inbox.pop_front();
        return true;
    }

    ws_client_t _client;
    websocketpp::connection_hdl _hdl;
    std::thread _thread;
    std::mutex _mutex;
    std::condition_variable _cv;
    std::deque<std::string> _inbox;
    bool _open = false;
    bool _closed = false;
    std::atomic<bool> _done{false};
};

// ── A user, created through the front door ─────────────────────────────────

struct Account {
    std::string username;
    std::string user_id;
    std::string session;
};

std::string unique_name(const char *prefix) {
    static std::atomic<int> seq{0};
    return std::string(prefix) + std::to_string(nowMs() % 1000000) + "-" +
           std::to_string(++seq);
}

Account signUp(const char *prefix) {
    Account a;
    a.username = unique_name(prefix);

    UserRegisterReq reg;
    reg.set_username(a.username);
    reg.set_password("Passw0rd!x");
    UserRegisterRsp reg_rsp;
    EXPECT_EQ(call(path::kUsernameRegister, reg, &reg_rsp), 200);
    EXPECT_TRUE(reg_rsp.success()) << reg_rsp.errmsg();
    a.user_id = reg_rsp.user_id();

    UserLoginReq login;
    login.set_username(a.username);
    login.set_password("Passw0rd!x");
    UserLoginRsp login_rsp;
    EXPECT_EQ(call(path::kUsernameLogin, login, &login_rsp), 200);
    EXPECT_TRUE(login_rsp.success()) << login_rsp.errmsg();
    a.session = login_rsp.login_session_id();
    return a;
}

void setNickname(const Account &a, const std::string &nick) {
    SetUserNicknameReq req;
    req.set_nickname(nick);
    SetUserNicknameRsp rsp;
    ASSERT_EQ(call(path::kSetNickname, req, &rsp, a.session), 200);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
}

// Makes two accounts friends through the front door, and returns their
// conversation id. Used as a fixture by the cases that need one to exist.
std::string befriend(const Account &applicant, const Account &respondent) {
    FriendAddReq add;
    add.set_respondent_id(respondent.user_id);
    FriendAddRsp add_rsp;
    EXPECT_EQ(call(path::kAddFriendApply, add, &add_rsp, applicant.session), 200);
    EXPECT_TRUE(add_rsp.success()) << add_rsp.errmsg();

    FriendAddProcessReq proc;
    proc.set_event_id(add_rsp.event_id());
    proc.set_agree(true);
    FriendAddProcessRsp proc_rsp;
    EXPECT_EQ(call(path::kAddFriendProcess, proc, &proc_rsp, respondent.session), 200);
    EXPECT_TRUE(proc_rsp.success()) << proc_rsp.errmsg();
    EXPECT_TRUE(proc_rsp.agreed());
    return proc_rsp.chat_session_id();
}

}  // namespace

// ===========================================================================

TEST(GatewayE2E, AUserCanBeCreatedAndSignedInWithNothingButHttp) {
    // The whole point of an edge: a client needs no service discovery, no
    // protobuf stubs and no idea that six processes exist.
    const Account a = signUp("e2e-signup-");
    EXPECT_FALSE(a.user_id.empty());
    EXPECT_FALSE(a.session.empty());

    GetUserInfoReq req;
    GetUserInfoRsp rsp;
    ASSERT_EQ(call(path::kGetUserInfo, req, &rsp, a.session), 200);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    EXPECT_EQ(rsp.user_info().user_id(), a.user_id);
}

TEST(GatewayE2E, ARealSessionOpensASocketAndAForgedOneDoesNot) {
    const Account a = signUp("e2e-ws-");
    WsClient good;
    ASSERT_TRUE(good.open());
    const auto ok = good.authenticate(a.session);
    EXPECT_TRUE(ok.success()) << ok.errmsg();
    EXPECT_EQ(ok.user_id(), a.user_id);

    WsClient bad;
    ASSERT_TRUE(bad.open());
    const auto refused = bad.authenticate(std::string(48, 'a'));
    EXPECT_FALSE(refused.success());
    EXPECT_TRUE(bad.waitClosed(5s));
}

TEST(GatewayE2E, AFriendRequestCrossesFiveProcessesAndArrivesAsAFrame) {
    // ★★ One HTTP request from one user becomes a WebSocket frame at another,
    // with a profile the user service supplied and an event id the friend
    // service minted.
    Account alice = signUp("e2e-alice-");
    Account bob = signUp("e2e-bob-");
    setNickname(alice, "Alice E2E");

    WsClient bob_socket;
    ASSERT_TRUE(bob_socket.open());
    ASSERT_TRUE(bob_socket.authenticate(bob.session).success());

    FriendAddReq req;
    req.set_request_id("e2e-apply");
    req.set_respondent_id(bob.user_id);
    FriendAddRsp rsp;
    ASSERT_EQ(call(path::kAddFriendApply, req, &rsp, alice.session), 200);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();

    NotifyMessage got;
    ASSERT_TRUE(bob_socket.await(NotifyType::FRIEND_ADD_APPLY, &got))
        << "the applicant's request never reached the respondent's socket";
    EXPECT_EQ(got.request_id(), "e2e-apply");
    EXPECT_EQ(got.friend_add_apply().applicant().user_id(), alice.user_id);
    // The name comes from the real user service, not from anything the gateway
    // was told by the caller.
    EXPECT_EQ(got.friend_add_apply().applicant().nickname(), "Alice E2E");
    EXPECT_EQ(got.friend_add_apply().event_id(), rsp.event_id());
}

TEST(GatewayE2E, AcceptingAnnouncesOneConversationUnderTwoNames) {
    Account alice = signUp("e2e-acc-a-");
    Account bob = signUp("e2e-acc-b-");
    setNickname(alice, "AliceAcc");
    setNickname(bob, "BobAcc");

    WsClient alice_socket, bob_socket;
    ASSERT_TRUE(alice_socket.open());
    ASSERT_TRUE(alice_socket.authenticate(alice.session).success());
    ASSERT_TRUE(bob_socket.open());
    ASSERT_TRUE(bob_socket.authenticate(bob.session).success());

    FriendAddReq add;
    add.set_respondent_id(bob.user_id);
    FriendAddRsp add_rsp;
    ASSERT_EQ(call(path::kAddFriendApply, add, &add_rsp, alice.session), 200);
    ASSERT_TRUE(add_rsp.success()) << add_rsp.errmsg();

    FriendAddProcessReq proc;
    proc.set_event_id(add_rsp.event_id());
    proc.set_agree(true);
    FriendAddProcessRsp proc_rsp;
    ASSERT_EQ(call(path::kAddFriendProcess, proc, &proc_rsp, bob.session), 200);
    ASSERT_TRUE(proc_rsp.success()) << proc_rsp.errmsg();
    ASSERT_FALSE(proc_rsp.chat_session_id().empty());
    // ★ The field that exists only so the gateway knows who to push to, filled
    // in by the friend service from the row the caller proved it owns.
    EXPECT_EQ(proc_rsp.applicant_id(), alice.user_id);

    NotifyMessage settled;
    ASSERT_TRUE(alice_socket.await(NotifyType::FRIEND_ADD_PROCESS, &settled));
    EXPECT_TRUE(settled.friend_add_process().agreed());
    EXPECT_EQ(settled.friend_add_process().respondent().nickname(), "BobAcc");

    NotifyMessage alice_view, bob_view;
    ASSERT_TRUE(alice_socket.await(NotifyType::CHAT_SESSION_CREATE, &alice_view));
    ASSERT_TRUE(bob_socket.await(NotifyType::CHAT_SESSION_CREATE, &bob_view));
    const auto &a = alice_view.new_chat_session().chat_session_info();
    const auto &b = bob_view.new_chat_session().chat_session_info();
    // The same conversation...
    EXPECT_EQ(a.chat_session_id(), proc_rsp.chat_session_id());
    EXPECT_EQ(b.chat_session_id(), proc_rsp.chat_session_id());
    // ...under each side's name for it.
    EXPECT_EQ(a.name(), "BobAcc");
    EXPECT_EQ(a.peer_id(), bob.user_id);
    EXPECT_EQ(b.name(), "AliceAcc");
    EXPECT_EQ(b.peer_id(), alice.user_id);
}

TEST(GatewayE2E, ASentMessageIsPushedLiveAndIsReadableAfterwards) {
    // ★★ The two halves of delivery, which are two different systems: the push
    // is synchronous and best effort, the history is asynchronous through
    // RabbitMQ and authoritative. A client that missed the push finds the
    // message by asking; a client that got it does not have to.
    Account alice = signUp("e2e-msg-a-");
    Account bob = signUp("e2e-msg-b-");
    const std::string css = befriend(alice, bob);
    ASSERT_FALSE(css.empty());

    WsClient alice_socket, bob_socket;
    ASSERT_TRUE(alice_socket.open());
    ASSERT_TRUE(alice_socket.authenticate(alice.session).success());
    ASSERT_TRUE(bob_socket.open());
    ASSERT_TRUE(bob_socket.authenticate(bob.session).success());

    const std::string text = "hello from " + alice.username;
    NewMessageReq send;
    send.set_chat_session_id(css);
    send.set_client_msg_id(uuid());
    send.mutable_content()->mutable_text()->set_content(text);
    GetTransmitTargetRsp send_rsp;
    ASSERT_EQ(call(path::kNewMessage, send, &send_rsp, alice.session), 200);
    ASSERT_TRUE(send_rsp.success()) << send_rsp.errmsg();

    NotifyMessage pushed;
    ASSERT_TRUE(bob_socket.await(NotifyType::CHAT_MESSAGE, &pushed));
    EXPECT_EQ(pushed.new_message().message().chat_session_id(), css);
    EXPECT_EQ(pushed.new_message().message().content().text().content(), text);
    EXPECT_EQ(pushed.new_message().message().sender().user_id(), alice.user_id);

    // ★ And NOT to the sender. transmit returns the sender in target_id_list
    // deliberately; dropping it is the gateway's job.
    EXPECT_TRUE(alice_socket.quietFor(500ms));

    // The queue is asynchronous, so this polls rather than assuming.
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(FLAGS_storage_timeout_ms);
    bool found = false;
    while (!found && std::chrono::steady_clock::now() < deadline) {
        GetRecentMsgReq recent;
        recent.set_chat_session_id(css);
        recent.set_count(10);
        GetRecentMsgRsp recent_rsp;
        ASSERT_EQ(call(path::kGetRecent, recent, &recent_rsp, bob.session), 200);
        ASSERT_TRUE(recent_rsp.success()) << recent_rsp.errmsg();
        for (const auto &m : recent_rsp.msg_list()) {
            if (m.content().text().content() == text) found = true;
        }
        if (!found) std::this_thread::sleep_for(300ms);
    }
    EXPECT_TRUE(found) << "the message was pushed but never became readable";
}

TEST(GatewayE2E, AGroupIsAnnouncedToEveryMemberButItsCreator) {
    Account alice = signUp("e2e-grp-a-");
    Account bob = signUp("e2e-grp-b-");
    Account carol = signUp("e2e-grp-c-");
    befriend(alice, bob);
    befriend(alice, carol);

    WsClient alice_socket, bob_socket, carol_socket;
    ASSERT_TRUE(alice_socket.open());
    ASSERT_TRUE(alice_socket.authenticate(alice.session).success());
    ASSERT_TRUE(bob_socket.open());
    ASSERT_TRUE(bob_socket.authenticate(bob.session).success());
    ASSERT_TRUE(carol_socket.open());
    ASSERT_TRUE(carol_socket.authenticate(carol.session).success());

    ChatSessionCreateReq req;
    req.set_name("e2e team");
    req.add_member_id_list(bob.user_id);
    req.add_member_id_list(carol.user_id);
    ChatSessionCreateRsp rsp;
    ASSERT_EQ(call(path::kCreateChatSession, req, &rsp, alice.session), 200);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();

    NotifyMessage b, c;
    ASSERT_TRUE(bob_socket.await(NotifyType::CHAT_SESSION_CREATE, &b));
    ASSERT_TRUE(carol_socket.await(NotifyType::CHAT_SESSION_CREATE, &c));
    EXPECT_EQ(b.new_chat_session().chat_session_info().name(), "e2e team");
    EXPECT_EQ(c.new_chat_session().chat_session_info().name(), "e2e team");
    EXPECT_TRUE(alice_socket.quietFor(500ms));
}

TEST(GatewayE2E, ARemovedFriendIsToldByWhom) {
    Account alice = signUp("e2e-rm-a-");
    Account bob = signUp("e2e-rm-b-");
    befriend(alice, bob);

    WsClient bob_socket;
    ASSERT_TRUE(bob_socket.open());
    ASSERT_TRUE(bob_socket.authenticate(bob.session).success());

    FriendRemoveReq req;
    req.set_peer_id(bob.user_id);
    FriendRemoveRsp rsp;
    ASSERT_EQ(call(path::kRemoveFriend, req, &rsp, alice.session), 200);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();

    NotifyMessage got;
    ASSERT_TRUE(bob_socket.await(NotifyType::FRIEND_REMOVE, &got));
    EXPECT_EQ(got.friend_remove().peer_id(), alice.user_id);
}

TEST(GatewayE2E, BinaryContentSurvivesTheRoundTripThroughHttpAndProtobuf) {
    // ⚠️ A payload with 0x00 and 0xFF in it. Plain text proves nothing here:
    // an embedded NUL is exactly what a `string` field, an HTTP body handled as
    // a C string, or a logging call would truncate.
    const Account a = signUp("e2e-file-");
    std::string blob;
    blob.reserve(4096);
    for (int i = 0; i < 4096; ++i) blob.push_back(static_cast<char>(i % 256));

    PutSingleFileReq put;
    put.mutable_file_data()->set_file_name("payload.bin");
    put.mutable_file_data()->set_file_size(blob.size());
    put.mutable_file_data()->set_file_content(blob);
    PutSingleFileRsp put_rsp;
    ASSERT_EQ(call(path::kPutSingleFile, put, &put_rsp, a.session), 200);
    ASSERT_TRUE(put_rsp.success()) << put_rsp.errmsg();
    ASSERT_FALSE(put_rsp.file_info().file_id().empty());

    GetSingleFileReq get;
    get.set_file_id(put_rsp.file_info().file_id());
    GetSingleFileRsp get_rsp;
    ASSERT_EQ(call(path::kGetSingleFile, get, &get_rsp, a.session), 200);
    ASSERT_TRUE(get_rsp.success()) << get_rsp.errmsg();
    ASSERT_EQ(get_rsp.file_data().file_content().size(), blob.size());
    EXPECT_EQ(get_rsp.file_data().file_content(), blob);
}

TEST(GatewayE2E, AMissingServiceCostsOneRouteAndNotTheGateway) {
    // ★ The speech service is not running. That must be a 503 on ONE route,
    // while the other twenty-nine keep working -- which is the entire argument
    // for the gateway having no startup gate.
    const Account a = signUp("e2e-missing-");

    SpeechRecognitionReq speech;
    speech.set_speech_content("not audio");
    SpeechRecognitionRsp speech_rsp;
    EXPECT_EQ(call(path::kSpeechRecognition, speech, &speech_rsp, a.session), 503);

    GetUserInfoReq info;
    GetUserInfoRsp info_rsp;
    EXPECT_EQ(call(path::kGetUserInfo, info, &info_rsp, a.session), 200);
    EXPECT_TRUE(info_rsp.success());
}

TEST(GatewayE2E, ForgedAndAbsentCredentialsAreRefusedAtTheEdge) {
    GetFriendListReq req;
    req.set_size(20);
    GetFriendListRsp rsp;
    EXPECT_EQ(call(path::kGetFriendList, req, &rsp, std::string(48, 'b')), 401);
    EXPECT_EQ(call(path::kGetFriendList, req, &rsp), 401);
}

TEST(GatewayE2E, AClaimedUserIdIsIgnoredInFavourOfTheAuthenticatedOne) {
    // ★★ REGRESSION (security). Against the reference this reads somebody
    // else's conversation. Here the field is overwritten before the request
    // leaves the gateway, and the message service -- which authorizes by
    // membership -- refuses it.
    Account alice = signUp("e2e-forge-a-");
    Account bob = signUp("e2e-forge-b-");
    Account mallory = signUp("e2e-forge-m-");
    const std::string css = befriend(alice, bob);
    ASSERT_FALSE(css.empty());

    GetRecentMsgReq req;
    req.set_user_id(alice.user_id);  // the lie
    req.set_chat_session_id(css);
    req.set_count(10);
    GetRecentMsgRsp rsp;
    ASSERT_EQ(call(path::kGetRecent, req, &rsp, mallory.session), 200);
    EXPECT_FALSE(rsp.success())
        << "a caller-supplied user_id was honoured: the conversation was readable";
}

TEST(GatewayE2E, SigningOutEndsBothTheRequestsAndTheSocket) {
    // ★ The socket outlives the request that opened it, so revoking a session
    // has to reach it somehow. The gateway's sweep is what does that -- run the
    // gateway with --ws_session_sweep_sec=2 for this case.
    const Account a = signUp("e2e-logout-");
    WsClient socket;
    ASSERT_TRUE(socket.open());
    ASSERT_TRUE(socket.authenticate(a.session).success());

    LogoutReq req;
    LogoutRsp rsp;
    ASSERT_EQ(call(path::kLogout, req, &rsp, a.session), 200);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();

    GetUserInfoReq info;
    GetUserInfoRsp info_rsp;
    EXPECT_EQ(call(path::kGetUserInfo, info, &info_rsp, a.session), 401);
    EXPECT_TRUE(socket.waitClosed(15s))
        << "the socket survived the session that authorised it";
}

TEST(GatewayE2E, SigningInAgainTakesTheOldSocketAway) {
    const Account a = signUp("e2e-evict-");
    WsClient first;
    ASSERT_TRUE(first.open());
    ASSERT_TRUE(first.authenticate(a.session).success());

    // A second login through the front door. The user service evicts the old
    // SESSION; the gateway evicts the old SOCKET. Both halves are needed, and
    // this asserts the second.
    UserLoginReq login;
    login.set_username(a.username);
    login.set_password("Passw0rd!x");
    UserLoginRsp login_rsp;
    ASSERT_EQ(call(path::kUsernameLogin, login, &login_rsp), 200);
    ASSERT_TRUE(login_rsp.success());

    WsClient second;
    ASSERT_TRUE(second.open());
    ASSERT_TRUE(second.authenticate(login_rsp.login_session_id()).success());
    EXPECT_TRUE(first.waitClosed(5s));
}

int main(int argc, char *argv[]) {
    testing::InitGoogleTest(&argc, argv);
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(false, "", 3);
    return RUN_ALL_TESTS();
}
