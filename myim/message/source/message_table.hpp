#pragma once
// Data access for the three tables the message service owns (or, for
// chat_session_member, borrows).
//
// Every query here is built with odb::query expressions, never by concatenating
// strings. The reference implementation mixes the two -- range() uses
// parameterised expressions while recent() builds its WHERE clause with
//
//     cond << "session_id='" << ssid << "' ";
//
// and ssid arrives from the client request. Two styles in one class, one of
// them injectable.
#include <string>
#include <vector>
#include <unordered_map>
#include <memory>
#include <ctime>
#include <odb/database.hxx>
#include <odb/transaction.hxx>

#include "message.hxx"
#include "message-odb.hxx"
#include "chat_session_member.hxx"
#include "chat_session_member-odb.hxx"
#include "index_backlog.hxx"
#include "index_backlog-odb.hxx"

#include "mysql.hpp"
#include "message_policy.hpp"
#include "logger.hpp"

namespace chat_im {

// A page of messages plus whether more exist behind it.
struct MessagePage {
    std::vector<Message> rows;
    bool has_more = false;
    bool ok       = false;
};

class MessageTable {
public:
    using ptr = std::shared_ptr<MessageTable>;
    explicit MessageTable(const std::shared_ptr<odb::core::database> &db) : _db(db) {}

    // ------------------------------------------------------------------ write

    // Returns a classified outcome rather than bool, so the caller can tell
    // "retry this" from "this will never work" from "already stored".
    DbResult insert(Message &msg) {
        try {
            odb::transaction t(_db->begin());
            _db->persist(msg);
            t.commit();
            return DbResult::Ok;
        } catch (const std::exception &e) {
            const DbResult r = classifyDbException(e);
            if (r == DbResult::Duplicate) {
                // Not a failure. A redelivered message hits the UNIQUE index on
                // message_id, which is precisely what makes at-least-once
                // delivery safe: the second attempt is a no-op instead of a
                // duplicate row.
                LOG_WARN("{} already stored, treating redelivery as success",
                         msg.message_id());
            } else {
                LOG_ERROR("{} insert failed ({}): {}", msg.message_id(),
                          toString(r), e.what());
            }
            return r;
        }
    }

    // insert() under the local retry policy. Duplicate is folded into Ok here
    // because for THIS table that is what it means; the classification layer
    // deliberately leaves that interpretation to the caller.
    DbResult insertWithRetry(Message &msg) {
        const DbResult r = withDbRetry([&]() { return insert(msg); },
                                       "insert " + msg.message_id());
        return (r == DbResult::Duplicate) ? DbResult::Ok : r;
    }

    // ------------------------------------------------------------------- read

    // Newest-first page of a session, optionally starting after `cursor`.
    //
    // Keyset pagination, not OFFSET: chat rows are appended at the tail at high
    // frequency while the reader scrolls backwards from it, so an offset drifts
    // under the reader and produces both duplicates and gaps. The predicate
    //
    //     create_time < :t OR (create_time = :t AND message_id < :mid)
    //
    // matches the composite index (session_id, create_time, message_id) exactly,
    // so the ordering is free and only `count` rows are read.
    MessagePage recent(const std::string &ssid, int count, const MsgCursor *cursor) {
        typedef odb::query<Message> q;
        q cond(q::session_id == ssid);
        if (cursor != nullptr) {
            cond = cond && (q::create_time < cursor->create_time() ||
                            (q::create_time == cursor->create_time() &&
                             q::message_id  <  cursor->message_id()));
        }
        return fetchPage(cond, count);
    }

    // Inclusive time range, same ordering and paging rules as recent().
    //
    // The reference implementation has no ORDER BY here at all, despite the
    // handout specifying one -- results come back in whatever order InnoDB
    // happens to produce, and there is no limit either, so a wide range returns
    // the whole conversation in a single response.
    MessagePage range(const std::string &ssid, long long start_time,
                      long long over_time, int count, const MsgCursor *cursor) {
        typedef odb::query<Message> q;
        q cond(q::session_id == ssid &&
               q::create_time >= start_time &&
               q::create_time <= over_time);
        if (cursor != nullptr) {
            cond = cond && (q::create_time < cursor->create_time() ||
                            (q::create_time == cursor->create_time() &&
                             q::message_id  <  cursor->message_id()));
        }
        return fetchPage(cond, count);
    }

    // Batch lookup by message id, for turning search hits into full rows.
    //
    // One IN(...) query, never a loop of single lookups: the caller always
    // arrives holding a whole page of ids, and fetching them one at a time is
    // the N+1 this exists to avoid.
    bool byIds(const std::vector<std::string> &ids,
               std::unordered_map<std::string, Message> *out) {
        if (ids.empty()) return true;
        try {
            typedef odb::query<Message> q;
            odb::transaction t(_db->begin());
            auto r = _db->query<Message>(q::message_id.in_range(ids.begin(), ids.end()));
            for (auto &m : r) (*out)[m.message_id()] = m;
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("batch lookup by message_id failed: {}", e.what());
            return false;
        }
    }

    // Most recent message of each of several sessions -- what a conversation
    // list needs.
    //
    // This RPC-level batch is the point: the friend service used to ask for one
    // session at a time, so fifty conversations meant fifty round trips, each of
    // which then issued its own batch calls carrying a single element. Collapsing
    // that to one call removes ~150 RPCs from opening the app.
    //
    // Inside, this still runs one small indexed query per session, all within a
    // single transaction on one pooled connection. Local queries hitting a
    // covering composite index are cheap in a way cross-process calls are not,
    // so the remaining fan-out is a different order of problem. Collapsing it
    // further needs a window function (ROW_NUMBER() OVER (PARTITION BY ...)),
    // which means dropping to a native query or an ODB view -- worth doing when
    // session counts get large, not before.
    bool lastPerSession(const std::vector<std::string> &ssids,
                        std::unordered_map<std::string, Message> *out) {
        if (ssids.empty()) return true;
        try {
            typedef odb::query<Message> q;
            odb::transaction t(_db->begin());
            for (const auto &ssid : ssids) {
                q cond(q::session_id == ssid);
                cond += "ORDER BY" + q::create_time + "DESC," + q::message_id + "DESC LIMIT 1";
                auto r = _db->query<Message>(cond);
                auto i = r.begin();
                if (i != r.end()) (*out)[ssid] = *i;
                // A session with no messages is simply absent from the map --
                // a brand new conversation is not an error.
            }
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("last-message lookup failed: {}", e.what());
            return false;
        }
    }

    // Startup gate: one trivial indexed lookup, purely to prove the table is
    // reachable and shaped the way this code expects.
    //
    // Without it, a missing table or a renamed column is discovered by the first
    // message off the queue -- which classifies as Systemic and takes the
    // process down anyway, except now it happens under load, with a message in
    // hand, minutes or hours after the bad deployment went out. The cost of
    // learning it at startup instead is one query against a unique index.
    bool probe() {
        try {
            odb::transaction t(_db->begin());
            auto r = _db->query<Message>(odb::query<Message>::message_id == "__probe__");
            (void)(r.begin() == r.end());
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("message table probe failed: {}", e.what());
            return false;
        }
    }

    // Test/maintenance helper: drop every message of a session.
    bool removeSession(const std::string &ssid) {
        try {
            odb::transaction t(_db->begin());
            _db->erase_query<Message>(odb::query<Message>::session_id == ssid);
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("failed to remove messages of {}: {}", ssid, e.what());
            return false;
        }
    }

private:
    // Requests count+1 rows and drops the extra one, which answers has_more
    // without a second COUNT query.
    MessagePage fetchPage(odb::query<Message> cond, int count) {
        MessagePage page;
        typedef odb::query<Message> q;
        try {
            cond += "ORDER BY" + q::create_time + "DESC," + q::message_id +
                    "DESC LIMIT " + std::to_string(count + 1);
            odb::transaction t(_db->begin());
            for (auto &m : _db->query<Message>(cond)) page.rows.push_back(m);
            t.commit();
        } catch (const std::exception &e) {
            LOG_ERROR("page query failed: {}", e.what());
            return page;  // ok stays false
        }
        if (static_cast<int>(page.rows.size()) > count) {
            page.has_more = true;
            page.rows.resize(count);
        }
        // Queried newest-first so LIMIT takes the right end; handed back
        // oldest-first so the client can append without reversing.
        std::reverse(page.rows.begin(), page.rows.end());
        page.ok = true;
        return page;
    }

    std::shared_ptr<odb::core::database> _db;
};

// ============================================================================
//  Session membership -- the authorization check
// ============================================================================

// ⚠️ Reads a table owned by the friend service. See odb/chat_session_member.hxx.
// TODO(friend-service): replace with an RPC once that service exists.
class ChatSessionMemberTable {
public:
    using ptr = std::shared_ptr<ChatSessionMemberTable>;
    explicit ChatSessionMemberTable(const std::shared_ptr<odb::core::database> &db)
        : _db(db) {}

    // Returns false both when the user is not a member and when the check could
    // not be performed. Failing closed is the only safe default for an
    // authorization check: an error must never read as permission.
    bool isMember(const std::string &ssid, const std::string &uid) {
        try {
            typedef odb::query<ChatSessionMember> q;
            odb::transaction t(_db->begin());
            auto r = _db->query<ChatSessionMember>(q::session_id == ssid &&
                                                   q::user_id == uid);
            const bool found = (r.begin() != r.end());
            t.commit();
            return found;
        } catch (const std::exception &e) {
            LOG_ERROR("membership check failed for {}/{}: {}", ssid, uid, e.what());
            return false;
        }
    }

    // See MessageTable::probe(). This one matters even more, because a failure
    // here does not stop the service -- it silently denies every read, since the
    // check fails closed.
    bool probe() {
        try {
            typedef odb::query<ChatSessionMember> q;
            odb::transaction t(_db->begin());
            auto r = _db->query<ChatSessionMember>(q::session_id == "__probe__");
            (void)(r.begin() == r.end());
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("chat_session_member table probe failed: {}", e.what());
            return false;
        }
    }

    bool add(const std::string &ssid, const std::string &uid) {
        try {
            ChatSessionMember m(ssid, uid);
            odb::transaction t(_db->begin());
            _db->persist(m);
            t.commit();
            return true;
        } catch (const std::exception &e) {
            // Already a member is not a failure.
            return classifyDbException(e) == DbResult::Duplicate;
        }
    }

private:
    std::shared_ptr<odb::core::database> _db;
};

// ============================================================================
//  Index backlog -- messages stored but not searchable yet
// ============================================================================

class IndexBacklogTable {
public:
    using ptr = std::shared_ptr<IndexBacklogTable>;
    explicit IndexBacklogTable(const std::shared_ptr<odb::core::database> &db)
        : _db(db) {}

    // Records (or re-records) an indexing failure.
    //
    // message_id is the primary key, so a repeat failure updates the existing
    // row and bumps the attempt count instead of appending another one: the
    // backlog holds one entry per message however many times indexing is
    // retried, which keeps its size meaningful as a monitoring signal.
    bool record(const std::string &mid, const std::string &error) {
        // Truncated first: the text comes from a client library and is of
        // unknown length, and letting MySQL reject an oversized value would
        // turn "indexing failed" into "recording the failure failed too".
        const std::string err = truncateUtf8(error, 255);
        const long long now = static_cast<long long>(::time(nullptr));
        try {
            odb::transaction t(_db->begin());
            std::unique_ptr<IndexBacklog> existing(_db->find<IndexBacklog>(mid));
            if (existing) {
                existing->attempts(existing->attempts() + 1);
                existing->failed_at(now);
                existing->last_error(err);
                _db->update(*existing);
            } else {
                IndexBacklog entry(mid, now, err);
                _db->persist(entry);
            }
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("failed to record index backlog for {}: {}", mid, e.what());
            return false;
        }
    }

    // Reads one entry back. A repair job needs the reason as well as the id --
    // "the index did not exist yet" and "the write was rejected" call for
    // different handling -- and it is what lets a test assert that the right
    // reason was recorded rather than merely that something was.
    std::unique_ptr<IndexBacklog> find(const std::string &mid) {
        try {
            odb::transaction t(_db->begin());
            std::unique_ptr<IndexBacklog> entry(_db->find<IndexBacklog>(mid));
            t.commit();
            return entry;
        } catch (const std::exception &e) {
            LOG_ERROR("failed to read index backlog for {}: {}", mid, e.what());
            return nullptr;
        }
    }

    // See MessageTable::probe(). The backlog is the last line of defence for an
    // indexing failure, so it being unusable is worth knowing about before the
    // first message rather than during the first Elasticsearch outage.
    bool probe() {
        try {
            odb::transaction t(_db->begin());
            auto r = _db->query<IndexBacklog>(
                odb::query<IndexBacklog>::message_id == "__probe__");
            (void)(r.begin() == r.end());
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("index backlog table probe failed: {}", e.what());
            return false;
        }
    }

    bool clear(const std::string &mid) {
        try {
            odb::transaction t(_db->begin());
            _db->erase_query<IndexBacklog>(odb::query<IndexBacklog>::message_id == mid);
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("failed to clear index backlog for {}: {}", mid, e.what());
            return false;
        }
    }

    // Size of the backlog: the number worth alerting on.
    std::size_t pending() {
        try {
            odb::transaction t(_db->begin());
            std::size_t n = 0;
            for (auto &e : _db->query<IndexBacklog>()) { (void)e; ++n; }
            t.commit();
            return n;
        } catch (const std::exception &e) {
            LOG_ERROR("failed to count index backlog: {}", e.what());
            return 0;
        }
    }

private:
    std::shared_ptr<odb::core::database> _db;
};

}  // namespace chat_im
