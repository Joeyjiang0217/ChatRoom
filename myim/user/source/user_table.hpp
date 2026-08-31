#pragma once
// Data access for the two tables the user service owns.
//
// Every query is built with odb::query expressions and bound parameters, never
// by concatenating strings. The reference builds its batch lookup by hand --
//
//     ss << "'" << uid << "',";  ...  _db->query<User>(condition)
//
// -- with ids that arrive from the caller, on an interface reachable by anyone
// who can open the port. That is SQL injection into a table holding every
// account, and the same routine also returns partially-filled results when it
// throws mid-iteration, so a truncated answer is indistinguishable from a
// complete one.
#include <memory>
#include <string>
#include <vector>

#include <odb/database.hxx>
#include <odb/transaction.hxx>

#include "user.hxx"
#include "user-odb.hxx"
#include "user_index_backlog.hxx"
#include "user_index_backlog-odb.hxx"

#include "logger.hpp"
#include "mysql.hpp"

namespace chat_im {

// A lookup that failed is not a lookup that found nothing.
//
// ⚠️ This distinction is the whole reason for this type. The reference returns a
// null pointer for both, so when MySQL is down its login tells every user
// "wrong username or password" and its profile read says "user not found".
// Operators chasing an outage see a wall of authentication failures instead of
// a database alert, and because those paths also never set a controller error,
// brpc's own metrics stay clean throughout.
enum class Lookup { Found, NotFound, Unavailable };

struct UserLookup {
    Lookup status = Lookup::Unavailable;  // fail-closed default
    std::shared_ptr<User> user;

    bool found() const { return status == Lookup::Found && user != nullptr; }
    bool unavailable() const { return status == Lookup::Unavailable; }
};

class UserTable {
public:
    using ptr = std::shared_ptr<UserTable>;

    explicit UserTable(const std::shared_ptr<odb::core::database> &db) : _db(db) {}

    DbResult insert(User &user) {
        try {
            odb::transaction t(_db->begin());
            _db->persist(user);
            t.commit();
            return DbResult::Ok;
        } catch (const std::exception &e) {
            const DbResult r = classifyDbException(e);
            if (r != DbResult::Duplicate) {
                LOG_ERROR("insert user {} failed ({}): {}", user.user_id(),
                          toString(r), e.what());
            }
            return r;
        }
    }

    DbResult update(User &user) {
        try {
            odb::transaction t(_db->begin());
            _db->update(user);
            t.commit();
            return DbResult::Ok;
        } catch (const std::exception &e) {
            const DbResult r = classifyDbException(e);
            if (r != DbResult::Duplicate) {
                LOG_ERROR("update user {} failed ({}): {}", user.user_id(),
                          toString(r), e.what());
            }
            return r;
        }
    }

    UserLookup byUserId(const std::string &uid) {
        return queryOne(odb::query<User>::user_id == uid, "user_id");
    }
    UserLookup byUsername(const std::string &username) {
        return queryOne(odb::query<User>::username == username, "username");
    }
    UserLookup byPhone(const std::string &phone) {
        return queryOne(odb::query<User>::phone == phone, "phone");
    }

    // Batch lookup.
    //
    // Returns whatever resolved. Ids that do not exist are simply absent, which
    // is what the contract promises: a chat session referring to a deleted
    // account must still render its other members. The reference instead
    // compares result count against request count and fails the WHOLE batch on
    // any mismatch -- so one missing user makes an entire conversation
    // unreadable, and passing the same id twice does it too, because SQL IN
    // de-duplicates.
    bool multiByUserId(const std::vector<std::string> &uids,
                       std::vector<std::shared_ptr<User>> *out) {
        out->clear();
        if (uids.empty()) return true;  // not an error; there is nothing to fetch
        try {
            odb::transaction t(_db->begin());
            // in_range takes the values as bound parameters. There is no string
            // building anywhere on this path.
            auto r = _db->query<User>(
                odb::query<User>::user_id.in_range(uids.begin(), uids.end()));
            std::vector<std::shared_ptr<User>> found;
            for (auto it = r.begin(); it != r.end(); ++it) {
                found.push_back(std::make_shared<User>(*it));
            }
            t.commit();
            // Published only after the transaction commits, so a throw part way
            // through cannot hand the caller a truncated list that looks whole.
            *out = std::move(found);
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("batch user lookup of {} ids failed: {}", uids.size(), e.what());
            return false;
        }
    }

    // Startup gate. MySQL holds the only authoritative copy of every account,
    // so a service that cannot reach it has nothing to serve and must refuse to
    // start rather than answer "no such user" to everyone.
    bool probe() {
        try {
            odb::transaction t(_db->begin());
            auto r = _db->query<User>(odb::query<User>::user_id == "__probe__");
            (void)(r.begin() == r.end());
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("user table probe failed: {}", e.what());
            return false;
        }
    }

private:
    UserLookup queryOne(const odb::query<User> &q, const char *by) {
        UserLookup res;
        try {
            odb::transaction t(_db->begin());
            auto found = _db->query_one<User>(q);
            t.commit();
            if (found) {
                res.status = Lookup::Found;
                res.user   = std::make_shared<User>(*found);
            } else {
                res.status = Lookup::NotFound;
            }
        } catch (const std::exception &e) {
            LOG_ERROR("user lookup by {} failed: {}", by, e.what());
            res.status = Lookup::Unavailable;
        }
        return res;
    }

    std::shared_ptr<odb::core::database> _db;
};

// Work list of users whose Elasticsearch document is missing or stale.
class UserIndexBacklogTable {
public:
    using ptr = std::shared_ptr<UserIndexBacklogTable>;

    explicit UserIndexBacklogTable(const std::shared_ptr<odb::core::database> &db)
        : _db(db) {}

    // Upsert by user id: one row per user however often indexing is retried.
    bool record(const std::string &uid, long long failed_at, const std::string &err) {
        // Truncated here rather than at the driver: this is diagnostic text of
        // unknown length from a client library, and letting MySQL reject it
        // would turn "indexing failed" into "recording the failure also failed".
        std::string reason = err.size() > 250 ? err.substr(0, 250) : err;
        try {
            odb::transaction t(_db->begin());
            auto existing = _db->find<UserIndexBacklog>(uid);
            if (existing) {
                existing->attempts(existing->attempts() + 1);
                existing->failed_at(failed_at);
                existing->last_error(reason);
                _db->update(*existing);
            } else {
                UserIndexBacklog row(uid, failed_at, reason);
                _db->persist(row);
            }
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("recording index backlog for {} failed: {}", uid, e.what());
            return false;
        }
    }

    bool remove(const std::string &uid) {
        try {
            odb::transaction t(_db->begin());
            _db->erase_query<UserIndexBacklog>(
                odb::query<UserIndexBacklog>::user_id == uid);
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("clearing index backlog for {} failed: {}", uid, e.what());
            return false;
        }
    }

    bool pending(int limit, std::vector<std::string> *out) {
        out->clear();
        try {
            odb::transaction t(_db->begin());
            auto r = _db->query<UserIndexBacklog>(
                "ORDER BY " + odb::query<UserIndexBacklog>::failed_at +
                " LIMIT " + std::to_string(limit));
            for (auto it = r.begin(); it != r.end(); ++it) out->push_back(it->user_id());
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("reading index backlog failed: {}", e.what());
            return false;
        }
    }

    bool probe() {
        try {
            odb::transaction t(_db->begin());
            auto r = _db->query<UserIndexBacklog>(
                odb::query<UserIndexBacklog>::user_id == "__probe__");
            (void)(r.begin() == r.end());
            t.commit();
            return true;
        } catch (const std::exception &e) {
            LOG_ERROR("user index backlog probe failed: {}", e.what());
            return false;
        }
    }

private:
    std::shared_ptr<odb::core::database> _db;
};

}  // namespace chat_im
