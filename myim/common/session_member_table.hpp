#pragma once
// Data access for `chat_session_member`: who belongs to which chat session.
//
// ⚠️ This table BELONGS TO THE FRIEND SERVICE, which is not implemented yet. It
// is created and read here as a stand-in. Two services now read it (message, to
// authorize reads; transmit, to authorize sends and to compute delivery
// targets), which is precisely why it lives in common/ rather than inside
// either one.
// TODO(friend-service): replace both readers with an RPC and move ownership of
// the table -- at which point this header goes away.
//
// ★ Why the read API is shaped the way it is:
//
// The membership of a session answers TWO questions from ONE query --
//   "who should receive this message?"      (delivery)
//   "is the sender allowed to post here?"   (authorization)
// -- and the reference implementation asks only the first, despite holding the
// answer to both. The result is that any logged-in user who learns a
// chat_session_id can post into a group they do not belong to, and the message
// is persisted and pushed to every real member. listMembers() below returns the
// list once and lets the caller settle both questions off it.
#include <memory>
#include <string>
#include <vector>
#include <odb/database.hxx>
#include <odb/transaction.hxx>

#include "chat_session_member.hxx"
#include "chat_session_member-odb.hxx"

#include "logger.hpp"
#include "mysql.hpp"

namespace chat_im {

// Three outcomes, not two.
//
// "Not a member" and "could not find out" have to stay apart all the way to the
// client, because the correct client behaviour is opposite in each case: the
// first must not be retried (it will fail identically forever), the second must
// be (it is transient). Collapsing them into one bool tells a client to give up
// on a request that would have worked a second later.
//
// The reference implementation collapses them further still -- its members()
// catches the exception, logs, and returns an EMPTY VECTOR, indistinguishable
// from a session that legitimately has no members. Nothing downstream checks,
// so a database blip yields success=true with an empty delivery list: the
// sender is told the message went out, it is persisted, and not one recipient
// is notified. Success rate stays at 100%, no error is logged, and the only
// symptom is users saying "he never replied".
enum class MemberLookup {
    Ok,           // the query ran; `ids` is the complete membership
    Unavailable,  // the query could not be performed; `ids` means nothing
};

struct MemberList {
    // Defaults to Unavailable on purpose: a default-constructed result is
    // "unknown", never "empty and fine". Fail-closed has to be the state you get
    // when you forget, not the one you have to remember to ask for.
    MemberLookup status = MemberLookup::Unavailable;
    std::vector<std::string> ids;

    bool ok() const { return status == MemberLookup::Ok; }

    bool contains(const std::string &uid) const {
        for (const auto &id : ids) {
            if (id == uid) return true;
        }
        return false;
    }
};

class ChatSessionMemberTable {
public:
    using ptr = std::shared_ptr<ChatSessionMemberTable>;
    explicit ChatSessionMemberTable(const std::shared_ptr<odb::core::database> &db)
        : _db(db) {}

    // Every member of a session, or an explicit "I could not check".
    //
    // A linear scan of one session's rows: bounded by group size, covered by the
    // unique index on (session_id, user_id), and it is the same query that would
    // be needed for the membership test alone.
    MemberList listMembers(const std::string &ssid) {
        MemberList out;
        try {
            typedef odb::query<ChatSessionMember> q;
            odb::transaction t(_db->begin());
            auto r = _db->query<ChatSessionMember>(q::session_id == ssid);
            for (auto i = r.begin(); i != r.end(); ++i) {
                out.ids.push_back(i->user_id());
            }
            t.commit();
            out.status = MemberLookup::Ok;
        } catch (const std::exception &e) {
            LOG_ERROR("member lookup failed for session {}: {}", ssid, e.what());
            out.ids.clear();  // never hand back a partial list labelled complete
        }
        return out;
    }

    // Returns false both when the user is not a member and when the check could
    // not be performed. Failing closed is the only safe default for an
    // authorization check: an error must never read as permission.
    //
    // Kept for the message service's read path, which only needs the yes/no.
    // Callers that also need the member list should use listMembers() -- one
    // query, both answers.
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

    // Cheap reachability + schema check for startup. This one matters more than
    // a plain connection test, because a failure here does not stop either
    // service outright -- it silently denies every request, since the checks
    // above fail closed.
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

}  // namespace chat_im
