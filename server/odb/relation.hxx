#pragma once
// Persistent object for the `relation` table: who is a friend of whom.
//
// ── Two rows per friendship, not one ───────────────────────────────────────
//
// Becoming friends inserts BOTH (a,b) and (b,a). The alternative -- one row per
// pair plus an OR in every query -- looks cheaper by half the storage and is
// worse in the only dimension that matters here: "who are my friends" becomes
//
//     WHERE user_id = ? OR peer_id = ?
//
// which no single index can serve, so it degrades to a scan as the table grows.
// With two rows it is one point lookup on a composite index, and the friend id
// is the second column of that index, so the query is index-only.
//
// The cost is that the two rows must be written and deleted together. That is
// one transaction, and it is the same transaction the surrounding operation
// needs anyway.
//
// ── The unique constraint is not decoration ────────────────────────────────
//
// ⚠️ The reference declares only a plain index on user_id, so nothing stops a
// second copy of the same friendship. Two paths reach that: both users accepting
// each other's simultaneous applications, and any retry of an accept. Duplicate
// rows do not break "are we friends" -- they break every count and every list
// built from it, and they are invisible until someone notices a friend appearing
// twice.
#include <string>
#include <odb/core.hxx>

namespace chat_im {

#pragma db object table("relation")
class Relation {
public:
    Relation() = default;
    Relation(const std::string &uid, const std::string &pid, long long ctime)
        : _user_id(uid), _peer_id(pid), _create_time(ctime) {}

    const std::string &user_id() const { return _user_id; }
    void user_id(const std::string &v) { _user_id = v; }

    const std::string &peer_id() const { return _peer_id; }
    void peer_id(const std::string &v) { _peer_id = v; }

    long long create_time() const { return _create_time; }
    void create_time(long long v) { _create_time = v; }

private:
    friend class odb::access;

    // Surrogate key so InnoDB appends rows in insertion order rather than
    // scattering writes across the clustered index by a random string.
    #pragma db id auto
    unsigned long long _id;

    #pragma db type("VARCHAR(64)")
    std::string _user_id;

    #pragma db type("VARCHAR(64)")
    std::string _peer_id;

    // Milliseconds since epoch, from nowMs() -- the same unit as every other
    // timestamp in this project. Also the ordering key for the friend list, and
    // therefore half of its pagination cursor.
    long long _create_time;

    // ★ The pair is unique. This is what makes "add a friend" safe to retry:
    // the second insert collides instead of appending, and the caller maps the
    // collision to the same answer the first attempt gave.
    //
    // user_id first because every read filters on it; peer_id second so the
    // friend-list query never leaves the index.
    #pragma db index("relation_pair_i") unique members(_user_id, _peer_id)

    // Ordering within one user's friends, for the keyset cursor.
    #pragma db index("relation_user_time_i") members(_user_id, _create_time)
};

}  // namespace chat_im
