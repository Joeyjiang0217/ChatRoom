#pragma once
// Persistent object for `friend_apply`: a friend request and how it was settled.
//
// ── ★ The row is UPDATED when settled, never deleted ───────────────────────
//
// This is the single most important decision in this file, and it is where the
// reference implementation goes wrong:
//
//     // reference: FriendAddProcess, step 3
//     ret = _mysql_apply->remove(pid, uid);   // the event is now GONE
//     ... then insert the relation, the session, and the members ...
//
// Deleting the evidence first makes the whole operation unrepeatable. brpc
// retries a connection reset by default, and the second attempt finds no
// application: it answers "no such friend request" while the first attempt had
// already succeeded. The client is told the request failed; the two are friends.
//
// Keeping the row with a status makes the transition OBSERVABLE, so a retry can
// be answered correctly -- "this event is already accepted, here is the session
// it produced". The status is also the only way to distinguish "never applied"
// from "applied and was rejected", which is what any cooldown or audit needs.
//
// ── One application per direction, forever ─────────────────────────────────
//
// UNIQUE(user_id, peer_id) means re-applying is an UPDATE of the existing row
// back to Pending, not a second row. The reference has no such constraint and
// its duplicate check is a separate SELECT, so two concurrent applications both
// pass the check and both insert.
//
// ⚠️ Note it is a DIRECTED pair: A->B and B->A are two different rows, and both
// can be Pending at once (two people applying to each other). That is a real
// state, not an error -- and it is exactly the case that produces two chat
// sessions in the reference, because nothing there keys the session by the pair.
#include <string>
#include <odb/core.hxx>

namespace chat_im {

// Persisted as TINYINT. ★ Values are FROZEN: they are in the database.
enum class ApplyStatus : unsigned char {
    Pending  = 0,
    Accepted = 1,
    Rejected = 2,
};

// `optimistic` because settling an application is a read-modify-write: load the
// row, check it is still Pending, write the new status back. Two clicks on
// "accept" -- or a click and a retry -- would otherwise both read Pending and
// both write, and if one was an accept and the other a reject the last writer
// wins silently. With a version column the loser throws odb::object_changed,
// which classifyDbException maps to Retry, and the retry re-reads and reports
// what the row is ALREADY settled to. That is what makes the RPC idempotent
// rather than merely usually-idempotent.
#pragma db object table("friend_apply") optimistic
class FriendApply {
public:
    FriendApply() = default;
    FriendApply(const std::string &eid, const std::string &uid,
                const std::string &pid, long long now)
        : _event_id(eid), _user_id(uid), _peer_id(pid),
          _status(static_cast<unsigned char>(ApplyStatus::Pending)),
          _create_time(now), _update_time(now) {}

    const std::string &event_id() const { return _event_id; }
    void event_id(const std::string &v) { _event_id = v; }

    // The applicant.
    const std::string &user_id() const { return _user_id; }
    void user_id(const std::string &v) { _user_id = v; }

    // The one who must answer.
    const std::string &peer_id() const { return _peer_id; }
    void peer_id(const std::string &v) { _peer_id = v; }

    ApplyStatus status() const { return static_cast<ApplyStatus>(_status); }
    void status(ApplyStatus v) { _status = static_cast<unsigned char>(v); }

    long long create_time() const { return _create_time; }
    void create_time(long long v) { _create_time = v; }

    long long update_time() const { return _update_time; }
    void update_time(long long v) { _update_time = v; }

private:
    friend class odb::access;

    #pragma db id auto
    unsigned long long _id;

    // Minted by uuid() when the application is first created, and STABLE for
    // the life of the row -- re-applying reuses it. The client presents it back
    // to settle the application, which makes that call idempotent with a key
    // that was generated outside the retried operation.
    #pragma db type("VARCHAR(64)") unique
    std::string _event_id;

    #pragma db type("VARCHAR(64)")
    std::string _user_id;

    #pragma db type("VARCHAR(64)")
    std::string _peer_id;

    #pragma db type("TINYINT")
    unsigned char _status;  // chat_im::ApplyStatus

    long long _create_time;
    long long _update_time;

    // At most one application per direction; see the header comment.
    #pragma db index("apply_pair_i") unique members(_user_id, _peer_id)

    // "The pending applications addressed to me, oldest first" -- the only read
    // path that is not by event_id or by pair. create_time is in the index so
    // the paginated list is served without a sort.
    #pragma db index("apply_inbox_i") members(_peer_id, _status, _create_time)

    // Bumped by ODB on every successful update; an update's WHERE clause carries
    // the value the object was loaded with.
    #pragma db version
    unsigned long long _version;
};

}  // namespace chat_im
