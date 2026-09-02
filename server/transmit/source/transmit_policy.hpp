#pragma once
// Decision functions for the transmit service: no database, no queue, no
// network, no clock. Same reasoning as the storage service's policy header --
// the parts most worth testing exhaustively (how a message id is derived, what
// counts as a well-formed request) should not need infrastructure to test.
#include <cstdio>
#include <string>
#include <openssl/sha.h>

#include "base.pb.h"
#include "message_limits.hpp"
#include "transmit.pb.h"
#include "utils.hpp"

namespace chat_im {

// ============================================================================
//  Message id
// ============================================================================

// Length of a derived id, in hex characters. 32 hex = 128 bits, which makes an
// accidental collision irrelevant.
//
// Not the full 64 characters of a SHA-256 digest: identifier columns are
// VARCHAR(64) and validateEnvelope() rejects anything longer, so a full digest
// would sit exactly on the limit with no room for a future prefix -- and being
// exactly at a limit is how you end up one byte over it.
inline constexpr std::size_t kDerivedIdHexLen = 32;

// The idempotency key, derived rather than random.
//
// ★ This is the whole answer to "the client pressed send twice" and to "brpc
// retried because the connection dropped". The storage service already
// implements idempotency -- message_id carries a UNIQUE constraint, MySQL 1062
// is classified as Duplicate, and Duplicate is folded into success -- but that
// machinery can only fire if the second attempt arrives with the SAME id. A
// random uuid() minted inside this handler guarantees it never does: the retry
// re-enters the handler, mints a fresh id, and the unique constraint is not so
// much bypassed as never consulted.
//
// So the id is computed FROM the request instead. Retry, same inputs, same id,
// and the constraint that was always there starts doing its job -- with no
// schema change, no dedupe table, and nothing at all to change in the storage
// service.
//
// Why each input is present:
//
//   client_msg_id   the part the client keeps stable across a resend. Without
//                   it there is nothing to recognise a repeat by.
//   sender_id       ⚠️ REQUIRED FOR SAFETY, not for uniqueness. client_msg_id is
//                   attacker-controlled; if it were the id directly, a client
//                   could name any message id it liked and squat on it so the
//                   real message can never be inserted. (It could not OVERWRITE
//                   anything -- a unique-key collision fails the insert, it does
//                   not replace the row -- but denial is enough.) Mixing in the
//                   authenticated sender means a client can only ever collide
//                   with its own messages. General rule: never let untrusted
//                   input become a primary key unmodified.
//   chat_session_id forwarding the same client_msg_id into another session must
//                   produce a different message, not be swallowed as a repeat.
//
// The '\0' separators are not decoration: plain concatenation makes ("ab","c")
// and ("a","bc") identical, which is a collision built by hand.
inline std::string deriveMessageId(const std::string &chat_session_id,
                                   const std::string &sender_id,
                                   const std::string &client_msg_id) {
    std::string input;
    input.reserve(chat_session_id.size() + sender_id.size() +
                  client_msg_id.size() + 2);
    input.append(chat_session_id);
    input.push_back('\0');
    input.append(sender_id);
    input.push_back('\0');
    input.append(client_msg_id);

    unsigned char digest[SHA256_DIGEST_LENGTH];
    ::SHA256(reinterpret_cast<const unsigned char *>(input.data()), input.size(),
             digest);

    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(kDerivedIdHexLen);
    for (std::size_t i = 0; i < kDerivedIdHexLen / 2; ++i) {
        out.push_back(kHex[digest[i] >> 4]);
        out.push_back(kHex[digest[i] & 0x0f]);
    }
    return out;
}

// Picks the id for one message: derived when the client supplied a key, random
// when it did not.
//
// The fallback is a compatibility concession, and it is a real downgrade -- that
// message has no idempotency protection at all, so it is logged. A contract that
// gains a field has to keep working for callers that do not send it yet; what it
// must not do is pretend nothing was lost.
inline std::string chooseMessageId(const std::string &chat_session_id,
                                   const std::string &sender_id,
                                   const std::string &client_msg_id) {
    if (client_msg_id.empty()) return uuid();
    return deriveMessageId(chat_session_id, sender_id, client_msg_id);
}

// ============================================================================
//  Request validation
// ============================================================================

// An attachment reference must be present and must fit the column. Nothing
// more -- see the note on file_id shape below.
inline bool validateAttachment(const std::string &file_id, const char *kind,
                               std::string *why) {
    if (file_id.empty()) {
        *why = std::string(kind) + " message has empty file_id";
        return false;
    }
    if (file_id.size() > kMaxIdLen) {
        *why = std::string(kind) + " message file_id exceeds " +
               std::to_string(kMaxIdLen) + " bytes";
        return false;
    }
    return true;
}

// Everything below is checked on the SYNCHRONOUS path on purpose. Each of these
// would otherwise be caught by the storage service off the queue, where the
// verdict can only be "dead-letter it" -- long after the sender was told the
// message was sent. Checking here converts a message that silently disappears
// into an error the sender can see and act on.
inline bool validateNewMessageReq(const NewMessageReq &req, std::string *why) {
    if (req.user_id().empty()) {
        // Not "unauthorized" -- unauthenticated. The gateway fills this in after
        // resolving the login session, so an empty value means the request never
        // went through authentication, and no session membership check can be
        // meaningful without it.
        *why = "request is not authenticated";
        return false;
    }
    if (req.chat_session_id().empty()) {
        *why = "chat_session_id is empty";
        return false;
    }
    if (req.user_id().size() > kMaxIdLen ||
        req.chat_session_id().size() > kMaxIdLen ||
        req.client_msg_id().size() > kMaxIdLen) {
        *why = "an identifier exceeds " + std::to_string(kMaxIdLen) + " bytes";
        return false;
    }
    if (req.has_content() == false) {
        *why = "message has no content";
        return false;
    }

    // ⚠️ What is NOT checked: the SHAPE of a file_id.
    //
    // That format belongs to the file service. Encoding it here would mean a
    // naming change over there silently starts rejecting valid ids in this
    // process, at runtime, with an error message pointing at the wrong service.
    // What this service may legitimately assert is what the message pipeline can
    // hold -- a length, taken from the column width both ends share.
    //
    // (Ownership of an attachment is a different question, and one this service
    // genuinely cannot answer: it has no record of who uploaded what. See
    // notes/16-transmite.md §八.6.)
    const MessageContent &c = req.content();
    switch (c.body_case()) {
        case MessageContent::kText:
            if (c.text().content().empty()) {
                *why = "text message has empty content";
                return false;
            }
            if (c.text().content().size() > kMaxTextBytes) {
                *why = "text body exceeds " + std::to_string(kMaxTextBytes) + " bytes";
                return false;
            }
            return true;
        case MessageContent::kImage:
            return validateAttachment(c.image().file_id(), "image", why);
        case MessageContent::kFile:
            if (validateAttachment(c.file().file_id(), "file", why) == false) return false;
            if (c.file().file_size() < 0) {
                *why = "file_size is negative";
                return false;
            }
            return true;
        case MessageContent::kSpeech:
            return validateAttachment(c.speech().file_id(), "speech", why);
        default:
            // proto3 oneof with nothing set. Parses fine, means nothing.
            *why = "message content has no body set";
            return false;
    }
}

}  // namespace chat_im
