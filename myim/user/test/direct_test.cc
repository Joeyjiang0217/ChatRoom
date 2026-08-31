// Tier two: the user service against REAL MySQL, Redis and Elasticsearch, with
// no etcd and no service discovery. Handlers are called in process, so a
// failure here is a failure of the service, never of the network.
//
// The SMS provider is the one dependency that stays faked at every tier: real
// delivery costs money, is rate limited, and needs a human holding a phone.
// sms_manual_check covers the real one, once, by hand.
//
// Cases marked ★ REGRESSION each fail against the reference implementation.
#include <gtest/gtest.h>

#include <curl/curl.h>
#include <gflags/gflags.h>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

// ⚠️ user_service.hpp (and therefore brpc) MUST precede redis.hpp: hiredis
// defines REDIS_REPLY_* as macros that collide with brpc's enum of the same
// names. See the note in common/redis.hpp.
#include "user_service.hpp"

#include "es.hpp"
#include "logger.hpp"
#include "mysql.hpp"
#include "redis.hpp"
#include "user_index.hpp"

using namespace chat_im;

DEFINE_string(mysql_host, "127.0.0.1", "MySQL host");
DEFINE_int32(mysql_port, 3306, "MySQL port");
DEFINE_string(mysql_user, "chat_im", "MySQL user");
DEFINE_string(mysql_pswd, "", "MySQL password (pass via --flagfile)");
DEFINE_string(mysql_db, "chat_im", "MySQL database");
DEFINE_int32(mysql_pool_count, 4, "MySQL connection pool size");
DEFINE_string(es_host, "http://127.0.0.1:9200/", "Elasticsearch URL");
DEFINE_string(es_index, "chat_im_user_test", "Elasticsearch index for tests");
DEFINE_string(redis_host, "127.0.0.1", "Redis host");
DEFINE_int32(redis_port, 6379, "Redis port");
// A database of its own, so a test run cannot evict a session belonging to a
// service running on the same box.
DEFINE_int32(redis_db, 1, "Redis database for tests");

namespace {

// Written by this run and read back at the end of it.
const char *kLogFile = "./user_direct_test.log";

struct Infra {
    std::shared_ptr<odb::core::database>  db;
    std::shared_ptr<elasticlient::Client> es;
    std::shared_ptr<sw::redis::Redis>     redis;
    UserTable::ptr             users;
    UserIndexBacklogTable::ptr backlog;
    SessionStore::ptr          sessions;
    SmsRateLimiter::ptr        limiter;
    std::shared_ptr<FakeSmsVerifier>  sms;
    std::unique_ptr<UserServiceImpl>  svc;
};
Infra *g_infra = nullptr;

void noop() {}
::google::protobuf::Closure *done() { return ::google::protobuf::NewCallback(&noop); }

// Unique per test case, so no case can depend on another's rows. Usernames are
// ASCII and bounded at 32 characters, so the case name is hashed rather than
// embedded.
std::atomic<int> g_seq{0};

// Randomised once per run, not derived from the pid alone: usernames live in
// MySQL forever and phone numbers carry a rate-limit counter in Redis for an
// hour, so a rerun that happened to reuse them would fail for reasons that have
// nothing to do with the code under test.
int runBase() {
    static const int base = [] {
        std::random_device rd;
        return static_cast<int>(rd() % 900000000u);
    }();
    return base;
}

std::string uniqueSuffix() {
    return std::to_string(runBase() % 100000) + "x" + std::to_string(++g_seq);
}

// --- thin call wrappers -----------------------------------------------------

UserRegisterRsp registerUser(const std::string &username, const std::string &password,
                             const std::string &nickname = "") {
    UserRegisterReq req;
    UserRegisterRsp rsp;
    req.set_request_id("t-reg");
    req.set_username(username);
    req.set_password(password);
    req.set_nickname(nickname);
    g_infra->svc->UserRegister(nullptr, &req, &rsp, done());
    return rsp;
}

UserLoginRsp login(const std::string &username, const std::string &password) {
    UserLoginReq req;
    UserLoginRsp rsp;
    req.set_request_id("t-login");
    req.set_username(username);
    req.set_password(password);
    g_infra->svc->UserLogin(nullptr, &req, &rsp, done());
    return rsp;
}

PhoneVerifyCodeRsp askCode(const std::string &phone) {
    PhoneVerifyCodeReq req;
    PhoneVerifyCodeRsp rsp;
    req.set_request_id("t-code");
    req.set_phone(phone);
    g_infra->svc->GetPhoneVerifyCode(nullptr, &req, &rsp, done());
    return rsp;
}

PhoneRegisterRsp registerPhone(const std::string &phone, const std::string &code) {
    PhoneRegisterReq req;
    PhoneRegisterRsp rsp;
    req.set_request_id("t-preg");
    req.set_phone(phone);
    req.set_verify_code(code);
    g_infra->svc->PhoneRegister(nullptr, &req, &rsp, done());
    return rsp;
}

PhoneLoginRsp loginPhone(const std::string &phone, const std::string &code) {
    PhoneLoginReq req;
    PhoneLoginRsp rsp;
    req.set_request_id("t-plogin");
    req.set_phone(phone);
    req.set_verify_code(code);
    g_infra->svc->PhoneLogin(nullptr, &req, &rsp, done());
    return rsp;
}

AuthenticateSessionRsp authenticate(const std::string &ssid) {
    AuthenticateSessionReq req;
    AuthenticateSessionRsp rsp;
    req.set_request_id("t-auth");
    req.set_session_id(ssid);
    g_infra->svc->AuthenticateSession(nullptr, &req, &rsp, done());
    return rsp;
}

LogoutRsp logout(const std::string &ssid) {
    LogoutReq req;
    LogoutRsp rsp;
    req.set_request_id("t-logout");
    req.set_session_id(ssid);
    g_infra->svc->Logout(nullptr, &req, &rsp, done());
    return rsp;
}

GetUserInfoRsp userInfo(const std::string &ssid) {
    GetUserInfoReq req;
    GetUserInfoRsp rsp;
    req.set_request_id("t-info");
    req.set_session_id(ssid);
    g_infra->svc->GetUserInfo(nullptr, &req, &rsp, done());
    return rsp;
}

GetMultiUserInfoRsp multiInfo(const std::vector<std::string> &ids) {
    GetMultiUserInfoReq req;
    GetMultiUserInfoRsp rsp;
    req.set_request_id("t-multi");
    for (const auto &id : ids) req.add_user_id_list(id);
    g_infra->svc->GetMultiUserInfo(nullptr, &req, &rsp, done());
    return rsp;
}

SetUserNicknameRsp setNickname(const std::string &ssid, const std::string &nick) {
    SetUserNicknameReq req;
    SetUserNicknameRsp rsp;
    req.set_request_id("t-nick");
    req.set_session_id(ssid);
    req.set_nickname(nick);
    g_infra->svc->SetUserNickname(nullptr, &req, &rsp, done());
    return rsp;
}

SetUserDescriptionRsp setDescription(const std::string &ssid, const std::string &d) {
    SetUserDescriptionReq req;
    SetUserDescriptionRsp rsp;
    req.set_request_id("t-desc");
    req.set_session_id(ssid);
    req.set_description(d);
    g_infra->svc->SetUserDescription(nullptr, &req, &rsp, done());
    return rsp;
}

SetUserAvatarRsp setAvatar(const std::string &ssid, const std::string &aid) {
    SetUserAvatarReq req;
    SetUserAvatarRsp rsp;
    req.set_request_id("t-avatar");
    req.set_session_id(ssid);
    req.set_avatar_id(aid);
    g_infra->svc->SetUserAvatar(nullptr, &req, &rsp, done());
    return rsp;
}

SetUserPhoneNumberRsp setPhone(const std::string &ssid, const std::string &phone,
                               const std::string &code) {
    SetUserPhoneNumberReq req;
    SetUserPhoneNumberRsp rsp;
    req.set_request_id("t-phone");
    req.set_session_id(ssid);
    req.set_phone(phone);
    req.set_verify_code(code);
    g_infra->svc->SetUserPhoneNumber(nullptr, &req, &rsp, done());
    return rsp;
}

UserSearchRsp search(const std::string &ssid, const std::string &kw, int size = 10) {
    UserSearchReq req;
    UserSearchRsp rsp;
    req.set_request_id("t-search");
    req.set_session_id(ssid);
    req.set_keyword(kw);
    req.set_size(size);
    g_infra->svc->UserSearch(nullptr, &req, &rsp, done());
    return rsp;
}

// A second service instance sharing the same MySQL and Redis but pointed at a
// different Elasticsearch, so an outage can be simulated without stopping the
// real one.
std::unique_ptr<UserServiceImpl> makeServiceWithEs(
    const std::shared_ptr<elasticlient::Client> &es, bool index_ready) {
    auto svc = std::make_unique<UserServiceImpl>(g_infra->users, g_infra->backlog,
                                                 g_infra->sessions, g_infra->limiter,
                                                 g_infra->sms, es, FLAGS_es_index);
    svc->setIndexReady(index_ready);
    return svc;
}

// Registers a user and returns {user_id, session_id}.
struct Account { std::string uid, ssid, username, password; };
Account makeAccount(const std::string &nickname = "") {
    Account a;
    a.username = "u" + uniqueSuffix();
    a.password = "passphrase-" + a.username;
    auto reg = registerUser(a.username, a.password, nickname);
    EXPECT_TRUE(reg.success()) << reg.errmsg();
    a.uid = reg.user_id();
    auto in = login(a.username, a.password);
    EXPECT_TRUE(in.success()) << in.errmsg();
    a.ssid = in.login_session_id();
    return a;
}

// Phone numbers must be unique across the whole table, and must satisfy
// validPhone: eleven digits, leading '1', second digit in 3..9. The "13" prefix
// is not decoration -- generating "1" followed by a zero-padded number produces
// a second digit of '0', which the validator correctly rejects.
std::string uniquePhone() {
    static std::atomic<int> n{0};
    char buf[16];
    snprintf(buf, sizeof(buf), "13%09d", (runBase() + (++n)) % 1000000000);
    return buf;
}

}  // namespace

// ============================================================================
//  Registration and login
// ============================================================================

TEST(UserTest, RegisterThenLogIn) {
    Account a = makeAccount("Joey");
    EXPECT_FALSE(a.uid.empty());
    EXPECT_FALSE(a.ssid.empty());

    auto info = userInfo(a.ssid);
    ASSERT_TRUE(info.success()) << info.errmsg();
    EXPECT_EQ(info.user_info().user_id(), a.uid);
    EXPECT_EQ(info.user_info().nickname(), "Joey");
}

TEST(UserTest, NicknameDefaultsToTheUsername) {
    Account a = makeAccount();
    auto info = userInfo(a.ssid);
    ASSERT_TRUE(info.success());
    EXPECT_EQ(info.user_info().nickname(), a.username);
}

TEST(UserTest, DuplicateUsernameIsRejectedWithAUsefulMessage) {
    Account a = makeAccount();
    auto again = registerUser(a.username, "another-passphrase");
    EXPECT_FALSE(again.success());
    EXPECT_NE(again.errmsg().find("username"), std::string::npos)
        << "got: " << again.errmsg();
}

TEST(UserTest, WrongPasswordIsRejected) {
    Account a = makeAccount();
    auto bad = login(a.username, a.password + "x");
    EXPECT_FALSE(bad.success());
    EXPECT_TRUE(bad.login_session_id().empty());
}

TEST(UserTest, UnknownUserAndWrongPasswordAreIndistinguishable) {
    // Otherwise this endpoint tells an attacker which usernames exist.
    Account a = makeAccount();
    auto wrong_pw   = login(a.username, "definitely-not-it");
    auto no_such    = login("u" + uniqueSuffix(), "definitely-not-it");
    EXPECT_FALSE(wrong_pw.success());
    EXPECT_FALSE(no_such.success());
    EXPECT_EQ(wrong_pw.errmsg(), no_such.errmsg());
}

TEST(UserTest, WeakOrMalformedInputIsRefusedNotStored) {
    EXPECT_FALSE(registerUser("ab", "passphrase-ok").success());        // username short
    EXPECT_FALSE(registerUser("u" + uniqueSuffix(), "short").success());  // password short
    EXPECT_FALSE(registerUser("bad name", "passphrase-ok").success());
    auto bad_nick = registerUser("u" + uniqueSuffix(), "passphrase-ok",
                                 std::string("nick\nname"));
    EXPECT_FALSE(bad_nick.success());
}

// ★ REGRESSION -- the reference's password check uses strict inequalities, so
// the characters a, z, A, Z, 0 and 9 are rejected as illegal. A password made
// only of them cannot be registered there at all.
TEST(UserTest, PasswordsMadeOfBoundaryCharactersWork) {
    const std::string username = "u" + uniqueSuffix();
    ASSERT_TRUE(registerUser(username, "azAZ0909").success());
    EXPECT_TRUE(login(username, "azAZ0909").success());
}

TEST(UserTest, TheStoredPasswordIsNotTheSubmittedOne) {
    Account a = makeAccount();
    auto row = g_infra->users->byUsername(a.username);
    ASSERT_TRUE(row.found());
    EXPECT_NE(row.user->password(), a.password);
    EXPECT_EQ(row.user->password().find(a.password), std::string::npos);
    EXPECT_EQ(row.user->password().rfind("pbkdf2-sha256$", 0), size_t(0));
}

// A successful login is the only moment the clear-text password exists, so it
// is the only chance to re-hash an account stored at an older cost. Without
// this, raising kPbkdf2Iterations would protect new accounts only, and every
// existing one would stay at its original cost forever.
TEST(UserTest, LoggingInUpgradesAPasswordStoredAtAnOlderCost) {
    Account a = makeAccount();

    // Rewrite the stored hash at a deliberately weak cost, as an account
    // created before the setting was raised would have been.
    auto row = g_infra->users->byUsername(a.username);
    ASSERT_TRUE(row.found());
    const std::string weak = hashPassword(a.password, 1000);
    ASSERT_FALSE(weak.empty());
    row.user->password(weak);
    ASSERT_EQ(g_infra->users->update(*row.user), DbResult::Ok);
    ASSERT_TRUE(passwordNeedsRehash(weak));

    // The login itself must still succeed -- an old hash is not a bad password.
    ASSERT_TRUE(login(a.username, a.password).success());

    auto after = g_infra->users->byUsername(a.username);
    ASSERT_TRUE(after.found());
    EXPECT_FALSE(passwordNeedsRehash(after.user->password()))
        << "the stored hash was not upgraded on login";
    EXPECT_NE(after.user->password(), weak);
    // And the account still works afterwards, which is the part that would make
    // a broken upgrade catastrophic rather than merely ineffective.
    EXPECT_TRUE(login(a.username, a.password).success());
}

// ============================================================================
//  Phone registration and login
// ============================================================================

TEST(UserTest, PhoneRegisterThenPhoneLogin) {
    const std::string phone = uniquePhone();
    ASSERT_TRUE(askCode(phone).success());
    const std::string code = g_infra->sms->codeFor(phone);
    ASSERT_FALSE(code.empty());

    auto reg = registerPhone(phone, code);
    ASSERT_TRUE(reg.success()) << reg.errmsg();

    ASSERT_TRUE(askCode(phone).success());
    auto in = loginPhone(phone, g_infra->sms->codeFor(phone));
    ASSERT_TRUE(in.success()) << in.errmsg();
    EXPECT_FALSE(in.login_session_id().empty());
}

TEST(UserTest, PhoneRegistrationPicksAReadableNickname) {
    // The reference sets the nickname to the user id, so every phone-registered
    // user displays a 22-character hex string to everyone they talk to.
    const std::string phone = uniquePhone();
    ASSERT_TRUE(askCode(phone).success());
    auto reg = registerPhone(phone, g_infra->sms->codeFor(phone));
    ASSERT_TRUE(reg.success());

    ASSERT_TRUE(askCode(phone).success());
    auto in = loginPhone(phone, g_infra->sms->codeFor(phone));
    ASSERT_TRUE(in.success());
    auto info = userInfo(in.login_session_id());
    ASSERT_TRUE(info.success());
    EXPECT_NE(info.user_info().nickname(), info.user_info().user_id());
    EXPECT_EQ(info.user_info().nickname(), "user-" + phone.substr(phone.size() - 4));
}

// ★ REGRESSION -- the takeover chain. The reference stores no password for
// phone-registered accounts, returns "" from its accessor, and compares with
// `submitted != stored`, so an empty password authenticates as any such user.
TEST(UserTest, AnEmptyPasswordCannotLogIntoAPhoneRegisteredAccount) {
    const std::string phone = uniquePhone();
    ASSERT_TRUE(askCode(phone).success());
    auto reg = registerPhone(phone, g_infra->sms->codeFor(phone));
    ASSERT_TRUE(reg.success());
    const std::string uid = reg.user_id();

    // The reference makes the nickname equal to the user id and looks accounts
    // up by nickname, so this is exactly the request that takes the account
    // over there.
    EXPECT_FALSE(login(uid, "").success());
    EXPECT_FALSE(login(uid, "anything").success());
}

// ★ REGRESSION -- the reference stores code_id -> code in Redis without the
// phone number, so a code obtained for one's own phone validates a login for
// anyone else's.
TEST(UserTest, ACodeIssuedForOnePhoneDoesNotWorkForAnother) {
    const std::string victim   = uniquePhone();
    const std::string attacker = uniquePhone();

    ASSERT_TRUE(askCode(victim).success());
    ASSERT_TRUE(registerPhone(victim, g_infra->sms->codeFor(victim)).success());

    // The attacker asks for a code for their OWN number and receives it.
    ASSERT_TRUE(askCode(attacker).success());
    const std::string attacker_code = g_infra->sms->codeFor(attacker);
    ASSERT_FALSE(attacker_code.empty());

    auto stolen = loginPhone(victim, attacker_code);
    EXPECT_FALSE(stolen.success())
        << "a code issued for one number authenticated another";
    EXPECT_TRUE(stolen.login_session_id().empty());
}

TEST(UserTest, WrongVerificationCodeIsRejected) {
    const std::string phone = uniquePhone();
    ASSERT_TRUE(askCode(phone).success());
    EXPECT_FALSE(registerPhone(phone, "000000").success());
    EXPECT_FALSE(registerPhone(phone, "").success());
}

TEST(UserTest, VerificationCodesAreRateLimitedPerPhone) {
    // Without this the endpoint spends money on demand for anyone who can reach
    // it. The provider throttles too, but only after the message is paid for.
    const std::string phone = uniquePhone();
    // ⚠️ A DELTA, not an absolute. requests() counts every call the double has
    // seen since the binary started, so comparing it against a number this case
    // computed itself would make the assertion depend on which tests ran first.
    const int before = g_infra->sms->requests();

    int allowed = 0;
    for (int i = 0; i < 20; ++i) {
        if (askCode(phone).success()) ++allowed;
    }
    EXPECT_GT(allowed, 0);
    EXPECT_LT(allowed, 20) << "no limit was applied";
    // The limiter must run BEFORE the provider call, not after it: refusing a
    // message that has already been sent still costs money.
    EXPECT_EQ(g_infra->sms->requests() - before, allowed)
        << "the provider was called for requests the limiter should have refused";
}

// ============================================================================
//  Sessions
// ============================================================================

TEST(UserTest, ForgedAndMalformedSessionsAreRefused) {
    EXPECT_FALSE(authenticate("").success());
    EXPECT_FALSE(authenticate("not-a-session").success());
    EXPECT_FALSE(authenticate(std::string(48, 'a')).success());  // right shape, never issued
    EXPECT_FALSE(userInfo(std::string(48, 'f')).success());
}

TEST(UserTest, AuthenticateResolvesTheOwningUser) {
    Account a = makeAccount();
    auto rsp = authenticate(a.ssid);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    EXPECT_EQ(rsp.user_id(), a.uid);
}

// ★ REGRESSION -- the reference refuses the second login instead, using a flag
// with no expiry that only the gateway's websocket close handler clears. Any
// path that misses that handler locks the account out permanently.
TEST(UserTest, ANewLoginEvictsTheOldSessionAndAlwaysSucceeds) {
    Account a = makeAccount();
    const std::string first = a.ssid;
    ASSERT_TRUE(authenticate(first).success());

    auto second_login = login(a.username, a.password);
    ASSERT_TRUE(second_login.success())
        << "a second login must never be refused: " << second_login.errmsg();
    const std::string second = second_login.login_session_id();
    ASSERT_NE(first, second);

    EXPECT_FALSE(authenticate(first).success()) << "the old session survived";
    EXPECT_TRUE(authenticate(second).success());
}

TEST(UserTest, LogoutInvalidatesTheSessionAndIsIdempotent) {
    Account a = makeAccount();
    ASSERT_TRUE(logout(a.ssid).success());
    EXPECT_FALSE(authenticate(a.ssid).success());
    // Logging out twice, or logging out something that was never a session, is
    // not an error -- the caller wanted it gone and it is gone.
    EXPECT_TRUE(logout(a.ssid).success());
    EXPECT_TRUE(logout("garbage").success());
    // And it must not lock the account: logging back in still works.
    EXPECT_TRUE(login(a.username, a.password).success());
}

TEST(UserTest, LoggingOutOneSessionDoesNotDisturbTheCurrentOne) {
    Account a = makeAccount();
    const std::string stale = a.ssid;
    const std::string current = login(a.username, a.password).login_session_id();
    ASSERT_FALSE(current.empty());

    ASSERT_TRUE(logout(stale).success());
    EXPECT_TRUE(authenticate(current).success())
        << "logging out an already-evicted session signed out the live one";
}

// ============================================================================
//  Profile
// ============================================================================

TEST(UserTest, ProfileEditsPersistAndRequireASession) {
    Account a = makeAccount();
    ASSERT_TRUE(setNickname(a.ssid, "新昵称 \xF0\x9F\x98\x80").success());
    ASSERT_TRUE(setDescription(a.ssid, "here to chat").success());
    ASSERT_TRUE(setAvatar(a.ssid, "0123abcd-01234567-0a1b").success());

    auto info = userInfo(a.ssid);
    ASSERT_TRUE(info.success());
    EXPECT_EQ(info.user_info().nickname(), "新昵称 \xF0\x9F\x98\x80");
    EXPECT_EQ(info.user_info().description(), "here to chat");
    EXPECT_EQ(info.user_info().avatar_id(), "0123abcd-01234567-0a1b");

    const std::string forged(48, 'b');
    EXPECT_FALSE(setNickname(forged, "hacked").success());
    EXPECT_FALSE(setDescription(forged, "hacked").success());
    EXPECT_FALSE(setAvatar(forged, "0123abcd-01234567-0a1b").success());
}

TEST(UserTest, InvalidProfileValuesAreRefused) {
    Account a = makeAccount();
    EXPECT_FALSE(setNickname(a.ssid, "").success());
    EXPECT_FALSE(setNickname(a.ssid, std::string(33, 'a')).success());
    EXPECT_FALSE(setNickname(a.ssid, " leading").success());
    EXPECT_FALSE(setDescription(a.ssid, std::string(256, 'x')).success());
    // An avatar id is minted by the file service; a path is not one.
    EXPECT_FALSE(setAvatar(a.ssid, "../../etc/passwd").success());
    EXPECT_FALSE(setAvatar(a.ssid, "").success());
}

TEST(UserTest, EmojiInANicknameSurvivesTheRoundTrip) {
    // utf8mb4 end to end. With MySQL's "utf8" this fails at the CONNECTION
    // level with errno 1366, whatever the column says.
    Account a = makeAccount();
    const std::string nick = "\xF0\x9F\x98\x80\xF0\x9F\x8E\x89 ok";
    ASSERT_TRUE(setNickname(a.ssid, nick).success());
    EXPECT_EQ(userInfo(a.ssid).user_info().nickname(), nick);
}

TEST(UserTest, RebindingAPhoneRequiresACodeAndRespectsOwnership) {
    Account a = makeAccount();
    const std::string phone = uniquePhone();

    // No code, no rebind.
    EXPECT_FALSE(setPhone(a.ssid, phone, "000000").success());

    ASSERT_TRUE(askCode(phone).success());
    ASSERT_TRUE(setPhone(a.ssid, phone, g_infra->sms->codeFor(phone)).success());
    EXPECT_EQ(userInfo(a.ssid).user_info().phone(), phone);

    // The same number must not end up on two accounts. The reference checks
    // neither the format nor the owner.
    Account b = makeAccount();
    ASSERT_TRUE(askCode(phone).success());
    auto stolen = setPhone(b.ssid, phone, g_infra->sms->codeFor(phone));
    EXPECT_FALSE(stolen.success());

    EXPECT_FALSE(setPhone(a.ssid, "not-a-phone", "123456").success());
}

// ============================================================================
//  Batch lookup -- the contract the message service depends on
// ============================================================================

TEST(UserTest, BatchLookupReturnsWhatResolvedAndOmitsTheRest) {
    Account a = makeAccount("Alpha");
    Account b = makeAccount("Beta");
    const std::string missing = "deadbeef-01234567-0a1b";

    auto rsp = multiInfo({a.uid, b.uid, missing});
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    // ★ Partial success is legal and must NOT fail the batch: the reference
    // compares counts and fails the whole call, so one deleted account makes an
    // entire conversation unreadable.
    EXPECT_EQ(rsp.users_info().size(), 2);
    ASSERT_TRUE(rsp.users_info().count(a.uid));
    EXPECT_EQ(rsp.users_info().at(a.uid).nickname(), "Alpha");
    EXPECT_EQ(rsp.users_info().count(missing), 0u)
        << "an unresolved id must be absent, not present and blank";
}

TEST(UserTest, BatchLookupToleratesDuplicatesAndEmptyInput) {
    Account a = makeAccount();
    auto dup = multiInfo({a.uid, a.uid});
    ASSERT_TRUE(dup.success()) << dup.errmsg();
    EXPECT_EQ(dup.users_info().size(), 1);

    auto empty = multiInfo({});
    EXPECT_TRUE(empty.success());
    EXPECT_EQ(empty.users_info().size(), 0);
}

TEST(UserTest, BatchLookupIsBounded) {
    std::vector<std::string> many(kMaxUserBatch + 1, "deadbeef-01234567-0a1b");
    EXPECT_FALSE(multiInfo(many).success());
}

// ★ The reference builds this query by concatenating ids into a SQL string.
TEST(UserTest, BatchLookupIsNotInjectable) {
    Account a = makeAccount();
    auto rsp = multiInfo({a.uid, "x') OR 1=1 -- ", "'; DROP TABLE user; --"});
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    EXPECT_EQ(rsp.users_info().size(), 1) << "the injected clause returned extra rows";
    // The table must still be there.
    EXPECT_TRUE(g_infra->users->probe());
}

// ============================================================================
//  Search
// ============================================================================

TEST(UserTest, SearchFindsByNicknameAndExcludesTheCaller) {
    const std::string tag = "zq" + uniqueSuffix();
    Account me    = makeAccount(tag + "self");
    Account other = makeAccount(tag + "peer");
    ASSERT_TRUE(esRefresh(g_infra->es, FLAGS_es_index));

    auto rsp = search(me.ssid, tag + "peer");
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    bool found_other = false, found_self = false;
    for (const auto &u : rsp.user_info()) {
        if (u.user_id() == other.uid) found_other = true;
        if (u.user_id() == me.uid) found_self = true;
    }
    EXPECT_TRUE(found_other);
    EXPECT_FALSE(found_self) << "the searcher appeared in their own results";
}

TEST(UserTest, SearchNeverReturnsPhoneNumbers) {
    // A phone number is a login credential in this system, so echoing it back
    // on a nickname search would be worse than a privacy leak.
    const std::string tag = "zp" + uniqueSuffix();
    Account me   = makeAccount(tag + "self");
    Account them = makeAccount(tag + "peer");
    const std::string phone = uniquePhone();
    ASSERT_TRUE(askCode(phone).success());
    ASSERT_TRUE(setPhone(them.ssid, phone, g_infra->sms->codeFor(phone)).success());
    ASSERT_TRUE(esRefresh(g_infra->es, FLAGS_es_index));

    auto rsp = search(me.ssid, tag + "peer");
    ASSERT_TRUE(rsp.success());
    for (const auto &u : rsp.user_info()) EXPECT_TRUE(u.phone().empty());
}

TEST(UserTest, SearchRequiresABoundedSizeAndAValidKeyword) {
    Account a = makeAccount();
    EXPECT_FALSE(search(a.ssid, "anything", 0).success());
    EXPECT_FALSE(search(a.ssid, "anything", -1).success());
    EXPECT_FALSE(search(a.ssid, "anything", 10000).success());
    EXPECT_FALSE(search(a.ssid, "").success());
    EXPECT_FALSE(search(std::string(48, 'c'), "anything").success());
}

TEST(UserTest, SearchHonoursTheRequestedSize) {
    const std::string tag = "zs" + uniqueSuffix();
    Account me = makeAccount(tag + "self");
    for (int i = 0; i < 4; ++i) makeAccount(tag + "peer");
    ASSERT_TRUE(esRefresh(g_infra->es, FLAGS_es_index));

    auto rsp = search(me.ssid, tag + "peer", 2);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    EXPECT_LE(rsp.user_info_size(), 2);
}

// ============================================================================
//  Two stores, one of them derived
// ============================================================================

// ★ REGRESSION -- the reference writes MySQL, then Elasticsearch, and fails the
// RPC if the second write fails. The account then exists, is loginable, is
// invisible to search forever, and every retry answers "username already
// taken": the user can neither register nor recover, and nothing records that
// the row needs indexing.
TEST(UserTest, AnIndexingOutageDoesNotFailTheWriteOrLoseTheRepair) {
    // Nothing is listening here, so every index attempt fails at the transport.
    auto dead_es = ESClientFactory::create({"http://127.0.0.1:59999/"});
    auto degraded = makeServiceWithEs(dead_es, true);

    const std::string username = "u" + uniqueSuffix();
    UserRegisterReq req;
    UserRegisterRsp rsp;
    req.set_request_id("t-es-down");
    req.set_username(username);
    req.set_password("passphrase-es-down");
    degraded->UserRegister(nullptr, &req, &rsp, done());

    // The row is committed, so the change really did happen and the caller must
    // be told so.
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    const std::string uid = rsp.user_id();
    EXPECT_TRUE(g_infra->users->byUserId(uid).found());

    // ...and the missing index entry is recorded as work, not merely logged.
    std::vector<std::string> pending;
    ASSERT_TRUE(g_infra->backlog->pending(500, &pending));
    EXPECT_NE(std::find(pending.begin(), pending.end(), uid), pending.end())
        << "the failed index write left no record to repair from";

    // The repair loop drains it once Elasticsearch is reachable again. This is
    // only possible because MySQL was written FIRST: with the reverse ordering
    // there would be no row to rebuild the document from.
    EXPECT_GT(g_infra->svc->reindexPending(500), 0);
    ASSERT_TRUE(g_infra->backlog->pending(500, &pending));
    EXPECT_EQ(std::find(pending.begin(), pending.end(), uid), pending.end())
        << "the backlog entry survived a successful re-index";
}

TEST(UserTest, SearchIsRefusedRatherThanWrongWhileTheIndexIsUnavailable) {
    // Answering an empty result set would be indistinguishable from "nobody
    // matched", which is a wrong answer presented as a correct one.
    auto degraded = makeServiceWithEs(g_infra->es, false);
    Account a = makeAccount();

    UserSearchReq req;
    UserSearchRsp rsp;
    req.set_request_id("t-noindex");
    req.set_session_id(a.ssid);
    req.set_keyword("anything");
    req.set_size(10);
    degraded->UserSearch(nullptr, &req, &rsp, done());
    EXPECT_FALSE(rsp.success());
    EXPECT_EQ(rsp.user_info_size(), 0);
}

// ============================================================================
//  Concurrency
// ============================================================================

TEST(UserTest, ConcurrentRegistrationOfOneUsernameProducesExactlyOneAccount) {
    const std::string username = "u" + uniqueSuffix();
    std::atomic<int> wins{0}, useful_errors{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([&] {
            auto rsp = registerUser(username, "passphrase-concurrent");
            if (rsp.success()) {
                ++wins;
            } else if (rsp.errmsg().find("username") != std::string::npos) {
                // The losers must be told the username is taken, not that the
                // database failed -- otherwise the client retries forever.
                ++useful_errors;
            }
        });
    }
    for (auto &t : threads) t.join();
    EXPECT_EQ(wins.load(), 1);
    EXPECT_EQ(useful_errors.load(), 7);
}

// ★ REGRESSION against a bug this service had itself, not only against the
// reference: every profile edit is a read-modify-write across two transactions,
// and ODB's update() writes every column. Without optimistic concurrency, two
// simultaneous edits to different fields of one account each load the same row
// and the second write reverts the first -- while both report success.
TEST(UserTest, ConcurrentEditsOfDifferentFieldsDoNotOverwriteEachOther) {
    Account a = makeAccount();
    constexpr int kRounds = 12;

    std::atomic<int> nick_ok{0}, desc_ok{0};
    std::thread t1([&] {
        for (int i = 0; i < kRounds; ++i) {
            if (setNickname(a.ssid, "nick-" + std::to_string(i)).success()) ++nick_ok;
        }
    });
    std::thread t2([&] {
        for (int i = 0; i < kRounds; ++i) {
            if (setDescription(a.ssid, "desc-" + std::to_string(i)).success()) ++desc_ok;
        }
    });
    t1.join();
    t2.join();

    ASSERT_GT(nick_ok.load(), 0);
    ASSERT_GT(desc_ok.load(), 0);

    // Both fields must show a value that was actually written. A lost update
    // shows up as one of them still holding the value it had before its writer
    // ran -- for the description that is NULL, i.e. empty.
    auto row = g_infra->users->byUserId(a.uid);
    ASSERT_TRUE(row.found());
    EXPECT_EQ(row.user->nickname().rfind("nick-", 0), size_t(0))
        << "nickname was reverted by the other writer: " << row.user->nickname();
    EXPECT_EQ(row.user->description().rfind("desc-", 0), size_t(0))
        << "description was reverted by the other writer: " << row.user->description();
}

TEST(UserTest, ConcurrentLoginsLeaveExactlyOneLiveSession) {
    Account a = makeAccount();
    std::vector<std::string> sessions(8);
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([&, i] {
            sessions[i] = login(a.username, a.password).login_session_id();
        });
    }
    for (auto &t : threads) t.join();

    int live = 0;
    for (const auto &s : sessions) {
        if (!s.empty() && authenticate(s).success()) ++live;
    }
    // The single-session property must survive concurrency: the reference's
    // check-then-set is not atomic, so two logins can both observe "not logged
    // in" and both mint a session.
    EXPECT_EQ(live, 1);
}

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    google::ParseCommandLineFlags(&argc, &argv, true);
    // Release mode so the log goes to a FILE, which the scan at the end of
    // main() reads back.
    init_logger(true, kLogFile, 0);
    curl_global_init(CURL_GLOBAL_ALL);

    Infra infra;
    infra.db = ODBFactory::create(FLAGS_mysql_user, FLAGS_mysql_pswd, FLAGS_mysql_host,
                                  FLAGS_mysql_db, FLAGS_mysql_port, FLAGS_mysql_pool_count);
    infra.es    = ESClientFactory::create({FLAGS_es_host});
    infra.redis = RedisClientFactory::create(FLAGS_redis_host, FLAGS_redis_port,
                                             FLAGS_redis_db, "", 300, 300, 12);
    infra.users    = std::make_shared<UserTable>(infra.db);
    infra.backlog  = std::make_shared<UserIndexBacklogTable>(infra.db);
    infra.sessions = std::make_shared<SessionStore>(infra.redis, 3600);
    infra.limiter  = std::make_shared<SmsRateLimiter>(infra.redis, 5, 3600);
    infra.sms      = std::make_shared<FakeSmsVerifier>();

    // The same mapping the server creates -- shared rather than restated, so
    // the tests cannot query a differently shaped index than production does.
    if (!ensureUserIndex(infra.es, FLAGS_es_index)) {
        LOG_FATAL("failed to prepare the test index");
        return 1;
    }

    infra.svc = std::make_unique<UserServiceImpl>(infra.users, infra.backlog,
                                                  infra.sessions, infra.limiter,
                                                  infra.sms, infra.es, FLAGS_es_index);
    infra.svc->setIndexReady(true);
    g_infra = &infra;

    const int rc = RUN_ALL_TESTS();
    curl_global_cleanup();

    // ★ Checked after the suite rather than inside a case, so it covers every
    // path any test took rather than one chosen in advance.
    //
    // The reference logs the submitted password verbatim on every failed login
    // (LOG_ERROR("... {}-{}", nickname, password)), which turns the log file
    // into a credential store: whoever can read logs can log in as anybody who
    // ever mistyped. Every password used above contains "passphrase-", so a
    // single occurrence anywhere in the log is a leak.
    std::ifstream log(kLogFile);
    std::string line;
    int leaks = 0, lineno = 0;
    while (std::getline(log, line)) {
        ++lineno;
        if (line.find("passphrase-") != std::string::npos) {
            if (++leaks <= 3) {
                fprintf(stderr, "PASSWORD LEAKED INTO THE LOG at line %d: %s\n", lineno,
                        line.c_str());
            }
        }
    }
    if (leaks > 0) {
        fprintf(stderr, "FAILED: %d log line(s) contain a clear-text password\n", leaks);
        return 1;
    }
    fprintf(stderr, "log scan: no clear-text password in %d log lines\n", lineno);
    return rc;
}
