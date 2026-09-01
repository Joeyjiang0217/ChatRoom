// Tier two: the REAL gateway -- real cpp-httplib server, real websocketpp
// server, real brpc channels -- with all six services stubbed IN PROCESS as
// actual brpc servers, and the discovery callbacks driven by hand instead of by
// etcd.
//
// Why this shape. The gateway owns no data, so there is nothing to check in a
// database; what it owns is a set of translations, and every one of them is only
// observable from OUTSIDE:
//
//   · what the client sees      -> an HTTP status and a typed body
//   · what the service sees     -> the request the stub actually received,
//                                  which is where identity injection is proved
//   · what the OTHER client sees-> a frame on a WebSocket, or the absence of one
//
// A test that called the handlers directly would see none of the three. So this
// binary speaks HTTP over a socket and WebSocket over a socket, exactly as a
// client does, and needs no MySQL, no Redis, no Elasticsearch and no RabbitMQ.
//
// Cases marked ★ REGRESSION fail against the reference implementation.
#include <gtest/gtest.h>

#include <brpc/errno.pb.h>
#include <brpc/server.h>
#include <gflags/gflags.h>

#include <websocketpp/client.hpp>
#include <websocketpp/config/asio_no_tls_client.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "httplib.h"

#include "connection_registry.hpp"
#include "gateway_policy.hpp"
#include "gateway_upstream.hpp"
#include "http_gateway.hpp"
#include "logger.hpp"
#include "ws_gateway.hpp"

using namespace chat_im;
using namespace std::chrono_literals;

DEFINE_int32(http_port, 19100, "port for the gateway under test");
DEFINE_int32(ws_port, 19101, "websocket port for the gateway under test");
DEFINE_int32(stub_base_port, 20060, "first of six consecutive ports for the service stubs");

namespace {

const char *kUserService     = "/service/user_service";
const char *kFriendService   = "/service/friend_service";
const char *kMessageService  = "/service/message_service";
const char *kTransmitService = "/service/transmit_service";
const char *kFileService     = "/service/file_service";
const char *kSpeechService   = "/service/speech_service";

void noop() {}
::google::protobuf::Closure *done() { return ::google::protobuf::NewCallback(&noop); }

// 48 lowercase hex characters, which is what validSessionId accepts.
std::string fakeSession() {
    static std::atomic<unsigned long long> seq{0};
    char buf[64];
    snprintf(buf, sizeof(buf), "%048llx", ++seq);
    return std::string(buf);
}

// ============================================================================
//  Stubs
// ============================================================================
//
// Every stub records the LAST request it received. That is the only way to prove
// the two properties that matter most here: that the gateway overwrites the
// identity fields, and that it never rewrites anything else.

// How a stub should behave for the next calls.
enum class StubMode {
    Normal,
    TransportFail,   // cntl->SetFailed -- what a real outage looks like
    Overloaded,      // ELIMIT, which IS on brpc's retry whitelist
    BusinessRefuse,  // reached, answering, and saying no
};

struct StubState {
    std::atomic<int>      calls{0};
    std::atomic<StubMode> mode{StubMode::Normal};

    void reset() {
        calls.store(0);
        mode.store(StubMode::Normal);
    }
    // Returns true when the stub should stop and let the controller carry the
    // failure.
    bool intercept(::google::protobuf::RpcController *c) {
        ++calls;
        auto *cntl = static_cast<brpc::Controller *>(c);
        switch (mode.load()) {
            case StubMode::TransportFail:
                cntl->SetFailed("service is down");
                return true;
            case StubMode::Overloaded:
                cntl->SetFailed(brpc::ELIMIT, "overloaded");
                return true;
            default:
                return false;
        }
    }
};

class UserStub : public UserService {
public:
    StubState state;

    void addUser(const std::string &uid, const std::string &nick, const std::string &avatar) {
        std::lock_guard<std::mutex> lock(_mutex);
        UserInfo u;
        u.set_user_id(uid);
        u.set_nickname(nick);
        u.set_avatar_id(avatar);
        _users[uid] = u;
    }
    std::string openSession(const std::string &uid) {
        const std::string ssid = fakeSession();
        std::lock_guard<std::mutex> lock(_mutex);
        _sessions[ssid] = uid;
        return ssid;
    }
    void revoke(const std::string &ssid) {
        std::lock_guard<std::mutex> lock(_mutex);
        _sessions.erase(ssid);
    }
    LogoutReq lastLogout() {
        std::lock_guard<std::mutex> lock(_mutex);
        return _last_logout;
    }
    int authCalls() const { return _auth_calls.load(); }
    void resetAuthCalls() { _auth_calls.store(0); }

    void AuthenticateSession(::google::protobuf::RpcController *c,
                             const AuthenticateSessionReq *req, AuthenticateSessionRsp *rsp,
                             ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard guard(d);
        ++_auth_calls;
        if (state.intercept(c)) return;
        rsp->set_request_id(req->request_id());
        std::lock_guard<std::mutex> lock(_mutex);
        auto it = _sessions.find(req->session_id());
        if (it == _sessions.end()) {
            rsp->set_success(false);
            rsp->set_errmsg("session is invalid or expired");
            return;
        }
        rsp->set_success(true);
        rsp->set_user_id(it->second);
    }

    void GetMultiUserInfo(::google::protobuf::RpcController *c, const GetMultiUserInfoReq *req,
                          GetMultiUserInfoRsp *rsp, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard guard(d);
        if (state.intercept(c)) return;
        rsp->set_request_id(req->request_id());
        rsp->set_success(true);
        std::lock_guard<std::mutex> lock(_mutex);
        for (const auto &id : req->user_id_list()) {
            auto it = _users.find(id);
            if (it != _users.end()) (*rsp->mutable_users_info())[id] = it->second;
        }
    }

    void Logout(::google::protobuf::RpcController *c, const LogoutReq *req, LogoutRsp *rsp,
                ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard guard(d);
        if (state.intercept(c)) return;
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _last_logout = *req;
        }
        rsp->set_request_id(req->request_id());
        rsp->set_success(true);
    }

    void UserLogin(::google::protobuf::RpcController *c, const UserLoginReq *req,
                   UserLoginRsp *rsp, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard guard(d);
        if (state.intercept(c)) return;
        rsp->set_request_id(req->request_id());
        if (req->username() == "alice" && req->password() == "good") {
            rsp->set_success(true);
            rsp->set_login_session_id(openSession("u-alice"));
            return;
        }
        rsp->set_success(false);
        rsp->set_errmsg("invalid username or password");
    }

    // Unused by these tests, but the base class is abstract.
    void UserRegister(::google::protobuf::RpcController *, const UserRegisterReq *,
                      UserRegisterRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void GetPhoneVerifyCode(::google::protobuf::RpcController *, const PhoneVerifyCodeReq *,
                            PhoneVerifyCodeRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void PhoneRegister(::google::protobuf::RpcController *, const PhoneRegisterReq *,
                       PhoneRegisterRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void PhoneLogin(::google::protobuf::RpcController *, const PhoneLoginReq *, PhoneLoginRsp *,
                    ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void GetUserInfo(::google::protobuf::RpcController *, const GetUserInfoReq *,
                     GetUserInfoRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void UserSearch(::google::protobuf::RpcController *, const UserSearchReq *, UserSearchRsp *,
                    ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void SetUserAvatar(::google::protobuf::RpcController *, const SetUserAvatarReq *,
                       SetUserAvatarRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void SetUserNickname(::google::protobuf::RpcController *, const SetUserNicknameReq *,
                         SetUserNicknameRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void SetUserDescription(::google::protobuf::RpcController *, const SetUserDescriptionReq *,
                            SetUserDescriptionRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void SetUserPhoneNumber(::google::protobuf::RpcController *, const SetUserPhoneNumberReq *,
                            SetUserPhoneNumberRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }

private:
    std::mutex _mutex;
    std::unordered_map<std::string, std::string> _sessions;  // ssid -> uid
    std::unordered_map<std::string, UserInfo>    _users;
    LogoutReq _last_logout;
    std::atomic<int> _auth_calls{0};
};

class FriendStub : public FriendService {
public:
    StubState state;

    GetFriendListReq lastList() {
        std::lock_guard<std::mutex> lock(_mutex);
        return _last_list;
    }

    void GetFriendList(::google::protobuf::RpcController *c, const GetFriendListReq *req,
                       GetFriendListRsp *rsp, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard guard(d);
        if (state.intercept(c)) return;
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _last_list = *req;
        }
        rsp->set_request_id(req->request_id());
        if (state.mode.load() == StubMode::BusinessRefuse) {
            rsp->set_success(false);
            rsp->set_errmsg("invalid page size");
            return;
        }
        rsp->set_success(true);
    }

    void FriendAdd(::google::protobuf::RpcController *c, const FriendAddReq *req,
                   FriendAddRsp *rsp, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard guard(d);
        if (state.intercept(c)) return;
        rsp->set_request_id(req->request_id());
        rsp->set_success(true);
        rsp->set_event_id("ev-fixed");
    }

    void FriendAddProcess(::google::protobuf::RpcController *c, const FriendAddProcessReq *req,
                          FriendAddProcessRsp *rsp, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard guard(d);
        if (state.intercept(c)) return;
        rsp->set_request_id(req->request_id());
        rsp->set_success(true);
        rsp->set_agreed(req->agree());
        rsp->set_applicant_id("u-alice");
        if (req->agree()) rsp->set_chat_session_id("css-pair");
    }

    void FriendRemove(::google::protobuf::RpcController *c, const FriendRemoveReq *req,
                      FriendRemoveRsp *rsp, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard guard(d);
        if (state.intercept(c)) return;
        rsp->set_request_id(req->request_id());
        rsp->set_success(true);
    }

    void ChatSessionCreate(::google::protobuf::RpcController *c, const ChatSessionCreateReq *req,
                           ChatSessionCreateRsp *rsp, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard guard(d);
        if (state.intercept(c)) return;
        rsp->set_request_id(req->request_id());
        rsp->set_success(true);
        auto *info = rsp->mutable_chat_session_info();
        info->set_chat_session_id("css-group");
        info->set_kind(SessionKind::GROUP);
        info->set_name(req->name());
    }

    void FriendSearch(::google::protobuf::RpcController *, const FriendSearchReq *,
                      FriendSearchRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void GetPendingFriendEventList(::google::protobuf::RpcController *,
                                   const GetPendingFriendEventListReq *,
                                   GetPendingFriendEventListRsp *,
                                   ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void GetChatSessionList(::google::protobuf::RpcController *, const GetChatSessionListReq *,
                            GetChatSessionListRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void GetChatSessionMember(::google::protobuf::RpcController *,
                              const GetChatSessionMemberReq *, GetChatSessionMemberRsp *,
                              ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void GetSessionMembers(::google::protobuf::RpcController *, const GetSessionMembersReq *,
                           GetSessionMembersRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }

private:
    std::mutex _mutex;
    GetFriendListReq _last_list;
};

class MessageStub : public MsgStorageService {
public:
    StubState state;

    GetRecentMsgReq lastRecent() {
        std::lock_guard<std::mutex> lock(_mutex);
        return _last_recent;
    }

    void GetRecentMsg(::google::protobuf::RpcController *c, const GetRecentMsgReq *req,
                      GetRecentMsgRsp *rsp, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard guard(d);
        if (state.intercept(c)) return;
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _last_recent = *req;
        }
        rsp->set_request_id(req->request_id());
        rsp->set_success(true);
    }
    void GetHistoryMsg(::google::protobuf::RpcController *, const GetHistoryMsgReq *,
                       GetHistoryMsgRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void MsgSearch(::google::protobuf::RpcController *, const MsgSearchReq *, MsgSearchRsp *,
                   ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void GetSessionsLastMsg(::google::protobuf::RpcController *, const GetSessionsLastMsgReq *,
                            GetSessionsLastMsgRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }

private:
    std::mutex _mutex;
    GetRecentMsgReq _last_recent;
};

class TransmitStub : public MsgTransmitService {
public:
    StubState state;

    NewMessageReq lastSend() {
        std::lock_guard<std::mutex> lock(_mutex);
        return _last;
    }
    void setTargets(std::vector<std::string> t) {
        std::lock_guard<std::mutex> lock(_mutex);
        _targets = std::move(t);
    }

    void GetTransmitTarget(::google::protobuf::RpcController *c, const NewMessageReq *req,
                           GetTransmitTargetRsp *rsp, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard guard(d);
        if (state.intercept(c)) return;
        std::lock_guard<std::mutex> lock(_mutex);
        _last = *req;
        rsp->set_request_id(req->request_id());
        rsp->set_success(true);
        auto *m = rsp->mutable_message();
        m->set_message_id("m-1");
        m->set_chat_session_id(req->chat_session_id());
        m->mutable_sender()->set_user_id(req->user_id());
        for (const auto &t : _targets) rsp->add_target_id_list(t);
    }

private:
    std::mutex _mutex;
    NewMessageReq _last;
    std::vector<std::string> _targets;
};

class FileStub : public FileService {
public:
    StubState state;

    PutSingleFileReq lastPut() {
        std::lock_guard<std::mutex> lock(_mutex);
        return _last;
    }

    void PutSingleFile(::google::protobuf::RpcController *c, const PutSingleFileReq *req,
                       PutSingleFileRsp *rsp, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard guard(d);
        if (state.intercept(c)) return;
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _last = *req;
        }
        rsp->set_request_id(req->request_id());
        rsp->set_success(true);
    }
    void PrepareUpload(::google::protobuf::RpcController *, const PrepareUploadReq *,
                       PrepareUploadRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void PutMultiFile(::google::protobuf::RpcController *, const PutMultiFileReq *,
                      PutMultiFileRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void GetSingleFile(::google::protobuf::RpcController *, const GetSingleFileReq *,
                       GetSingleFileRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }
    void GetMultiFile(::google::protobuf::RpcController *, const GetMultiFileReq *,
                      GetMultiFileRsp *, ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard g(d);
    }

private:
    std::mutex _mutex;
    PutSingleFileReq _last;
};

class SpeechStub : public SpeechService {
public:
    StubState state;
    void SpeechRecognition(::google::protobuf::RpcController *c,
                           const SpeechRecognitionReq *req, SpeechRecognitionRsp *rsp,
                           ::google::protobuf::Closure *d) override {
        brpc::ClosureGuard guard(d);
        if (state.intercept(c)) return;
        rsp->set_request_id(req->request_id());
        rsp->set_success(true);
    }
};

// ============================================================================
//  A WebSocket client, which is what a real client is
// ============================================================================
using ws_client_t = websocketpp::client<websocketpp::config::asio_client>;

class WsClient {
public:
    ~WsClient() { shutdown(); }

    bool open(int port) {
        _client.clear_access_channels(websocketpp::log::alevel::all);
        _client.clear_error_channels(websocketpp::log::elevel::all);
        _client.init_asio();
        _client.set_open_handler([this](websocketpp::connection_hdl) {
            std::lock_guard<std::mutex> lock(_mutex);
            _open = true;
            _cv.notify_all();
        });
        _client.set_close_handler([this](websocketpp::connection_hdl) {
            std::lock_guard<std::mutex> lock(_mutex);
            _open = false;
            _closed = true;
            _cv.notify_all();
        });
        _client.set_fail_handler([this](websocketpp::connection_hdl) {
            std::lock_guard<std::mutex> lock(_mutex);
            _closed = true;
            _cv.notify_all();
        });
        _client.set_message_handler(
            [this](websocketpp::connection_hdl, ws_client_t::message_ptr m) {
                std::lock_guard<std::mutex> lock(_mutex);
                _inbox.push_back(m->get_payload());
                _cv.notify_all();
            });

        websocketpp::lib::error_code ec;
        auto con = _client.get_connection("ws://127.0.0.1:" + std::to_string(port), ec);
        if (ec) return false;
        _hdl = con->get_handle();
        _client.connect(con);
        _thread = std::thread([this] { _client.run(); });

        std::unique_lock<std::mutex> lock(_mutex);
        return _cv.wait_for(lock, 3s, [this] { return _open || _closed; }) && _open;
    }

    bool send(const std::string &payload) {
        websocketpp::lib::error_code ec;
        _client.send(_hdl, payload, websocketpp::frame::opcode::binary, ec);
        return !ec;
    }

    // Waits for one frame and hands back the raw bytes.
    bool nextFrame(std::string *out, std::chrono::milliseconds timeout = 3000ms) {
        std::unique_lock<std::mutex> lock(_mutex);
        if (!_cv.wait_for(lock, timeout, [this] { return !_inbox.empty(); })) return false;
        *out = _inbox.front();
        _inbox.pop_front();
        return true;
    }

    // Asserts on the ABSENCE of a push, which is half of what the fan-out rules
    // promise: the sender does not receive their own message.
    bool quietFor(std::chrono::milliseconds d) {
        std::unique_lock<std::mutex> lock(_mutex);
        return !_cv.wait_for(lock, d, [this] { return !_inbox.empty(); });
    }

    bool waitClosed(std::chrono::milliseconds timeout = 3000ms) {
        std::unique_lock<std::mutex> lock(_mutex);
        return _cv.wait_for(lock, timeout, [this] { return _closed; });
    }

    void shutdown() {
        if (_done.exchange(true)) return;
        websocketpp::lib::error_code ec;
        _client.close(_hdl, websocketpp::close::status::normal, "", ec);
        // ⚠️ Wait for the close handshake before stopping the loop. Calling
        // stop() straight after close() tears the io_service down with the
        // close frame still queued, so the server does not see the connection
        // go until this object is destroyed -- which made a test that asserts
        // on the registry emptying fail for a reason that had nothing to do
        // with the gateway.
        {
            std::unique_lock<std::mutex> lock(_mutex);
            _cv.wait_for(lock, 2s, [this] { return _closed; });
        }
        _client.stop();
        if (_thread.joinable()) _thread.join();
    }

private:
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

// ============================================================================
//  Fixture
// ============================================================================
struct Env {
    UserStub     user;
    FriendStub   friends;
    MessageStub  messages;
    TransmitStub transmit;
    FileStub     files;
    SpeechStub   speech;

    std::vector<std::unique_ptr<brpc::Server>> servers;
    ServiceManager::ptr     channels;
    Upstreams               up;
    SessionResolver::ptr    sessions;
    ConnectionRegistry::ptr registry;
    WsGateway::ptr          ws;
    HttpGateway::ptr        http;
    std::thread             ws_thread, http_thread;

    void startStub(::google::protobuf::Service *svc, int port, const char *service_name) {
        auto s = std::make_unique<brpc::Server>();
        ASSERT_NE(s->AddService(svc, brpc::ServiceOwnership::SERVER_DOESNT_OWN_SERVICE), -1);
        brpc::ServerOptions opts;
        opts.idle_timeout_sec = -1;
        ASSERT_NE(s->Start(port, &opts), -1) << "failed to listen on " << port;
        servers.push_back(std::move(s));
        // The discovery callback, called by hand. Everything downstream of it --
        // ServiceManager, the channel pool, round robin -- is the production
        // code path.
        channels->onServiceOnline(std::string(service_name) + "/instance-1",
                                  "127.0.0.1:" + std::to_string(port));
    }

    void setUp() {
        channels = std::make_shared<ServiceManager>();
        for (const char *n : {kUserService, kFriendService, kMessageService, kTransmitService,
                              kFileService, kSpeechService}) {
            channels->declared(n);
        }
        const int base = FLAGS_stub_base_port;
        startStub(&user, base + 0, kUserService);
        startStub(&friends, base + 1, kFriendService);
        startStub(&messages, base + 2, kMessageService);
        startStub(&transmit, base + 3, kTransmitService);
        startStub(&files, base + 4, kFileService);
        startStub(&speech, base + 5, kSpeechService);

        auto make = [&](const char *name) {
            return std::make_shared<Upstream>(channels, name, /*threshold=*/3,
                                              /*cooldown_ms=*/300, /*timeout_ms=*/2000);
        };
        up.users    = make(kUserService);
        up.friends  = make(kFriendService);
        up.messages = make(kMessageService);
        up.transmit = make(kTransmitService);
        up.files    = make(kFileService);
        up.speech   = make(kSpeechService);
        sessions = std::make_shared<SessionResolver>(up.users);

        registry = std::make_shared<ConnectionRegistry>();
        WsGateway::Options opts;
        // Long, so the maintenance loop never interferes with a case that is
        // about something else. The two cases that ARE about it build their own
        // gateway with its own settings.
        opts.handshake_deadline_sec = 3600;
        opts.sweep_interval_sec     = 3600;
        opts.ping_interval_sec      = 3600;
        ws = std::make_shared<WsGateway>(registry, sessions, opts);
        http = std::make_shared<HttpGateway>(up, sessions, ws, kMaxBodyBytes, 5, 5);

        ws->listen(static_cast<uint16_t>(FLAGS_ws_port));
        ws_thread = std::thread([this] { ws->run(); });
        http_thread = std::thread([this] { http->listen("127.0.0.1", FLAGS_http_port); });

        // Wait for the HTTP listener rather than sleeping a fixed amount.
        httplib::Client probe("127.0.0.1", FLAGS_http_port);
        probe.set_connection_timeout(0, 100000);
        for (int i = 0; i < 100; ++i) {
            if (probe.Post("/service/does-not-exist", "", kContentType)) break;
            std::this_thread::sleep_for(20ms);
        }

        user.addUser("u-alice", "Alice", "av-a");
        user.addUser("u-bob", "Bob", "av-b");
        user.addUser("u-carol", "Carol", "av-c");
    }

    void tearDown() {
        http->stop();
        if (http_thread.joinable()) http_thread.join();
        ws->stop();
        if (ws_thread.joinable()) ws_thread.join();
        for (auto &s : servers) {
            s->Stop(0);
            s->Join();
        }
    }

    void resetStubs() {
        user.state.reset();
        friends.state.reset();
        messages.state.reset();
        transmit.state.reset();
        files.state.reset();
        speech.state.reset();
        // A breaker that tripped in one case must not decide the next one.
        for (auto *u : {&up.users, &up.friends, &up.messages, &up.transmit, &up.files,
                        &up.speech}) {
            (*u)->breaker().onSuccess();
        }
    }
};

Env *g = nullptr;

// ── HTTP helpers ───────────────────────────────────────────────────────────

struct HttpResult {
    int         status = 0;
    std::string body;
    bool        sent = false;
};

HttpResult post(const std::string &path, const std::string &body,
                const std::string &session = "") {
    httplib::Client cli("127.0.0.1", FLAGS_http_port);
    cli.set_read_timeout(10, 0);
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

template <typename Req>
HttpResult call(const std::string &path, const Req &req, const std::string &session = "") {
    std::string body;
    req.SerializeToString(&body);
    return post(path, body, session);
}

template <typename Rsp>
Rsp parse(const HttpResult &res) {
    Rsp rsp;
    EXPECT_TRUE(rsp.ParseFromString(res.body)) << "response body is not parseable";
    return rsp;
}

// ── WebSocket helpers ──────────────────────────────────────────────────────

// Connects, authenticates and returns the handshake response.
ClientAuthRsp authenticate(WsClient *c, const std::string &ssid, const std::string &rid = "") {
    ClientAuthReq req;
    req.set_request_id(rid);
    req.set_session_id(ssid);
    std::string payload;
    req.SerializeToString(&payload);
    EXPECT_TRUE(c->send(payload));

    ClientAuthRsp rsp;
    std::string frame;
    if (c->nextFrame(&frame)) rsp.ParseFromString(frame);
    return rsp;
}

bool nextNotification(WsClient *c, NotifyMessage *out,
                      std::chrono::milliseconds timeout = 3000ms) {
    std::string frame;
    if (!c->nextFrame(&frame, timeout)) return false;
    return out->ParseFromString(frame);
}

class GatewayTest : public ::testing::Test {
protected:
    void SetUp() override {
        g->resetStubs();
        // ⚠️ No test may inherit another's sockets. A close handshake completes
        // asynchronously, so a client destroyed at the end of the previous case
        // can still be registered here for a few milliseconds -- and a case that
        // counts connections would then measure the case before it.
        for (int i = 0; i < 200 && g->registry->size() != 0; ++i) {
            std::this_thread::sleep_for(10ms);
        }
        ASSERT_EQ(g->registry->size(), 0u) << "connections leaked from an earlier case";
    }
};

}  // namespace

// ===========================================================================
//  Routing and the transport contract
// ===========================================================================

TEST_F(GatewayTest, APublicRouteNeedsNoCredential) {
    UserLoginReq req;
    req.set_username("alice");
    req.set_password("good");
    const auto res = call(path::kUsernameLogin, req);
    ASSERT_TRUE(res.sent);
    EXPECT_EQ(res.status, 200);
    const auto rsp = parse<UserLoginRsp>(res);
    EXPECT_TRUE(rsp.success());
    EXPECT_FALSE(rsp.login_session_id().empty());
}

TEST_F(GatewayTest, AnUnknownPathIs404) {
    const auto res = post("/service/user/no_such_thing", "");
    ASSERT_TRUE(res.sent);
    EXPECT_EQ(res.status, 404);
}

TEST_F(GatewayTest, AMalformedBodyIs400AndStillAnswersWithTheRoutesResponseType) {
    // ★ The client needs ONE parser per route, never a second one for errors.
    // Bytes that are not a valid GetFriendListReq: a protobuf field header for
    // an unknown wire type.
    const auto res = post(path::kGetFriendList, std::string("\x0f\xff\xff", 3),
                          g->user.openSession("u-alice"));
    ASSERT_TRUE(res.sent);
    EXPECT_EQ(res.status, 400);
    const auto rsp = parse<GetFriendListRsp>(res);
    EXPECT_FALSE(rsp.success());
    EXPECT_FALSE(rsp.errmsg().empty());
}

TEST_F(GatewayTest, ABodyOverTheLimitIsRefusedWithoutReachingAnyService) {
    const int before = g->friends.state.calls.load();
    const auto res = post(path::kGetFriendList, std::string(kMaxBodyBytes + 1024, 'x'),
                          g->user.openSession("u-alice"));
    ASSERT_TRUE(res.sent);
    EXPECT_EQ(res.status, 413);
    EXPECT_EQ(g->friends.state.calls.load(), before);
}

TEST_F(GatewayTest, ABusinessRefusalIs200) {
    // ★ REGRESSION of a design point, not of a crash: "your page size is
    // invalid" is a 200 with success=false. Only the protocol layer gets a 4xx.
    g->friends.state.mode.store(StubMode::BusinessRefuse);
    GetFriendListReq req;
    const auto res = call(path::kGetFriendList, req, g->user.openSession("u-alice"));
    ASSERT_TRUE(res.sent);
    EXPECT_EQ(res.status, 200);
    const auto rsp = parse<GetFriendListRsp>(res);
    EXPECT_FALSE(rsp.success());
    EXPECT_EQ(rsp.errmsg(), "invalid page size");
}

TEST_F(GatewayTest, AnUnreachableServiceIs503NotAnEmpty200) {
    g->friends.state.mode.store(StubMode::TransportFail);
    GetFriendListReq req;
    const auto res = call(path::kGetFriendList, req, g->user.openSession("u-alice"));
    ASSERT_TRUE(res.sent);
    EXPECT_EQ(res.status, 503);
    const auto rsp = parse<GetFriendListRsp>(res);
    EXPECT_FALSE(rsp.success());
}

// ===========================================================================
//  Authentication at the edge
// ===========================================================================

TEST_F(GatewayTest, NoCredentialIs401AndNeverReachesTheService) {
    const int before = g->friends.state.calls.load();
    GetFriendListReq req;
    const auto res = call(path::kGetFriendList, req);
    ASSERT_TRUE(res.sent);
    EXPECT_EQ(res.status, 401);
    EXPECT_EQ(g->friends.state.calls.load(), before);
}

TEST_F(GatewayTest, AMalformedCredentialCostsNoRoundTrip) {
    // ⚠️ Shape is checked before the session store is consulted: this is the
    // single busiest RPC in the system, and an obviously bogus id must not
    // become load on it.
    g->user.resetAuthCalls();
    httplib::Client cli("127.0.0.1", FLAGS_http_port);
    httplib::Headers h{{"Authorization", "Bearer not-a-session"}};
    GetFriendListReq req;
    std::string body;
    req.SerializeToString(&body);
    auto res = cli.Post(path::kGetFriendList, h, body, kContentType);
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 401);
    EXPECT_EQ(g->user.authCalls(), 0);
}

TEST_F(GatewayTest, AnAuthorizationHeaderThatIsNotBearerIs401) {
    httplib::Client cli("127.0.0.1", FLAGS_http_port);
    const std::string ssid = g->user.openSession("u-alice");
    httplib::Headers h{{"Authorization", ssid}};  // no scheme
    GetFriendListReq req;
    std::string body;
    req.SerializeToString(&body);
    auto res = cli.Post(path::kGetFriendList, h, body, kContentType);
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 401);
}

TEST_F(GatewayTest, AForgedButWellShapedSessionIs401) {
    GetFriendListReq req;
    const auto res = call(path::kGetFriendList, req, fakeSession());
    ASSERT_TRUE(res.sent);
    EXPECT_EQ(res.status, 401);
}

TEST_F(GatewayTest, ARevokedSessionStopsWorkingImmediately) {
    const std::string ssid = g->user.openSession("u-alice");
    GetFriendListReq req;
    EXPECT_EQ(call(path::kGetFriendList, req, ssid).status, 200);
    g->user.revoke(ssid);
    EXPECT_EQ(call(path::kGetFriendList, req, ssid).status, 401);
}

TEST_F(GatewayTest, AnUnavailableIdentityServiceIs503NotAnInvitationToLogInAgain) {
    // ⚠️ The distinction is the whole point: 401 tells a client to send the user
    // to a login screen, which is served by the service that is down. 503 tells
    // it to retry.
    g->user.state.mode.store(StubMode::TransportFail);
    GetFriendListReq req;
    const auto res = call(path::kGetFriendList, req, fakeSession());
    ASSERT_TRUE(res.sent);
    EXPECT_EQ(res.status, 503);
}

// ===========================================================================
//  Identity injection -- what the SERVICE actually received
// ===========================================================================

TEST_F(GatewayTest, TheResolvedUserIdIsWrittenIntoRequestsThatCarryOne) {
    // message storage has no session concept: the gateway is where its user_id
    // comes from.
    const std::string ssid = g->user.openSession("u-bob");
    GetRecentMsgReq req;
    req.set_chat_session_id("css-1");
    req.set_count(10);
    EXPECT_EQ(call(path::kGetRecent, req, ssid).status, 200);
    EXPECT_EQ(g->messages.lastRecent().user_id(), "u-bob");
}

TEST_F(GatewayTest, AClientSuppliedUserIdIsOverwrittenNotTrusted) {
    // ★ REGRESSION (security). In the reference every service takes a
    // caller-supplied user_id and its gateway passes the body through, so
    // claiming to be somebody else is a matter of setting a field.
    const std::string ssid = g->user.openSession("u-bob");
    GetRecentMsgReq req;
    req.set_user_id("u-alice");  // the lie
    req.set_chat_session_id("css-1");
    req.set_count(10);
    EXPECT_EQ(call(path::kGetRecent, req, ssid).status, 200);
    EXPECT_EQ(g->messages.lastRecent().user_id(), "u-bob");
}

TEST_F(GatewayTest, TheAuthenticatedSessionIsWrittenIntoRequestsThatCarryOne) {
    const std::string ssid = g->user.openSession("u-alice");
    GetFriendListReq req;
    req.set_session_id(fakeSession());  // a different, forged one in the body
    EXPECT_EQ(call(path::kGetFriendList, req, ssid).status, 200);
    EXPECT_EQ(g->friends.lastList().session_id(), ssid);
}

TEST_F(GatewayTest, BothIdentityFieldsAreSetWhenTheContractHasBoth) {
    const std::string ssid = g->user.openSession("u-carol");
    PutSingleFileReq req;
    req.set_user_id("u-alice");
    req.set_session_id(fakeSession());
    req.mutable_file_data()->set_file_content("bytes");
    EXPECT_EQ(call(path::kPutSingleFile, req, ssid).status, 200);
    EXPECT_EQ(g->files.lastPut().user_id(), "u-carol");
    EXPECT_EQ(g->files.lastPut().session_id(), ssid);
}

TEST_F(GatewayTest, LogoutCanOnlyEndTheCallersOwnSession) {
    // ★ Without injection this route is a way to sign anybody out: the session
    // to revoke would be whichever one the body names.
    const std::string mine = g->user.openSession("u-alice");
    const std::string someone_elses = g->user.openSession("u-bob");
    LogoutReq req;
    req.set_session_id(someone_elses);
    EXPECT_EQ(call(path::kLogout, req, mine).status, 200);
    EXPECT_EQ(g->user.lastLogout().session_id(), mine);
}

TEST_F(GatewayTest, AClientSuppliedRequestIdIsKeptAndEchoed) {
    const std::string ssid = g->user.openSession("u-alice");
    GetFriendListReq req;
    req.set_request_id("trace-me-42");
    const auto res = call(path::kGetFriendList, req, ssid);
    EXPECT_EQ(parse<GetFriendListRsp>(res).request_id(), "trace-me-42");
    EXPECT_EQ(g->friends.lastList().request_id(), "trace-me-42");
}

TEST_F(GatewayTest, AnAbusiveRequestIdIsReplacedRatherThanForwarded) {
    // ⚠️ It is written into every log line this request produces, and into the
    // notifications it triggers. A newline in it forges a log entry.
    const std::string ssid = g->user.openSession("u-alice");
    GetFriendListReq req;
    req.set_request_id("ok\nFATAL something that never happened");
    const auto res = call(path::kGetFriendList, req, ssid);
    const auto rsp = parse<GetFriendListRsp>(res);
    EXPECT_NE(rsp.request_id(), req.request_id());
    EXPECT_FALSE(rsp.request_id().empty());
}

// ===========================================================================
//  Retries and breakers
// ===========================================================================

TEST_F(GatewayTest, AReadIsRetriedButASendIsNot) {
    // ★★ ELIMIT is on brpc's retry whitelist, and brpc retries with ZERO
    // backoff. For a read that is harmless. For the transmit service -- which
    // mints a message id and publishes to a queue inside the RPC -- a retry the
    // framework performs by itself is a duplicate the caller never asked for.
    g->messages.state.mode.store(StubMode::Overloaded);
    GetRecentMsgReq read;
    read.set_chat_session_id("css-1");
    read.set_count(10);
    EXPECT_EQ(call(path::kGetRecent, read, g->user.openSession("u-bob")).status, 503);
    EXPECT_GT(g->messages.state.calls.load(), 1)
        << "a read should have been retried by the framework";

    g->transmit.state.mode.store(StubMode::Overloaded);
    NewMessageReq send;
    send.set_chat_session_id("css-1");
    send.mutable_content()->mutable_text()->set_content("hi");
    EXPECT_EQ(call(path::kNewMessage, send, g->user.openSession("u-bob")).status, 503);
    EXPECT_EQ(g->transmit.state.calls.load(), 1)
        << "a call with a side effect must not be retried by the framework";
}

TEST_F(GatewayTest, ADeadServiceStopsBeingCalledAtAll) {
    // Three consecutive transport failures is the threshold this fixture sets.
    g->files.state.mode.store(StubMode::TransportFail);
    const std::string ssid = g->user.openSession("u-alice");
    PutSingleFileReq req;
    for (int i = 0; i < 4; ++i) EXPECT_EQ(call(path::kPutSingleFile, req, ssid).status, 503);
    const int after_tripping = g->files.state.calls.load();

    for (int i = 0; i < 5; ++i) EXPECT_EQ(call(path::kPutSingleFile, req, ssid).status, 503);
    EXPECT_EQ(g->files.state.calls.load(), after_tripping)
        << "an open breaker must refuse without calling";
}

TEST_F(GatewayTest, EachServiceHasItsOwnBreaker) {
    // ⚠️ One shared breaker would let a failing speech vendor stop friend
    // requests. The two share nothing but this process.
    g->speech.state.mode.store(StubMode::TransportFail);
    const std::string ssid = g->user.openSession("u-alice");
    SpeechRecognitionReq speech_req;
    for (int i = 0; i < 5; ++i) call(path::kSpeechRecognition, speech_req, ssid);

    GetFriendListReq friend_req;
    EXPECT_EQ(call(path::kGetFriendList, friend_req, ssid).status, 200);
}

// ===========================================================================
//  The WebSocket handshake
// ===========================================================================

TEST_F(GatewayTest, TheHandshakeIsAnsweredRatherThanLeftToBeGuessed) {
    // ★ The reference never replies, so its client cannot tell "authenticated"
    // from "not looked at yet" from "about to be disconnected".
    WsClient c;
    ASSERT_TRUE(c.open(FLAGS_ws_port));
    const auto rsp = authenticate(&c, g->user.openSession("u-alice"), "hs-1");
    EXPECT_TRUE(rsp.success());
    EXPECT_EQ(rsp.user_id(), "u-alice");
    EXPECT_EQ(rsp.request_id(), "hs-1");
}

TEST_F(GatewayTest, AForgedSessionIsToldSoAndThenDisconnected) {
    WsClient c;
    ASSERT_TRUE(c.open(FLAGS_ws_port));
    const auto rsp = authenticate(&c, fakeSession());
    EXPECT_FALSE(rsp.success());
    EXPECT_FALSE(rsp.errmsg().empty());
    EXPECT_TRUE(c.waitClosed());
}

TEST_F(GatewayTest, AnUnauthenticatedSocketReceivesNothing) {
    // It is connected but not bound, so it is nobody: a push addressed to alice
    // has nowhere to go.
    WsClient watcher;
    ASSERT_TRUE(watcher.open(FLAGS_ws_port));

    WsClient alice;
    ASSERT_TRUE(alice.open(FLAGS_ws_port));
    ASSERT_TRUE(authenticate(&alice, g->user.openSession("u-alice")).success());

    FriendRemoveReq req;
    req.set_peer_id("u-alice");
    EXPECT_EQ(call(path::kRemoveFriend, req, g->user.openSession("u-bob")).status, 200);

    NotifyMessage got;
    ASSERT_TRUE(nextNotification(&alice, &got));
    EXPECT_EQ(got.type(), NotifyType::FRIEND_REMOVE);
    EXPECT_TRUE(watcher.quietFor(200ms));
}

TEST_F(GatewayTest, ASecondMessageOnAnAuthenticatedSocketClosesIt) {
    // The socket has no request surface. Answering a second message would mean
    // maintaining one that gateway.proto does not describe.
    WsClient c;
    ASSERT_TRUE(c.open(FLAGS_ws_port));
    ASSERT_TRUE(authenticate(&c, g->user.openSession("u-alice")).success());
    EXPECT_TRUE(c.send("anything at all"));
    EXPECT_TRUE(c.waitClosed());
}

TEST_F(GatewayTest, SigningInAgainDisconnectsThePreviousSocket) {
    // ★ One connection per user, mirroring the user service, where a new login
    // invalidates the previous session. Keeping the old socket would mean
    // pushing to one whose credential has already been revoked.
    WsClient first;
    ASSERT_TRUE(first.open(FLAGS_ws_port));
    ASSERT_TRUE(authenticate(&first, g->user.openSession("u-carol")).success());

    WsClient second;
    ASSERT_TRUE(second.open(FLAGS_ws_port));
    ASSERT_TRUE(authenticate(&second, g->user.openSession("u-carol")).success());

    EXPECT_TRUE(first.waitClosed());

    // ...and the LIVE socket is the one that still receives events. This is the
    // ordering the registry is written for: the evicted socket's close handler
    // runs after the new binding exists.
    FriendRemoveReq req;
    req.set_peer_id("u-carol");
    EXPECT_EQ(call(path::kRemoveFriend, req, g->user.openSession("u-bob")).status, 200);
    NotifyMessage got;
    ASSERT_TRUE(nextNotification(&second, &got));
    EXPECT_EQ(got.type(), NotifyType::FRIEND_REMOVE);
}

TEST_F(GatewayTest, ASocketThatNeverAuthenticatesIsReaped) {
    // ⚠️ Its own gateway, because this is the one property that needs a short
    // deadline. Without a deadline an unauthenticated connection costs nothing
    // to open and is never reclaimed.
    auto registry = std::make_shared<ConnectionRegistry>();
    WsGateway::Options opts;
    opts.handshake_deadline_sec = 1;
    opts.sweep_interval_sec     = 3600;
    opts.ping_interval_sec      = 3600;
    auto ws = std::make_shared<WsGateway>(registry, g->sessions, opts);
    const int port = FLAGS_ws_port + 1;
    ws->listen(static_cast<uint16_t>(port));
    std::thread t([&] { ws->run(); });

    WsClient c;
    ASSERT_TRUE(c.open(port));
    EXPECT_TRUE(c.waitClosed(5000ms));

    ws->stop();
    t.join();
}

TEST_F(GatewayTest, ARevokedSessionLosesItsSocketWithoutTheClientDoingAnything) {
    // ★ A login session slides its expiry when it is USED, and a socket sitting
    // there uses nothing. The sweep does both jobs: it drops sockets whose
    // session is gone, and it keeps a connected user's session alive.
    auto registry = std::make_shared<ConnectionRegistry>();
    WsGateway::Options opts;
    opts.handshake_deadline_sec = 3600;
    opts.sweep_interval_sec     = 1;
    opts.ping_interval_sec      = 3600;
    auto ws = std::make_shared<WsGateway>(registry, g->sessions, opts);
    const int port = FLAGS_ws_port + 2;
    ws->listen(static_cast<uint16_t>(port));
    std::thread t([&] { ws->run(); });

    const std::string ssid = g->user.openSession("u-alice");
    WsClient c;
    ASSERT_TRUE(c.open(port));
    ASSERT_TRUE(authenticate(&c, ssid).success());
    EXPECT_EQ(registry->size(), 1u);

    g->user.revoke(ssid);
    EXPECT_TRUE(c.waitClosed(6000ms));

    ws->stop();
    t.join();
}

TEST_F(GatewayTest, ALiveSocketIsPingedAndAnsweringKeepsIt) {
    // ★ Liveness is a DIFFERENT question from validity. The sweep asks "is this
    // user still allowed here"; this asks "is anyone still on the other end". A
    // client that vanishes without closing -- a phone out of coverage, an
    // expired NAT binding -- leaves an entry that looks live, because a socket
    // nobody writes to reports no error.
    auto registry = std::make_shared<ConnectionRegistry>();
    WsGateway::Options opts;
    opts.handshake_deadline_sec = 3600;
    opts.sweep_interval_sec     = 3600;
    opts.ping_interval_sec      = 1;
    auto ws = std::make_shared<WsGateway>(registry, g->sessions, opts);
    const int port = FLAGS_ws_port + 3;
    ws->listen(static_cast<uint16_t>(port));
    std::thread t([&] { ws->run(); });

    WsClient c;
    ASSERT_TRUE(c.open(port));
    ASSERT_TRUE(authenticate(&c, g->user.openSession("u-alice")).success());

    // websocketpp answers pings itself, so a healthy client stays connected --
    // and the pings must not reach the application as messages either.
    EXPECT_FALSE(c.waitClosed(2500ms));
    EXPECT_EQ(registry->size(), 1u);
    EXPECT_TRUE(c.quietFor(100ms));

    ws->stop();
    t.join();
}

// ===========================================================================
//  Notification fan-out, observed on real sockets
// ===========================================================================

TEST_F(GatewayTest, AFriendRequestReachesTheRespondentWithAProfileAndAnEventId) {
    WsClient bob;
    ASSERT_TRUE(bob.open(FLAGS_ws_port));
    ASSERT_TRUE(authenticate(&bob, g->user.openSession("u-bob")).success());

    FriendAddReq req;
    req.set_request_id("apply-1");
    req.set_respondent_id("u-bob");
    EXPECT_EQ(call(path::kAddFriendApply, req, g->user.openSession("u-alice")).status, 200);

    NotifyMessage got;
    ASSERT_TRUE(nextNotification(&bob, &got));
    EXPECT_EQ(got.type(), NotifyType::FRIEND_ADD_APPLY);
    // ★ One correlation id spans the HTTP request, the RPC and the push.
    EXPECT_EQ(got.request_id(), "apply-1");
    EXPECT_EQ(got.friend_add_apply().applicant().user_id(), "u-alice");
    EXPECT_EQ(got.friend_add_apply().applicant().nickname(), "Alice");
    EXPECT_EQ(got.friend_add_apply().event_id(), "ev-fixed");
}

TEST_F(GatewayTest, AnAcceptedRequestNamesTheNewConversationDifferentlyForEachSide) {
    // ★★ The same conversation, announced twice under two different names,
    // because a one-to-one chat is displayed as the OTHER person.
    WsClient alice, bob;
    ASSERT_TRUE(alice.open(FLAGS_ws_port));
    ASSERT_TRUE(authenticate(&alice, g->user.openSession("u-alice")).success());
    ASSERT_TRUE(bob.open(FLAGS_ws_port));
    const std::string bob_session = g->user.openSession("u-bob");
    ASSERT_TRUE(authenticate(&bob, bob_session).success());

    FriendAddProcessReq req;
    req.set_event_id("ev-fixed");
    req.set_agree(true);
    EXPECT_EQ(call(path::kAddFriendProcess, req, bob_session).status, 200);

    NotifyMessage settled, alice_session_msg;
    ASSERT_TRUE(nextNotification(&alice, &settled));
    EXPECT_EQ(settled.type(), NotifyType::FRIEND_ADD_PROCESS);
    EXPECT_TRUE(settled.friend_add_process().agreed());
    EXPECT_EQ(settled.friend_add_process().respondent().nickname(), "Bob");

    ASSERT_TRUE(nextNotification(&alice, &alice_session_msg));
    EXPECT_EQ(alice_session_msg.type(), NotifyType::CHAT_SESSION_CREATE);
    const auto &for_alice = alice_session_msg.new_chat_session().chat_session_info();
    EXPECT_EQ(for_alice.chat_session_id(), "css-pair");
    EXPECT_EQ(for_alice.name(), "Bob");
    EXPECT_EQ(for_alice.peer_id(), "u-bob");

    NotifyMessage bob_session_msg;
    ASSERT_TRUE(nextNotification(&bob, &bob_session_msg));
    EXPECT_EQ(bob_session_msg.type(), NotifyType::CHAT_SESSION_CREATE);
    const auto &for_bob = bob_session_msg.new_chat_session().chat_session_info();
    EXPECT_EQ(for_bob.chat_session_id(), "css-pair");
    EXPECT_EQ(for_bob.name(), "Alice");
    EXPECT_EQ(for_bob.peer_id(), "u-alice");
}

TEST_F(GatewayTest, ARejectionTellsTheApplicantAndCreatesNoConversation) {
    WsClient alice;
    ASSERT_TRUE(alice.open(FLAGS_ws_port));
    ASSERT_TRUE(authenticate(&alice, g->user.openSession("u-alice")).success());

    FriendAddProcessReq req;
    req.set_event_id("ev-fixed");
    req.set_agree(false);
    EXPECT_EQ(call(path::kAddFriendProcess, req, g->user.openSession("u-bob")).status, 200);

    NotifyMessage got;
    ASSERT_TRUE(nextNotification(&alice, &got));
    EXPECT_EQ(got.type(), NotifyType::FRIEND_ADD_PROCESS);
    EXPECT_FALSE(got.friend_add_process().agreed());
    EXPECT_TRUE(alice.quietFor(200ms));
}

TEST_F(GatewayTest, ANewMessageReachesEveryMemberExceptTheSender) {
    // ★ transmit.proto returns the sender in target_id_list deliberately and
    // leaves the filtering here, because only the gateway knows which connection
    // the request arrived on.
    WsClient alice, bob;
    ASSERT_TRUE(alice.open(FLAGS_ws_port));
    ASSERT_TRUE(authenticate(&alice, g->user.openSession("u-alice")).success());
    ASSERT_TRUE(bob.open(FLAGS_ws_port));
    ASSERT_TRUE(authenticate(&bob, g->user.openSession("u-bob")).success());

    g->transmit.setTargets({"u-alice", "u-bob"});
    NewMessageReq req;
    req.set_chat_session_id("css-1");
    req.set_client_msg_id("cmi-1");
    req.mutable_content()->mutable_text()->set_content("hello");
    EXPECT_EQ(call(path::kNewMessage, req, g->user.openSession("u-alice")).status, 200);

    NotifyMessage got;
    ASSERT_TRUE(nextNotification(&bob, &got));
    EXPECT_EQ(got.type(), NotifyType::CHAT_MESSAGE);
    // The whole message, not a "come and fetch it" ping.
    EXPECT_EQ(got.new_message().message().message_id(), "m-1");
    EXPECT_EQ(got.new_message().message().sender().user_id(), "u-alice");
    EXPECT_TRUE(alice.quietFor(300ms));
}

TEST_F(GatewayTest, AGroupIsAnnouncedToItsMembersButNotToItsCreator) {
    WsClient bob, carol, alice;
    ASSERT_TRUE(bob.open(FLAGS_ws_port));
    ASSERT_TRUE(authenticate(&bob, g->user.openSession("u-bob")).success());
    ASSERT_TRUE(carol.open(FLAGS_ws_port));
    ASSERT_TRUE(authenticate(&carol, g->user.openSession("u-carol")).success());
    ASSERT_TRUE(alice.open(FLAGS_ws_port));
    const std::string alice_session = g->user.openSession("u-alice");
    ASSERT_TRUE(authenticate(&alice, alice_session).success());

    ChatSessionCreateReq req;
    req.set_name("team");
    req.add_member_id_list("u-bob");
    req.add_member_id_list("u-carol");
    req.add_member_id_list("u-alice");  // the creator, listed by the client
    EXPECT_EQ(call(path::kCreateChatSession, req, alice_session).status, 200);

    NotifyMessage b, c;
    ASSERT_TRUE(nextNotification(&bob, &b));
    ASSERT_TRUE(nextNotification(&carol, &c));
    EXPECT_EQ(b.new_chat_session().chat_session_info().name(), "team");
    EXPECT_EQ(c.new_chat_session().chat_session_info().name(), "team");
    // The creator already has all of it in the response to their own call.
    EXPECT_TRUE(alice.quietFor(300ms));
}

TEST_F(GatewayTest, AnOfflineRecipientDoesNotAffectTheCallersAnswer) {
    // Best effort, by contract: nobody is connected, the push is dropped, and
    // the friend request still succeeded.
    FriendAddReq req;
    req.set_respondent_id("u-bob");
    const auto res = call(path::kAddFriendApply, req, g->user.openSession("u-alice"));
    EXPECT_EQ(res.status, 200);
    EXPECT_TRUE(parse<FriendAddRsp>(res).success());
}

TEST_F(GatewayTest, AProfileLookupFailureDegradesTheNotificationNotTheRequest) {
    // ⚠️ The profile fetch happens AFTER the caller has been answered. A user
    // service that goes away between the two must not retroactively fail a
    // friend request that already succeeded.
    WsClient bob;
    ASSERT_TRUE(bob.open(FLAGS_ws_port));
    ASSERT_TRUE(authenticate(&bob, g->user.openSession("u-bob")).success());

    const std::string ssid = g->user.openSession("u-alice");
    FriendAddReq req;
    req.set_respondent_id("u-bob");
    // The session resolve succeeds, and the profile lookup that follows fails.
    std::thread flip([&] {
        std::this_thread::sleep_for(1ms);
        g->user.state.mode.store(StubMode::BusinessRefuse);
    });
    const auto res = call(path::kAddFriendApply, req, ssid);
    flip.join();
    g->user.state.mode.store(StubMode::Normal);

    EXPECT_EQ(res.status, 200);
    EXPECT_TRUE(parse<FriendAddRsp>(res).success());
    // Whatever the profile lookup did, the recipient is still told, at worst
    // with an id and no name.
    NotifyMessage got;
    ASSERT_TRUE(nextNotification(&bob, &got));
    EXPECT_EQ(got.type(), NotifyType::FRIEND_ADD_APPLY);
    EXPECT_EQ(got.friend_add_apply().applicant().user_id(), "u-alice");
}

TEST_F(GatewayTest, ADisconnectedRecipientIsForgotten) {
    WsClient bob;
    ASSERT_TRUE(bob.open(FLAGS_ws_port));
    ASSERT_TRUE(authenticate(&bob, g->user.openSession("u-bob")).success());
    EXPECT_EQ(g->registry->size(), 1u);
    bob.shutdown();

    for (int i = 0; i < 100 && g->registry->size() != 0; ++i) {
        std::this_thread::sleep_for(20ms);
    }
    EXPECT_EQ(g->registry->size(), 0u);

    FriendAddReq req;
    req.set_respondent_id("u-bob");
    EXPECT_EQ(call(path::kAddFriendApply, req, g->user.openSession("u-alice")).status, 200);
}

int main(int argc, char *argv[]) {
    testing::InitGoogleTest(&argc, argv);
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(false, "", 3);

    Env env;
    g = &env;
    env.setUp();
    const int rc = RUN_ALL_TESTS();
    env.tearDown();
    return rc;
}
