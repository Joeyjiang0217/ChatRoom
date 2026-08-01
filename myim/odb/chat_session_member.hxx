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
// TODO(friend-service): once myim/friend exists, replace the direct read with
// an RPC to it (or with membership carried in the gateway-issued credential, to
// avoid a round trip per query) and move this declaration over there.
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
};

}  // namespace chat_im
