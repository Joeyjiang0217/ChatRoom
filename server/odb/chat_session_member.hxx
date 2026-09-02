#pragma once
// Persistent object for the `chat_session_member` table: who belongs to which
// chat session.
//
// ⚠️ OWNERSHIP: this table belongs to the FRIEND service, not to this one. The
// message service only ever READS it, and only to answer one question -- "is
// the caller a member of the session they are asking about". Because the friend
// service does not exist in this repository yet, the table is declared and
// created here so the authorization check can actually run and be tested.
//
// Why authorize here at all, when the gateway already authenticated the caller:
// authentication ("who are you") terminates at the edge, authorization ("may
// you see this") cannot, because only the service owning the data knows the
// ownership rules -- the gateway has no idea which users belong to which
// session. Skipping this check is what lets any logged-in user who learns a
// chat_session_id read that entire conversation.
//
// STATUS (server/friend now exists): the friend service is the WRITER of this
// table -- it inserts members when a friend request is accepted and when a group
// is created -- and it exposes GetSessionMembers as the replacement for the
// direct read. The message and transmit services still read the table straight
// through common/session_member_table.hpp, deliberately: switching them is a
// behavioural change to two services that are already tested and green, and it
// buys nothing until service-to-service authentication exists.
// TODO(friend-service): move those two readers onto GetSessionMembers, then this
// declaration and common/session_member_table.hpp both go away.
#include <string>
#include <odb/core.hxx>

namespace chat_im {

#pragma db object table("chat_session_member")
class ChatSessionMember {
public:
    ChatSessionMember() = default;
    ChatSessionMember(const std::string &ssid, const std::string &uid)
        : _session_id(ssid), _user_id(uid) {}

    const std::string &session_id() const { return _session_id; }
    void session_id(const std::string &v) { _session_id = v; }

    const std::string &user_id() const { return _user_id; }
    void user_id(const std::string &v) { _user_id = v; }

private:
    friend class odb::access;

    #pragma db id auto
    unsigned long long _id;

    #pragma db type("VARCHAR(64)")
    std::string _session_id;

    #pragma db type("VARCHAR(64)")
    std::string _user_id;

    // UNIQUE, with session_id first because the membership check filters on it.
    // Unique rather than a plain index so the same user cannot be added to a
    // session twice -- duplicates would not break the check itself, but they
    // make every membership count wrong.
    #pragma db index("session_user_i") unique members(_session_id, _user_id)

    // The other direction: "which sessions does this user belong to", which is
    // the first query of every conversation list. The index above cannot serve
    // it -- session_id leads, so a lookup by user_id alone would scan -- and
    // reordering it is not an option either, because the membership check
    // filters on session_id and is by far the hotter path. Hence a second index
    // rather than a different one.
    #pragma db index("member_user_i") members(_user_id, _session_id)
};

}  // namespace chat_im
