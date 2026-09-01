#pragma once
// Data access for the four tables the friend service owns.
//
// ── Why this is one class of OPERATIONS, not four classes of CRUD ──────────
//
// Every other service in this project has one thin table wrapper per table, and
// that is right when each table's invariants are its own. Here they are not:
// accepting a friend request must leave the application settled, TWO relation
// rows written, ONE session row existing and TWO membership rows present -- or
// none of it. Splitting that across four wrappers means either four
// transactions (the reference implementation's choice, see below) or passing an
// open transaction between objects, which spreads the commit boundary over four
// files and makes it impossible to see.
//
// So the unit here is the operation, and each operation owns exactly one
// transaction.
//
// ⚠️ What four separate transactions actually cost, in the reference:
//
//     _mysql_apply->remove(pid, uid);          // txn 1 -- the event is GONE
//     _mysql_relation->insert(uid, pid);       // txn 2
//     _mysql_chat_session->insert(cs);         // txn 3
//     _mysql_chat_session_member->append(...); // txn 4
//
// A failure at txn 2 leaves an application that was consumed and a friendship
// that never happened -- and since the event is gone, the respondent cannot
// even see the request any more. A failure at txn 3 leaves two people who are
// friends with no conversation to talk in, which no code path can repair. A
// failure at txn 4 leaves an empty session nobody is in.
//
// ── Three outcomes, never two ──────────────────────────────────────────────
//
// Every question answered here distinguishes "no" from "could not find out".
// Collapsing them is how a database blip becomes an authorization decision.
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include <odb/database.hxx>
#include <odb/transaction.hxx>

#include "chat_session.hxx"
#include "chat_session-odb.hxx"
#include "chat_session_member.hxx"
#include "chat_session_member-odb.hxx"
#include "friend_apply.hxx"
#include "friend_apply-odb.hxx"
#include "relation.hxx"
#include "relation-odb.hxx"

#include "friend_policy.hpp"
#include "logger.hpp"
#include "mysql.hpp"
#include "utils.hpp"

namespace chat_im {

// A yes/no question that had to reach the database to be answered.
//
// `Unknown` must never be treated as `Yes`: every caller here is asking either
// "are these two friends" or "is this user in this session", and both are
// authorization inputs. Failing closed is the only safe reading, and making the
// third state explicit is what stops it being forgotten.
enum class Tri : unsigned char { Yes, No, Unknown };

// ── Pagination ─────────────────────────────────────────────────────────────

// Keyset cursor over (create_time DESC, id DESC).
//
// Same reasoning as MsgCursor in base.proto: an offset drifts while rows are
// inserted, and create_time alone is not a total order, so a predicate over it
// either skips or repeats every row sharing a timestamp. The id breaks the tie.
struct Cursor {
    bool        set = false;
    long long   create_time = 0;
    std::string id;
};

struct FriendRow {
    std::string peer_id;
    long long   create_time = 0;
};

struct InboxRow {
    std::string event_id;
    std::string applicant_id;
    long long   create_time = 0;
};

struct SessionRow {
    std::string   session_id;
    unsigned char kind = ChatSession::kKindSingle;
    std::string   name;      // group name; empty for single sessions
    std::string   pair_key;  // single sessions only
    long long     create_time = 0;
};

// ── Operation outcomes ─────────────────────────────────────────────────────

struct ApplyOutcome {
    enum class Kind {
        Created,          // a new application
        ReusedPending,    // an identical application was already open
        Reopened,         // a settled application was set back to pending
        AlreadyFriends,   // nothing to apply for
        ReversePending,   // ★ the OTHER user has already applied to the caller
    };
    DbResult    result = DbResult::Retry;
    Kind        kind   = Kind::Created;
    std::string event_id;  // the caller's own event, or the reverse one
};

struct SettleOutcome {
    DbResult    result          = DbResult::Retry;
    bool        found           = false;  // an application with that id exists
    bool        authorized      = false;  // ...and the caller is its respondent
    bool        already_settled = false;  // a previous attempt had settled it
    bool        agreed          = false;  // what it is settled to NOW
    std::string chat_session_id;          // present when agreed
    // Who sent the application. Present whenever `authorized` is, including on
    // a settled-by-an-earlier-attempt outcome: the caller learns it from the
    // application row it just proved it owns, and it is the only place that
    // identity is available -- the request carries an event id, not a user id.
    std::string applicant_id;
};

struct GroupOutcome {
    DbResult    result = DbResult::Retry;
    std::string chat_session_id;
};

// What the caller's relationship already is to each of a bounded set of users.
// Bounded on purpose: it is computed for one page of search hits, never for the
// caller's whole friend list.
struct RelationFacts {
    bool ok = false;
    std::unordered_set<std::string> friends;
    std::unordered_set<std::string> applied_by_me;
    std::unordered_set<std::string> applied_to_me;
};

class FriendStore {
public:
    using ptr = std::shared_ptr<FriendStore>;

    explicit FriendStore(const std::shared_ptr<odb::core::database> &db) : _db(db) {}

    // ── Startup gate ───────────────────────────────────────────────────────

    // Touches all four tables. A missing table here does not stop this service
    // answering -- it makes it answer "no" to every authorization question,
    // because the reads fail closed. That is worse than refusing to start.
    bool probe() {
        try {
            odb::transaction t(_db->begin());
            (void)_db->query<Relation>(odb::query<Relation>::user_id == "__probe__").begin();
            (void)_db->query<FriendApply>(odb::query<FriendApply>::event_id == "__probe__").begin();
            (void)_db->query<ChatSession>(odb::query<ChatSession>::session_id == "__probe__").begin();
            (void)_db->query<ChatSessionMember>(
                       odb::query<ChatSessionMember>::session_id == "__probe__").begin();
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("friend schema probe failed: {}", e.what());
            return false;
        }
    }

    // ── Relationships ──────────────────────────────────────────────────────

    Tri isFriend(const std::string &uid, const std::string &pid) {
        try {
            odb::transaction t(_db->begin());
            const bool found = relationExists(uid, pid);
            t.commit();
            return found ? Tri::Yes : Tri::No;
        } catch (const std::exception &e) {
            LOG_ERROR("friendship check {}/{} failed: {}", uid, pid, e.what());
            return Tri::Unknown;
        }
    }

    // Ends the relationship in both directions and leaves the conversation
    // alone -- see the FriendRemove note in friend.proto for why the session and
    // its members stay.
    //
    // Idempotent: erasing rows that are not there is a success. The caller asked
    // for them to be gone and they are.
    DbResult unfriend(const std::string &uid, const std::string &pid) {
        return withDbRetry(
            [&]() -> DbResult {
                try {
                    typedef odb::query<Relation> q;
                    odb::transaction t(_db->begin());
                    _db->erase_query<Relation>(q::user_id == uid && q::peer_id == pid);
                    _db->erase_query<Relation>(q::user_id == pid && q::peer_id == uid);
                    t.commit();
                    return DbResult::Ok;
                } catch (const std::exception &e) {
                    const DbResult r = classifyDbException(e);
                    LOG_ERROR("unfriend {}/{} failed ({}): {}", uid, pid, toString(r), e.what());
                    return r;
                }
            },
            "unfriend");
    }

    // One page of `uid`'s friends, newest first. `*has_more` reports whether a
    // further page exists, which is read by fetching one row beyond the page and
    // discarding it -- cheaper and more reliable than a second COUNT query that
    // can disagree with the page it describes.
    bool friendPage(const std::string &uid, const Cursor &cursor, int limit,
                    std::vector<FriendRow> *out, bool *has_more) {
        out->clear();
        *has_more = false;
        try {
            typedef odb::query<Relation> q;
            q cond(q::user_id == uid);
            if (cursor.set) {
                cond = cond && (q::create_time < cursor.create_time ||
                                (q::create_time == cursor.create_time &&
                                 q::peer_id < cursor.id));
            }
            odb::transaction t(_db->begin());
            auto r = _db->query<Relation>(
                cond + ("ORDER BY " + q::create_time + " DESC, " + q::peer_id +
                        " DESC LIMIT " + std::to_string(limit + 1)));
            for (auto it = r.begin(); it != r.end(); ++it) {
                if (static_cast<int>(out->size()) == limit) { *has_more = true; break; }
                out->push_back(FriendRow{it->peer_id(), it->create_time()});
            }
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("friend page for {} failed: {}", uid, e.what());
            out->clear();
            return false;
        }
    }

    // ── Applications ───────────────────────────────────────────────────────

    // Opens (or re-opens, or recognises) an application from `uid` to `pid`.
    //
    // Everything is decided inside ONE transaction, including "are they already
    // friends" and "has the other side already applied". Checking those in the
    // handler first would be a race with an obvious losing case: two people
    // pressing "add friend" on each other at the same moment.
    ApplyOutcome applyFor(const std::string &uid, const std::string &pid, long long now) {
        ApplyOutcome out;
        out.result = withDbRetry(
            [&]() -> DbResult {
                out = ApplyOutcome{};  // a retry starts from a clean verdict
                try {
                    typedef odb::query<FriendApply> q;
                    odb::transaction t(_db->begin());

                    if (relationExists(uid, pid)) {
                        t.commit();
                        out.kind = ApplyOutcome::Kind::AlreadyFriends;
                        return DbResult::Ok;
                    }

                    // ★ The reverse direction first. If the other user has an
                    // open application to the caller, creating a second one
                    // would leave two pending events for one pair -- and two
                    // people each accepting the other's is exactly the race that
                    // gives the reference two chat sessions for one pair. Told
                    // "they already asked you", the client accepts instead.
                    auto reverse = _db->query_one<FriendApply>(
                        q::user_id == pid && q::peer_id == uid &&
                        q::status == static_cast<unsigned char>(ApplyStatus::Pending));
                    if (reverse) {
                        out.event_id = reverse->event_id();
                        t.commit();
                        out.kind = ApplyOutcome::Kind::ReversePending;
                        return DbResult::Ok;
                    }

                    auto own = _db->query_one<FriendApply>(q::user_id == uid &&
                                                           q::peer_id == pid);
                    if (own) {
                        out.event_id = own->event_id();
                        if (own->status() == ApplyStatus::Pending) {
                            t.commit();
                            out.kind = ApplyOutcome::Kind::ReusedPending;
                            return DbResult::Ok;
                        }
                        // Settled before -- rejected, or accepted and later
                        // unfriended. Re-open the SAME row: the unique pair
                        // index allows only one, and reusing the event id means
                        // a client holding the old one is not broken by this.
                        own->status(ApplyStatus::Pending);
                        own->update_time(now);
                        _db->update(*own);
                        t.commit();
                        out.kind = ApplyOutcome::Kind::Reopened;
                        return DbResult::Ok;
                    }

                    FriendApply row(uuid(), uid, pid, now);
                    out.event_id = row.event_id();
                    _db->persist(row);
                    t.commit();
                    out.kind = ApplyOutcome::Kind::Created;
                    return DbResult::Ok;
                } catch (const std::exception &e) {
                    const DbResult r = classifyDbException(e);
                    // ⚠️ A duplicate here means a concurrent identical
                    // application committed between this transaction's read and
                    // its insert. Retrying is right: the next attempt SEES that
                    // row and returns its event id, which is the same answer the
                    // winner got.
                    if (r == DbResult::Duplicate) return DbResult::Retry;
                    LOG_ERROR("apply {}->{} failed ({}): {}", uid, pid, toString(r), e.what());
                    return r;
                }
            },
            "friend apply");
        return out;
    }

    // ★ The whole of "accept a friend request", in one transaction.
    //
    // Idempotent through `event_id`, which the caller obtained from the pending
    // list -- i.e. from OUTSIDE the operation being retried. That is the property
    // the transmit service's derived message id exists to provide, and it is the
    // one the reference destroys by deleting the application row first.
    SettleOutcome settle(const std::string &event_id, const std::string &caller,
                         bool agree, long long now) {
        SettleOutcome out;
        out.result = withDbRetry(
            [&]() -> DbResult {
                out = SettleOutcome{};
                try {
                    typedef odb::query<FriendApply> q;
                    odb::transaction t(_db->begin());

                    auto app = _db->query_one<FriendApply>(q::event_id == event_id);
                    if (!app) {
                        t.commit();
                        return DbResult::Ok;  // found = false
                    }
                    out.found = true;
                    // Only the respondent may settle it. The reference looks the
                    // application up by the pair of ids taken from the request,
                    // so it will settle one addressed to somebody else.
                    if (app->peer_id() != caller) {
                        t.commit();
                        return DbResult::Ok;  // authorized = false
                    }
                    out.authorized = true;

                    const std::string applicant = app->user_id();
                    out.applicant_id = applicant;
                    if (app->status() != ApplyStatus::Pending) {
                        // A previous attempt won. Report what it decided rather
                        // than what this call asked for, so a client retrying an
                        // "accept" after a timeout finds out it had rejected.
                        out.already_settled = true;
                        out.agreed = (app->status() == ApplyStatus::Accepted);
                        if (out.agreed)
                            out.chat_session_id = sessionIdForPair(applicant, caller);
                        t.commit();
                        return DbResult::Ok;
                    }

                    app->status(agree ? ApplyStatus::Accepted : ApplyStatus::Rejected);
                    app->update_time(now);
                    _db->update(*app);  // optimistic: throws if someone else won

                    out.agreed = agree;
                    if (agree) {
                        // Both directions of the relationship. Checked rather
                        // than blindly inserted: a duplicate-key exception would
                        // unwind past the transaction and roll back the status
                        // update too, turning a harmless repeat into a failure.
                        if (!relationExists(applicant, caller)) {
                            Relation a(applicant, caller, now);
                            _db->persist(a);
                        }
                        if (!relationExists(caller, applicant)) {
                            Relation b(caller, applicant, now);
                            _db->persist(b);
                        }

                        // One session per pair, keyed by the pair itself.
                        const std::string pk = pairKey(applicant, caller);
                        auto existing = _db->query_one<ChatSession>(
                            odb::query<ChatSession>::pair_key == pk);
                        if (existing) {
                            out.chat_session_id = existing->session_id();
                        } else {
                            out.chat_session_id = uuid();
                            ChatSession cs(out.chat_session_id, pk, now);
                            _db->persist(cs);
                        }
                        addMemberIfAbsent(out.chat_session_id, applicant);
                        addMemberIfAbsent(out.chat_session_id, caller);
                    }
                    t.commit();
                    return DbResult::Ok;
                } catch (const std::exception &e) {
                    const DbResult r = classifyDbException(e);
                    // Same reasoning as in applyFor: a collision means the other
                    // side committed first, and re-running reads their result.
                    if (r == DbResult::Duplicate) return DbResult::Retry;
                    LOG_ERROR("settling {} by {} failed ({}): {}", event_id, caller,
                              toString(r), e.what());
                    return r;
                }
            },
            "friend apply settle");
        return out;
    }

    // The applications waiting for `uid` to answer, newest first.
    bool inboxPage(const std::string &uid, const Cursor &cursor, int limit,
                   std::vector<InboxRow> *out, bool *has_more) {
        out->clear();
        *has_more = false;
        try {
            typedef odb::query<FriendApply> q;
            q cond(q::peer_id == uid &&
                   q::status == static_cast<unsigned char>(ApplyStatus::Pending));
            if (cursor.set) {
                cond = cond && (q::create_time < cursor.create_time ||
                                (q::create_time == cursor.create_time &&
                                 q::event_id < cursor.id));
            }
            odb::transaction t(_db->begin());
            auto r = _db->query<FriendApply>(
                cond + ("ORDER BY " + q::create_time + " DESC, " + q::event_id +
                        " DESC LIMIT " + std::to_string(limit + 1)));
            for (auto it = r.begin(); it != r.end(); ++it) {
                if (static_cast<int>(out->size()) == limit) { *has_more = true; break; }
                out->push_back(InboxRow{it->event_id(), it->user_id(), it->create_time()});
            }
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("inbox page for {} failed: {}", uid, e.what());
            out->clear();
            return false;
        }
    }

    // ── Search annotation ──────────────────────────────────────────────────

    // How `uid` already relates to each of `ids`.
    //
    // ★ Scoped to the ids on the page, not to the caller's whole friend list.
    // The reference loads EVERY friend id and hands the lot to Elasticsearch as
    // a must_not terms array, so the cost of one search grows with the searcher's
    // popularity -- and the query eventually exceeds the terms limit outright.
    RelationFacts relationFacts(const std::string &uid,
                                const std::vector<std::string> &ids) {
        RelationFacts facts;
        if (ids.empty()) { facts.ok = true; return facts; }
        try {
            odb::transaction t(_db->begin());
            {
                typedef odb::query<Relation> q;
                auto r = _db->query<Relation>(
                    q::user_id == uid && q::peer_id.in_range(ids.begin(), ids.end()));
                for (auto it = r.begin(); it != r.end(); ++it)
                    facts.friends.insert(it->peer_id());
            }
            {
                typedef odb::query<FriendApply> q;
                const auto pending = static_cast<unsigned char>(ApplyStatus::Pending);
                auto mine = _db->query<FriendApply>(
                    q::user_id == uid && q::status == pending &&
                    q::peer_id.in_range(ids.begin(), ids.end()));
                for (auto it = mine.begin(); it != mine.end(); ++it)
                    facts.applied_by_me.insert(it->peer_id());
                auto theirs = _db->query<FriendApply>(
                    q::peer_id == uid && q::status == pending &&
                    q::user_id.in_range(ids.begin(), ids.end()));
                for (auto it = theirs.begin(); it != theirs.end(); ++it)
                    facts.applied_to_me.insert(it->user_id());
            }
            t.commit();
            facts.ok = true;
        } catch (const std::exception &e) {
            LOG_ERROR("relation facts for {} failed: {}", uid, e.what());
            facts = RelationFacts{};  // ok stays false; never a partial answer
        }
        return facts;
    }

    // ── Sessions ───────────────────────────────────────────────────────────

    // Creates a group and its membership rows in one transaction.
    GroupOutcome createGroup(const std::string &creator, const std::string &name,
                             const std::vector<std::string> &members, long long now) {
        GroupOutcome out;
        out.result = withDbRetry(
            [&]() -> DbResult {
                out = GroupOutcome{};
                try {
                    odb::transaction t(_db->begin());
                    out.chat_session_id = uuid();
                    ChatSession cs(out.chat_session_id, name, creator, now);
                    _db->persist(cs);
                    for (const auto &uid : members) {
                        ChatSessionMember m(out.chat_session_id, uid);
                        _db->persist(m);
                    }
                    t.commit();
                    return DbResult::Ok;
                } catch (const std::exception &e) {
                    const DbResult r = classifyDbException(e);
                    LOG_ERROR("group creation by {} failed ({}): {}", creator,
                              toString(r), e.what());
                    return r;
                }
            },
            "group create");
        return out;
    }

    struct SessionLookup {
        bool ok = false;     // the query ran
        bool found = false;
        SessionRow row;
    };

    SessionLookup sessionById(const std::string &ssid) {
        SessionLookup res;
        try {
            odb::transaction t(_db->begin());
            auto s = _db->query_one<ChatSession>(
                odb::query<ChatSession>::session_id == ssid);
            // ⚠️ query_one returns a null pointer when nothing matches, and THAT
            // is what the reference dereferences without checking -- so asking it
            // to remove a friend who is not one takes the process down, and
            // catch(std::exception) cannot help because a segfault is not an
            // exception.
            if (s) {
                res.found = true;
                res.row = SessionRow{s->session_id(), s->kind(), s->name(),
                                     s->pair_key(), s->create_time()};
            }
            t.commit();
            res.ok = true;
        } catch (const std::exception &e) {
            LOG_ERROR("session lookup {} failed: {}", ssid, e.what());
        }
        return res;
    }

    // One page of the sessions `uid` belongs to, newest first.
    //
    // A single joined query through the UserChatSession view: the filter is on
    // the member table and the ordering on the session table, so doing it in two
    // steps would mean reading every session id the user has before anything
    // could be ordered or limited.
    bool sessionPage(const std::string &uid, const Cursor &cursor, int limit,
                     std::vector<SessionRow> *out, bool *has_more) {
        out->clear();
        *has_more = false;
        try {
            typedef odb::query<UserChatSession> q;
            q cond(q::csm::user_id == uid);
            if (cursor.set) {
                cond = cond && (q::css::create_time < cursor.create_time ||
                                (q::css::create_time == cursor.create_time &&
                                 q::css::session_id < cursor.id));
            }
            odb::transaction t(_db->begin());
            auto r = _db->query<UserChatSession>(
                cond + ("ORDER BY " + q::css::create_time + " DESC, " +
                        q::css::session_id + " DESC LIMIT " + std::to_string(limit + 1)));
            for (auto it = r.begin(); it != r.end(); ++it) {
                if (static_cast<int>(out->size()) == limit) { *has_more = true; break; }
                // The view is a LEFT JOIN, so a membership row whose session has
                // gone would arrive with null columns. Nothing in this service
                // produces that state; skipping and logging is what makes it
                // visible if something ever does.
                if (it->session_id.empty()) {
                    LOG_ERROR("membership of {} points at a missing session", uid);
                    continue;
                }
                out->push_back(SessionRow{it->session_id, it->kind,
                                          it->name ? *it->name : std::string(),
                                          it->pair_key ? *it->pair_key : std::string(),
                                          it->create_time});
            }
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("session page for {} failed: {}", uid, e.what());
            out->clear();
            return false;
        }
    }

    // ── Membership ─────────────────────────────────────────────────────────

    Tri isMember(const std::string &ssid, const std::string &uid) {
        try {
            odb::transaction t(_db->begin());
            const bool found = memberExists(ssid, uid);
            t.commit();
            return found ? Tri::Yes : Tri::No;
        } catch (const std::exception &e) {
            LOG_ERROR("membership check {}/{} failed: {}", ssid, uid, e.what());
            return Tri::Unknown;
        }
    }

    // One page of a session's members, ordered by user id.
    //
    // There is no timestamp to order by -- the membership row has none -- so the
    // id is both the ordering key and the cursor. It is unique, so this is a
    // total order and needs no tie-breaker.
    bool memberPage(const std::string &ssid, const Cursor &cursor, int limit,
                    std::vector<std::string> *out, bool *has_more) {
        out->clear();
        *has_more = false;
        try {
            typedef odb::query<ChatSessionMember> q;
            q cond(q::session_id == ssid);
            if (cursor.set) cond = cond && (q::user_id > cursor.id);
            odb::transaction t(_db->begin());
            auto r = _db->query<ChatSessionMember>(
                cond + ("ORDER BY " + q::user_id + " ASC LIMIT " +
                        std::to_string(limit + 1)));
            for (auto it = r.begin(); it != r.end(); ++it) {
                if (static_cast<int>(out->size()) == limit) { *has_more = true; break; }
                out->push_back(it->user_id());
            }
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("member page for {} failed: {}", ssid, e.what());
            out->clear();
            return false;
        }
    }

private:
    // Both of these run inside a transaction the caller has already opened, so
    // that a check and the insert it guards cannot be separated by another
    // committing transaction.
    bool relationExists(const std::string &uid, const std::string &pid) {
        typedef odb::query<Relation> q;
        auto r = _db->query<Relation>(q::user_id == uid && q::peer_id == pid);
        return r.begin() != r.end();
    }

    bool memberExists(const std::string &ssid, const std::string &uid) {
        typedef odb::query<ChatSessionMember> q;
        auto r = _db->query<ChatSessionMember>(q::session_id == ssid && q::user_id == uid);
        return r.begin() != r.end();
    }

    void addMemberIfAbsent(const std::string &ssid, const std::string &uid) {
        if (memberExists(ssid, uid)) return;
        ChatSessionMember m(ssid, uid);
        _db->persist(m);
    }

    // The single session for a pair, or "" if there is none. Used only on the
    // "already settled" path, where the session was created by the attempt that
    // won and this call has to report the same id.
    std::string sessionIdForPair(const std::string &a, const std::string &b) {
        auto s = _db->query_one<ChatSession>(
            odb::query<ChatSession>::pair_key == pairKey(a, b));
        return s ? s->session_id() : std::string();
    }

    std::shared_ptr<odb::core::database> _db;
};

}  // namespace chat_im
