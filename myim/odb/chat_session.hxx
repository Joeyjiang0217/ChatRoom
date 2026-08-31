#pragma once
// Persistent object for `chat_session`: a conversation, single or group.
//
// One table for both kinds, with a discriminator, rather than a "group" concept
// alongside a separate notion of one-to-one chat. The message and transmit
// services then need to know about exactly one thing -- a chat_session_id -- and
// neither has any reason to care how many members it has. That decision comes
// from the course material and it is the right one; it is why message.proto has
// no "is this a group" anywhere in it.
//
// ── ★ `pair_key`: the single-chat invariant, in the database ───────────────
//
// For a SINGLE session, `pair_key` is the two member ids sorted and joined:
//
//     pair_key = min(a,b) + '|' + max(a,b)
//
// and it is UNIQUE. Three things follow, and all three are defects in the
// reference implementation:
//
//   1. "At most one single session per pair" becomes an invariant the database
//      enforces, not a convention every query has to trust. The reference
//      creates the session with a fresh uuid() on every accepted application,
//      so when two people accept each other's simultaneous applications it
//      quietly ends up with two sessions for the same pair.
//
//   2. Finding the session for a pair is one point lookup. The reference does a
//      three-table join (chat_session x chat_session_member x chat_session_member)
//      through an ODB view, and then calls query_one on it -- which throws when
//      the duplicate above exists, and returns a null pointer when the pair has
//      no session. ⚠️ The reference dereferences that pointer without checking,
//      so asking to remove a friend who is not one crashes the process.
//
//   3. The PEER of a single session is derivable from the session row itself, so
//      rendering a conversation list needs no second query against the member
//      table -- the id of the other member is the half of pair_key that is not
//      the caller.
//
// ⚠️ NULL for group sessions, never "". A MySQL unique index permits any number
// of NULLs but only one empty string, so writing "" would let the FIRST group be
// created and make every one after it collide -- surfacing as an opaque
// duplicate-key error. (Same trap as the nullable columns in odb/user.hxx.)
#include <string>
#include <odb/core.hxx>
#include <odb/nullable.hxx>

#include "chat_session_member.hxx"

namespace chat_im {

#pragma db object table("chat_session")
class ChatSession {
public:
    // ⚠️ There is deliberately NO enum declared here.
    //
    // The discriminator has exactly one definition, `chat_im::SessionKind` in
    // friend.proto, and this column stores its numeric value -- the same
    // arrangement odb/message.hxx uses for MessageType. An enum here would be a
    // second definition of the same name in the same namespace as the generated
    // one, so any translation unit including both this model and friend.pb.h
    // would fail to compile; naming it differently would instead leave two
    // sources of truth for a value that is already persisted.
    //
    // ★ Values are FROZEN: they are in the database. friend_policy.hpp carries a
    // static_assert tying these constants to the proto enumerators, so the pair
    // cannot drift silently.
    static constexpr unsigned char kKindSingle = 0;
    static constexpr unsigned char kKindGroup  = 1;

    ChatSession() = default;

    // Group session: a name, no pair key.
    ChatSession(const std::string &ssid, const std::string &name,
                const std::string &creator, long long ctime)
        : _session_id(ssid), _name(name), _kind(kKindGroup),
          _creator_id(creator), _create_time(ctime) {}

    // Single session: a pair key, no name -- the display name is the peer's
    // nickname, which lives in the user service and changes without this row
    // changing.
    ChatSession(const std::string &ssid, const std::string &pair_key, long long ctime)
        : _session_id(ssid), _kind(kKindSingle),
          _pair_key(pair_key), _create_time(ctime) {}

    const std::string &session_id() const { return _session_id; }
    void session_id(const std::string &v) { _session_id = v; }

    unsigned char kind() const { return _kind; }
    void kind(unsigned char v) { _kind = v; }
    bool isSingle() const { return _kind == kKindSingle; }
    bool isGroup() const { return _kind == kKindGroup; }

    std::string name() const { return _name ? *_name : std::string(); }
    void name(const std::string &v) { _name = v; }

    bool hasPairKey() const { return static_cast<bool>(_pair_key); }
    std::string pair_key() const { return _pair_key ? *_pair_key : std::string(); }
    void pair_key(const std::string &v) { _pair_key = v; }

    std::string creator_id() const { return _creator_id ? *_creator_id : std::string(); }
    void creator_id(const std::string &v) { _creator_id = v; }

    long long create_time() const { return _create_time; }
    void create_time(long long v) { _create_time = v; }

private:
    friend class odb::access;

    #pragma db id auto
    unsigned long long _id;

    #pragma db type("VARCHAR(64)") unique
    std::string _session_id;

    // NULL for single sessions: their name is the peer's nickname, resolved per
    // request. Storing a copy here would be a second source of truth for a
    // value the user service owns and can change at any time.
    #pragma db type("VARCHAR(64)")
    odb::nullable<std::string> _name;

    #pragma db type("TINYINT")
    unsigned char _kind;  // chat_im::SessionKind from friend.proto

    // min(a,b) + '|' + max(a,b) for single sessions, NULL for groups.
    //
    // 129 = 64 + 1 + 64, so it holds a pair of ids at the project's maximum id
    // length. Ids are 22 characters of [0-9a-f-] (see utils.hpp), so '|' can
    // never occur inside one and the two halves are unambiguous.
    #pragma db type("VARCHAR(129)") unique
    odb::nullable<std::string> _pair_key;

    // Who created a group. NULL for single sessions, which nobody creates
    // deliberately. Not used to grant any permission today -- there is no role
    // model -- but a group whose creator cannot be named afterwards can never
    // acquire one either.
    #pragma db type("VARCHAR(64)")
    odb::nullable<std::string> _creator_id;

    long long _create_time;
};

// One row per (user, session) pair: the sessions a given user belongs to, with
// the session's own columns.
//
// ★ A view rather than two queries, because this is the ONE read in this service
// where the ordering key and the filter live in different tables. The filter is
// `csm.user_id = ?` and the order is `css.create_time DESC` -- doing it in two
// steps means reading EVERY session id the user belongs to, in full, before
// anything can be ordered or limited. That is unbounded work per request for a
// list the caller asked to be paginated.
//
// As a join it is one indexed query: `member_user_i` locates the user's rows,
// the session id joins to the primary key, and the cursor predicate plus LIMIT
// are applied by the database.
//
// ⚠️ The ordering is by session CREATION time, not by last-message time, which
// is what a chat client actually wants. Last-message time lives in the message
// service, so ordering by it would mean either duplicating that state here (a
// second source of truth that must be kept current on every message) or sorting
// after fetching everything (the unbounded read again). Creation order is stable
// and indexable; reordering by activity is left to the client, which has the
// previews. See notes for why this is a knowing trade rather than an oversight.
#pragma db view object(ChatSessionMember = csm)                 object(ChatSession = css : csm::_session_id == css::_session_id)                 query((?))
struct UserChatSession {
    #pragma db column(css::_session_id)
    std::string session_id;

    #pragma db column(css::_kind)
    unsigned char kind;

    #pragma db column(css::_name)
    odb::nullable<std::string> name;

    #pragma db column(css::_pair_key)
    odb::nullable<std::string> pair_key;

    #pragma db column(css::_create_time)
    long long create_time;
};

}  // namespace chat_im
