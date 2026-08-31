#pragma once
// Rules and derivations for the friend service: pure functions over strings and
// id lists. No storage, no network, no clock.
//
// They live apart from the handlers so the whole rule set is testable with
// nothing running -- which matters here because two of them (the pair key and
// the member-list normalisation) are what make the service's database invariants
// hold, and an invariant that is only exercised through a live MySQL is an
// invariant nobody exhausts.
#include <algorithm>
#include <cstddef>
#include <string>
#include <unordered_set>
#include <vector>

#include "chat_session.hxx"
#include "friend.pb.h"
#include "text_policy.hpp"
#include "utils.hpp"

namespace chat_im {

// ★ The persisted discriminator and the wire enum, tied together at compile
// time. The ODB model cannot include the generated header, so this is the one
// place both are visible -- and a static_assert here fails the build rather than
// letting a renumbered enumerator quietly reinterpret every stored row.
static_assert(static_cast<int>(ChatSession::kKindSingle) == static_cast<int>(SessionKind::SINGLE),
              "chat_session.kind and friend.proto SessionKind disagree about SINGLE");
static_assert(static_cast<int>(ChatSession::kKindGroup) == static_cast<int>(SessionKind::GROUP),
              "chat_session.kind and friend.proto SessionKind disagree about GROUP");

// ── Bounds ─────────────────────────────────────────────────────────────────

// ★ Page size is capped BELOW the user service's batch limit, not at it.
//
// Every page of every list here needs exactly one GetMultiUserInfo call to turn
// ids into profiles, and that RPC refuses batches over 100. A page size equal to
// that limit would work until the day a page also had to resolve something else
// -- a group's creator, an applicant -- and then fail at the boundary only, for
// the largest pages only. Half the limit leaves the headroom where it is cheap.
inline constexpr int kMaxPageSize = 50;

// A group is a conversation, so it needs at least two people in it. One member
// is not a group, it is a note to self with a name.
inline constexpr size_t kMinGroupMembers = 2;

// Bounded because every member of a group is a row written in one transaction,
// and because the member list of a group is fetched a page at a time by
// GetChatSessionMember -- an unbounded group makes that paging unbounded too.
inline constexpr size_t kMaxGroupMembers = 200;

inline constexpr size_t kMaxSessionNameLen = 32;   // code points, matches VARCHAR(64)
inline constexpr size_t kMaxSearchKeyword  = 64;   // code points
inline constexpr int    kMaxSearchSize     = 50;

// The separator inside a pair key. Ids are 22 characters of [0-9a-f-] (see
// utils.hpp), so this character can never occur inside one.
inline constexpr char kPairSeparator = '|';

// ── Pair key ───────────────────────────────────────────────────────────────

// The identity of a one-to-one conversation, independent of who created it.
//
// ★ Sorted, so pairKey(a,b) == pairKey(b,a). That is the whole point: the two
// users may accept each other's applications simultaneously, on two different
// instances, and both will derive the SAME key -- so the unique index on the
// column lets exactly one session exist and the loser reads back the winner's.
//
// The reference implementation mints a fresh uuid() for the session on every
// accepted application, so that race produces two sessions for one pair, and
// the join that later looks the pair up finds two rows where it expects one.
inline std::string pairKey(const std::string &a, const std::string &b) {
    return a < b ? a + kPairSeparator + b : b + kPairSeparator + a;
}

// The other member of a single session, given the caller.
//
// Returns "" when `self` is not one of the two halves -- which is a membership
// answer, not just a parse failure, and callers treat it as one. Deriving the
// peer from the session row means rendering a conversation list needs no second
// query against the member table.
inline std::string peerFromPairKey(const std::string &pair_key, const std::string &self) {
    const size_t sep = pair_key.find(kPairSeparator);
    if (sep == std::string::npos) return "";
    const std::string first  = pair_key.substr(0, sep);
    const std::string second = pair_key.substr(sep + 1);
    // ⚠️ A pair key with a second separator is malformed; treating the remainder
    // as one id would silently accept it.
    if (second.find(kPairSeparator) != std::string::npos) return "";
    if (self == first) return second;
    if (self == second) return first;
    return "";
}

// ── Validation ─────────────────────────────────────────────────────────────

// A user id as minted by the user service: uuid(), 22 characters. Shared with
// every other service through utils.hpp, so an id this service would accept but
// the user service would not is impossible by construction.
inline bool validUserId(const std::string &s) { return validFileId(s); }

// A session (login) id, checked for shape before any RPC is spent resolving it.
inline bool validLoginSessionId(const std::string &s) { return validSessionId(s); }

// A chat session id, minted here by uuid().
inline bool validChatSessionId(const std::string &s) { return validFileId(s); }

// An application event id, minted here by uuid().
inline bool validEventId(const std::string &s) { return validFileId(s); }

// A group name. Required, bounded, no control characters, no edge whitespace --
// the same rules as a nickname, and for the same reasons: it is displayed next
// to other people's text and it is written into logs.
inline bool validGroupName(const std::string &s) {
    const long len = utf8Length(s);
    if (len <= 0) return false;
    if (static_cast<size_t>(len) > kMaxSessionNameLen) return false;
    if (hasControlChars(s)) return false;
    if (hasEdgeWhitespace(s)) return false;
    return true;
}

inline bool validSearchKeyword(const std::string &s) {
    const long len = utf8Length(s);
    if (len <= 0 || static_cast<size_t>(len) > kMaxSearchKeyword) return false;
    return !hasControlChars(s);
}

inline bool validSearchSize(int size) { return size > 0 && size <= kMaxSearchSize; }

// Callers must ask for a page size, and may not ask for an unbounded one.
inline bool validPageSize(int size) { return size > 0 && size <= kMaxPageSize; }

// ── Member list normalisation ──────────────────────────────────────────────

enum class MemberListResult {
    Ok,
    TooFew,        // fewer than two distinct members after normalisation
    TooMany,
    MalformedId,
};

// Turns a client-supplied member list into the exact set of rows to write.
//
// ★ The creator is added here, by the service, whether or not the client
// included them. The reference implementation's contract asks the client to
// remember to include itself; a client that forgets creates a group its creator
// is not in -- invisible in their own conversation list, and with nobody able to
// administer it.
//
// Duplicates are collapsed rather than rejected: sending the same friend twice
// is a client bug with an obvious intent, and the unique index on
// (session_id, user_id) would otherwise turn it into a duplicate-key error at
// the last step of a multi-table write.
//
// ⚠️ Order is made deterministic (sorted) on purpose. It is what lets a test
// compare the produced list directly, and it makes the rows of one group land in
// a stable order -- an unordered_set's iteration order would otherwise leak into
// the database and into every response built from it.
inline MemberListResult normalizeMembers(const std::string &creator,
                                         const std::vector<std::string> &requested,
                                         std::vector<std::string> *out) {
    out->clear();
    if (!validUserId(creator)) return MemberListResult::MalformedId;

    std::unordered_set<std::string> seen;
    seen.insert(creator);
    for (const auto &id : requested) {
        // ⚠️ A malformed id fails the whole call rather than being dropped. This
        // is the opposite of the rule for batch profile READS, where a bad id
        // cannot match anything and dropping it keeps a page renderable. Here
        // the caller is stating who is to be in a group: silently leaving
        // someone out would create a different group from the one asked for.
        if (!validUserId(id)) return MemberListResult::MalformedId;
        seen.insert(id);
    }
    if (seen.size() < kMinGroupMembers) return MemberListResult::TooFew;
    if (seen.size() > kMaxGroupMembers) return MemberListResult::TooMany;

    out->assign(seen.begin(), seen.end());
    std::sort(out->begin(), out->end());
    return MemberListResult::Ok;
}

}  // namespace chat_im
