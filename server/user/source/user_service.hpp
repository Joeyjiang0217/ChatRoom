#pragma once
// The user service: registration, authentication, profile and search.
//
// ── Identity is resolved here, never accepted from the caller ──────────────
//
// Every authenticated handler starts from a session_id and asks Redis who owns
// it. No request message in this service has a user_id field for the caller to
// fill in. The design this replaces declares session_id on five requests, reads
// it in none, and acts on a caller-supplied user_id instead -- so anyone able
// to reach the port can rewrite any profile or read any phone number.
//
// ── MySQL is the truth, Elasticsearch is derived ───────────────────────────
//
// A write succeeds when MySQL has it. Indexing is attempted immediately and,
// when it fails, recorded in a backlog for later repair -- the RPC still
// succeeds, because the change really did happen. The reference fails the RPC
// instead, which on registration leaves an account that exists, can never be
// registered again ("username taken"), and is invisible to search forever.
#include <memory>
#include <string>
#include <vector>

#include <brpc/server.h>

#include "es.hpp"
#include "logger.hpp"
#include "password.hpp"
#include "sms.hpp"
#include "token.hpp"
#include "user.pb.h"
#include "user_index.hpp"
#include "user_policy.hpp"
#include "user_session.hpp"
#include "user_table.hpp"
#include "utils.hpp"

namespace chat_im {

// Bound on a batch lookup. Without one, a single request can ask for every
// account in the system.
inline constexpr int kMaxUserBatch = 100;

class UserServiceImpl : public UserService {
public:
    UserServiceImpl(const UserTable::ptr &users,
                    const UserIndexBacklogTable::ptr &backlog,
                    const SessionStore::ptr &sessions,
                    const SmsRateLimiter::ptr &sms_limit,
                    const SmsVerifier::ptr &sms,
                    const std::shared_ptr<elasticlient::Client> &es,
                    std::string es_index)
        : _users(users), _backlog(backlog), _sessions(sessions),
          _sms_limit(sms_limit), _sms(sms), _es(es), _es_index(std::move(es_index)) {}

    // Set by the builder once the index is known to exist. While false, writes
    // skip Elasticsearch and go straight to the backlog rather than letting ES
    // auto-create an index with a guessed mapping that can never be corrected.
    void setIndexReady(bool ready) { _index_ready.store(ready); }

    // ========================================================================
    //  Registration
    // ========================================================================

    void UserRegister(::google::protobuf::RpcController *,
                      const ::chat_im::UserRegisterReq *request,
                      ::chat_im::UserRegisterRsp *response,
                      ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        const std::string username = request->username();
        const std::string password = request->password();
        std::string nickname = request->nickname().empty() ? username
                                                           : request->nickname();

        if (!validUsername(username)) return fail("invalid username");
        // ⚠️ The password is never logged, here or anywhere else, on any path.
        if (!validPassword(password)) return fail("invalid password");
        if (!validNickname(nickname)) return fail("invalid nickname");

        const UserLookup existing = _users->byUsername(username);
        if (existing.unavailable()) return fail("service temporarily unavailable");
        if (existing.found()) return fail("username already taken");

        const std::string encoded = hashPassword(password);
        if (encoded.empty()) return fail("service temporarily unavailable");

        const std::string uid = uuid();
        User user(uid, username, encoded, nickname, nowMs());
        const DbResult r = _users->insert(user);
        // The check above is an optimisation for the common case; THIS is the
        // guarantee. Two concurrent registrations of one username both pass the
        // lookup, and the unique index decides. Mapping the duplicate back to
        // the same message the lookup would have produced is what stops the
        // loser being told "database error" and retrying forever.
        if (r == DbResult::Duplicate) return fail("username already taken");
        if (r != DbResult::Ok) return fail("service temporarily unavailable");

        indexUser(user, rid);

        response->set_request_id(rid);
        response->set_success(true);
        response->set_user_id(uid);
    }

    void PhoneRegister(::google::protobuf::RpcController *,
                       const ::chat_im::PhoneRegisterReq *request,
                       ::chat_im::PhoneRegisterRsp *response,
                       ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        const std::string phone = request->phone();
        if (!validPhone(phone)) return fail("invalid phone number");
        // Proof of control over the number comes FIRST. Checking whether the
        // number is registered before checking the code would answer that
        // question for anyone who asks, turning this into a way to test which
        // phone numbers have accounts.
        const SmsResult vr = _sms->verify(phone, request->verify_code());
        if (vr != SmsResult::Ok) return fail(smsErrorFor(vr));

        const UserLookup existing = _users->byPhone(phone);
        if (existing.unavailable()) return fail("service temporarily unavailable");
        if (existing.found()) return fail("phone number already registered");

        const std::string uid = uuid();
        // A readable default rather than the user id. The reference sets the
        // nickname to the uid, so every phone-registered user starts out
        // displaying a 22-character hex string to everyone they talk to.
        const std::string nickname = "user-" + phone.substr(phone.size() - 4);
        User user(uid, phone, nickname, nowMs());
        const DbResult r = _users->insert(user);
        if (r == DbResult::Duplicate) return fail("phone number already registered");
        if (r != DbResult::Ok) return fail("service temporarily unavailable");

        indexUser(user, rid);

        response->set_request_id(rid);
        response->set_success(true);
        response->set_user_id(uid);
    }

    // ========================================================================
    //  Login
    // ========================================================================

    void UserLogin(::google::protobuf::RpcController *,
                   const ::chat_im::UserLoginReq *request,
                   ::chat_im::UserLoginRsp *response,
                   ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        const std::string username = request->username();
        // Shape only. The password is NOT checked against the current policy
        // here: tightening the rules later must not lock out accounts created
        // under the old ones.
        if (!validUsername(username)) return fail("username or password is incorrect");

        const UserLookup found = _users->byUsername(username);
        // ⚠️ Distinguished from the two lines below on purpose. Collapsing
        // "MySQL is down" into "wrong password" -- which is what the reference
        // does -- means a database outage presents as thousands of users
        // suddenly typing their password wrong.
        if (found.unavailable()) return fail("service temporarily unavailable");

        // One message for "no such user" and for "wrong password", so this
        // cannot be used to find out which usernames exist.
        if (!found.found()) return fail("username or password is incorrect");
        if (!found.user->hasPassword()) {
            // Registered by phone: there is no password to match. Reaching here
            // with an empty submitted password is exactly the takeover the
            // reference permits.
            return fail("username or password is incorrect");
        }
        if (!verifyPassword(request->password(), found.user->password())) {
            LOG_INFO("{} failed password check for {}", rid, username);
            return fail("username or password is incorrect");
        }

        // A successful login is the only moment the clear-text password is
        // available, and therefore the only chance to re-hash an account that
        // was created under a weaker cost setting. Best effort: a failure here
        // must never cost the user their login, because nothing about the
        // credential was wrong.
        upgradeHashIfStale(*found.user, request->password(), rid);

        std::string ssid;
        if (!startSession(found.user->user_id(), &ssid)) {
            return fail("service temporarily unavailable");
        }
        response->set_request_id(rid);
        response->set_success(true);
        response->set_login_session_id(ssid);
    }

    void PhoneLogin(::google::protobuf::RpcController *,
                    const ::chat_im::PhoneLoginReq *request,
                    ::chat_im::PhoneLoginRsp *response,
                    ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        const std::string phone = request->phone();
        if (!validPhone(phone)) return fail("invalid phone number");
        const SmsResult vr = _sms->verify(phone, request->verify_code());
        if (vr != SmsResult::Ok) return fail(smsErrorFor(vr));

        const UserLookup found = _users->byPhone(phone);
        if (found.unavailable()) return fail("service temporarily unavailable");
        if (!found.found()) return fail("phone number is not registered");

        std::string ssid;
        if (!startSession(found.user->user_id(), &ssid)) {
            return fail("service temporarily unavailable");
        }
        response->set_request_id(rid);
        response->set_success(true);
        response->set_login_session_id(ssid);
    }

    void GetPhoneVerifyCode(::google::protobuf::RpcController *,
                            const ::chat_im::PhoneVerifyCodeReq *request,
                            ::chat_im::PhoneVerifyCodeRsp *response,
                            ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        const std::string phone = request->phone();
        if (!validPhone(phone)) return fail("invalid phone number");
        // Before the provider call, because the provider's own throttle only
        // engages after the message has been sent and paid for.
        if (!_sms_limit->allow(phone)) {
            LOG_WARN("{} verification code rate limit hit", rid);
            return fail("too many codes requested, try again later");
        }
        const SmsResult sr = _sms->request(phone);
        if (sr != SmsResult::Ok) {
            return fail(sr == SmsResult::Unavailable
                            ? "verification is temporarily unavailable"
                            : "could not send a verification code to that number");
        }

        response->set_request_id(rid);
        response->set_success(true);
    }

    // ========================================================================
    //  Session lifecycle
    // ========================================================================

    void Logout(::google::protobuf::RpcController *,
                const ::chat_im::LogoutReq *request,
                ::chat_im::LogoutRsp *response,
                ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        const std::string ssid = request->session_id();

        response->set_request_id(rid);
        // Idempotent. Logging out an unknown, malformed or already-expired
        // session is a success: the caller wanted the session gone, and it is.
        // Reporting failure would only encourage clients to retry.
        if (!validSessionId(ssid)) {
            response->set_success(true);
            return;
        }
        if (!_sessions->revoke(ssid)) {
            response->set_success(false);
            response->set_errmsg("service temporarily unavailable");
            return;
        }
        response->set_success(true);
    }

    void AuthenticateSession(::google::protobuf::RpcController *,
                             const ::chat_im::AuthenticateSessionReq *request,
                             ::chat_im::AuthenticateSessionRsp *response,
                             ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        response->set_request_id(rid);

        const std::string uid = authenticate(request->session_id());
        if (uid.empty()) {
            response->set_success(false);
            response->set_errmsg("session is invalid or expired");
            return;
        }
        response->set_success(true);
        response->set_user_id(uid);
    }

    // ========================================================================
    //  Profile reads
    // ========================================================================

    void GetUserInfo(::google::protobuf::RpcController *,
                     const ::chat_im::GetUserInfoReq *request,
                     ::chat_im::GetUserInfoRsp *response,
                     ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        const std::string uid = authenticate(request->session_id());
        if (uid.empty()) return fail("session is invalid or expired");

        const UserLookup found = _users->byUserId(uid);
        if (found.unavailable()) return fail("service temporarily unavailable");
        if (!found.found()) return fail("user not found");

        response->set_request_id(rid);
        response->set_success(true);
        fillUserInfo(*found.user, response->mutable_user_info());
    }

    void GetMultiUserInfo(::google::protobuf::RpcController *,
                          const ::chat_im::GetMultiUserInfoReq *request,
                          ::chat_im::GetMultiUserInfoRsp *response,
                          ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        if (request->user_id_list_size() > kMaxUserBatch) {
            return fail("too many ids in one request");
        }

        std::vector<std::string> uids;
        uids.reserve(request->user_id_list_size());
        for (const auto &id : request->user_id_list()) {
            // Malformed ids are dropped rather than failing the batch: they
            // cannot match anything, and one bad id must not make a whole
            // conversation unreadable.
            if (validUserId(id)) uids.push_back(id);
        }

        std::vector<std::shared_ptr<User>> found;
        if (!_users->multiByUserId(uids, &found)) {
            return fail("service temporarily unavailable");
        }

        response->set_request_id(rid);
        response->set_success(true);
        auto *out = response->mutable_users_info();
        for (const auto &u : found) {
            // Ids that did not resolve are simply ABSENT, as the contract
            // promises. Partial success is legal here.
            fillUserInfo(*u, &(*out)[u->user_id()]);
        }
    }

    void UserSearch(::google::protobuf::RpcController *,
                    const ::chat_im::UserSearchReq *request,
                    ::chat_im::UserSearchRsp *response,
                    ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        const std::string uid = authenticate(request->session_id());
        if (uid.empty()) return fail("session is invalid or expired");
        if (!validSearchKeyword(request->keyword())) return fail("invalid keyword");
        if (!validSearchSize(request->size())) return fail("invalid result size");
        if (!_index_ready.load()) return fail("search is temporarily unavailable");

        ESSearch search(_es, _es_index, request->size());
        search.appendShouldMatch("nickname", request->keyword())
              .appendShouldTerm("phone", request->keyword())
              .appendShouldTerm("user_id", request->keyword())
              // Nobody wants themselves in their own search results.
              .appendMustNotTerm("user_id", uid);

        const ESSearchResult res = search.search();
        if (!res.ok) return fail("search is temporarily unavailable");

        response->set_request_id(rid);
        response->set_success(true);
        for (const auto &hit : res.hits) {
            const Json::Value &src = hit["_source"];
            auto *info = response->add_user_info();
            info->set_user_id(src["user_id"].asString());
            info->set_nickname(src["nickname"].asString());
            info->set_description(src["description"].asString());
            info->set_avatar_id(src["avatar_id"].asString());
            // ★ The phone number is deliberately NOT returned on a search.
            // It is indexed so that someone who already knows a number can find
            // its owner; echoing it back would turn every nickname search into
            // a way to harvest strangers' phone numbers -- which, since a phone
            // number is a login credential here, is worse than a privacy leak.
        }
    }

    // ========================================================================
    //  Profile writes
    // ========================================================================

    void SetUserAvatar(::google::protobuf::RpcController *,
                       const ::chat_im::SetUserAvatarReq *request,
                       ::chat_im::SetUserAvatarRsp *response,
                       ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        const std::string uid = authenticate(request->session_id());
        if (uid.empty()) return fail("session is invalid or expired");
        // Only an id is accepted, so there is no upload to fail half way, no
        // request size to bound, and no orphaned file when the row write fails.
        if (!validAvatarId(request->avatar_id()) || request->avatar_id().empty()) {
            return fail("invalid avatar id");
        }

        applyEdit(uid, rid, response, fail,
                  [&](User &u) { u.avatar_id(request->avatar_id()); return std::string(); });
    }

    void SetUserNickname(::google::protobuf::RpcController *,
                         const ::chat_im::SetUserNicknameReq *request,
                         ::chat_im::SetUserNicknameRsp *response,
                         ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        const std::string uid = authenticate(request->session_id());
        if (uid.empty()) return fail("session is invalid or expired");
        if (!validNickname(request->nickname())) return fail("invalid nickname");

        applyEdit(uid, rid, response, fail,
                  [&](User &u) { u.nickname(request->nickname()); return std::string(); });
    }

    void SetUserDescription(::google::protobuf::RpcController *,
                            const ::chat_im::SetUserDescriptionReq *request,
                            ::chat_im::SetUserDescriptionRsp *response,
                            ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        const std::string uid = authenticate(request->session_id());
        if (uid.empty()) return fail("session is invalid or expired");
        // The reference validates this field not at all, and stores it in an
        // unbounded TEXT column.
        if (!validDescription(request->description())) return fail("invalid description");

        applyEdit(uid, rid, response, fail, [&](User &u) {
            u.description(request->description());
            return std::string();
        });
    }

    void SetUserPhoneNumber(::google::protobuf::RpcController *,
                            const ::chat_im::SetUserPhoneNumberReq *request,
                            ::chat_im::SetUserPhoneNumberRsp *response,
                            ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        const std::string rid = request->request_id();
        auto fail = [response, &rid](const std::string &msg) {
            response->set_request_id(rid);
            response->set_success(false);
            response->set_errmsg(msg);
        };

        const std::string uid = authenticate(request->session_id());
        if (uid.empty()) return fail("session is invalid or expired");
        // ⚠️ All three checks below are missing from the reference: it never
        // validates the format, never proves control of the new number beyond
        // the code, and never checks whether the number already belongs to
        // someone else -- so an unvalidated string lands in a VARCHAR column and
        // either truncates silently or collides on the unique index.
        if (!validPhone(request->phone())) return fail("invalid phone number");
        const SmsResult vr = _sms->verify(request->phone(), request->verify_code());
        if (vr != SmsResult::Ok) return fail(smsErrorFor(vr));

        const UserLookup owner = _users->byPhone(request->phone());
        if (owner.unavailable()) return fail("service temporarily unavailable");
        if (owner.found() && owner.user->user_id() != uid) {
            return fail("phone number is already bound to another account");
        }

        applyEdit(uid, rid, response, fail, [&](User &u) {
            u.phone(request->phone());
            return std::string();
        });
    }

    // Drains part of the index backlog: re-reads each user from MySQL -- the
    // authoritative copy -- and rewrites the Elasticsearch document.
    //
    // Repair is always possible because Elasticsearch holds nothing MySQL does
    // not; that is what "derived" means. It only holds because MySQL is written
    // FIRST. With the reference's ordering (index, then insert) a failure
    // aborts before the row exists, leaving nothing to rebuild from.
    int reindexPending(int limit) {
        if (!_index_ready.load()) return 0;
        std::vector<std::string> uids;
        if (!_backlog->pending(limit, &uids) || uids.empty()) return 0;

        int repaired = 0;
        for (const auto &uid : uids) {
            const UserLookup found = _users->byUserId(uid);
            if (found.unavailable()) break;  // MySQL is down; stop, try again later
            if (!found.found()) {
                // The row is gone, so there is nothing left to index. Clearing
                // the entry stops it being retried forever.
                _backlog->remove(uid);
                continue;
            }
            indexUser(*found.user, "backlog-repair");
            ++repaired;
        }
        return repaired;
    }

private:
    // ⚠️ "wrong code" and "provider unreachable" get DIFFERENT messages.
    //
    // Telling a user their code is wrong when the provider is down is untrue,
    // gives them nothing to do but retype a correct code, and hides the outage
    // -- the same conflation this service avoids between "no such user" and
    // "MySQL is down".
    static const char *smsErrorFor(SmsResult r) {
        return r == SmsResult::Unavailable
                   ? "verification is temporarily unavailable"
                   : "verification code is wrong or expired";
    }

    // Resolves a session to a user id, or "" for anything that is not a live
    // session. Shape is checked before Redis is touched so malformed input
    // never reaches the key space.
    std::string authenticate(const std::string &ssid) {
        if (!validSessionId(ssid)) return "";
        return _sessions->resolve(ssid);
    }

    void upgradeHashIfStale(User &user, const std::string &password,
                            const std::string &rid) {
        if (!passwordNeedsRehash(user.password())) return;
        const std::string encoded = hashPassword(password);
        if (encoded.empty()) return;
        user.password(encoded);
        if (_users->update(user) == DbResult::Ok) {
            LOG_INFO("{} re-hashed the stored password for {} at the current cost", rid,
                     user.user_id());
        }
        // Any failure is deliberately swallowed: the account still works with
        // the old hash, and the next login will try again.
    }

    bool startSession(const std::string &uid, std::string *ssid) {
        *ssid = secureToken();
        if (ssid->empty()) return false;  // CSPRNG failed; never fall back
        return _sessions->issue(uid, *ssid);
    }

    static void fillUserInfo(const User &u, ::chat_im::UserInfo *out) {
        out->set_user_id(u.user_id());
        out->set_nickname(u.nickname());
        out->set_description(u.description());
        out->set_phone(u.phone());
        // An id, never the image bytes.
        out->set_avatar_id(u.avatar_id());
    }

    // Load, mutate, save, reindex -- the shape every profile edit shares.
    template <typename Rsp, typename Fail, typename Mutate>
    void applyEdit(const std::string &uid, const std::string &rid, Rsp *response,
                   const Fail &fail, const Mutate &mutate) {
        // Load, mutate, save -- retried as a WHOLE on a version conflict.
        //
        // The reload is the point: ODB's update() writes every column, so a
        // retry that reused the object loaded the first time would write back
        // the stale copy of whatever field the other writer just changed, which
        // is the lost update this loop exists to prevent. Each attempt must see
        // the state the previous winner left behind.
        for (int attempt = 1; attempt <= kDbMaxAttempts; ++attempt) {
            const UserLookup found = _users->byUserId(uid);
            if (found.unavailable()) return fail("service temporarily unavailable");
            if (!found.found()) return fail("user not found");

            const std::string err = mutate(*found.user);
            if (!err.empty()) return fail(err);

            const DbResult r = _users->update(*found.user);
            if (r == DbResult::Ok) {
                indexUser(*found.user, rid);
                response->set_request_id(rid);
                response->set_success(true);
                return;
            }
            if (r == DbResult::Duplicate) return fail("value is already in use");
            if (r != DbResult::Retry) return fail("service temporarily unavailable");

            LOG_INFO("{} concurrent edit of {}; retrying ({}/{})", rid, uid, attempt,
                     kDbMaxAttempts);
        }
        // Losing the race repeatedly means the row is genuinely contended, not
        // that the request is malformed -- so the caller is told to try again
        // rather than that its input was wrong.
        fail("profile is being modified concurrently, try again");
    }

    // Best effort by design: the row is already committed, so failing the call
    // here would report that a change did not happen when it did.
    void indexUser(const User &user, const std::string &rid) {
        if (!_index_ready.load()) {
            _backlog->record(user.user_id(), nowMs(), "index not ready");
            return;
        }
        // A full-document upsert keyed by user id, so re-indexing the same user
        // replaces rather than duplicates. Every field must be written on every
        // call: a partial document would silently blank the fields left out.
        ESInsert insert(_es, _es_index);
        insert.append("user_id", user.user_id())
              .append("nickname", user.nickname())
              .append("phone", user.phone())
              .append("description", user.description())
              .append("avatar_id", user.avatar_id());
        if (insert.insert(user.user_id())) {
            _backlog->remove(user.user_id());
            return;
        }
        LOG_ERROR("{} stored but not indexed for {}; recorded in backlog", rid,
                  user.user_id());
        _backlog->record(user.user_id(), nowMs(), "elasticsearch index failed");
    }

    UserTable::ptr             _users;
    UserIndexBacklogTable::ptr _backlog;
    SessionStore::ptr          _sessions;
    SmsRateLimiter::ptr        _sms_limit;
    SmsVerifier::ptr           _sms;
    std::shared_ptr<elasticlient::Client> _es;
    std::string                _es_index;
    std::atomic<bool>          _index_ready{false};
};

}  // namespace chat_im
