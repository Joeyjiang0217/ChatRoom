#pragma once
// Decision functions for the message service, deliberately kept free of I/O.
//
// Everything here is a pure function of its arguments: no database, no
// Elasticsearch, no queue, no clock. That is what makes the interesting parts
// of this service testable without standing up three servers -- "is this
// message poison", "how many rows may this request ask for", "which side of the
// cursor is this row on" are exactly the questions worth testing exhaustively,
// and none of them need infrastructure to answer.
#include <string>
#include "base.pb.h"
#include "consume_result.hpp"
#include "message_limits.hpp"

namespace chat_im {

// ============================================================================
//  Page size
// ============================================================================

// A list endpoint with no server-side ceiling lets one request exhaust the
// service, and no amount of client-side politeness fixes that -- the limit has
// to live where it cannot be bypassed. A request asking for 0 (or omitting the
// field, which in proto3 is indistinguishable) gets the default rather than an
// error, because "I did not specify" is not a mistake.
inline constexpr int kDefaultPageSize = 20;
inline constexpr int kMaxPageSize     = 100;

inline int clampPageSize(int requested) {
    if (requested <= 0)            return kDefaultPageSize;
    if (requested > kMaxPageSize)  return kMaxPageSize;
    return requested;
}

// ============================================================================
//  Message type discriminator
// ============================================================================

// The wire format carries no explicit type field: the oneof already encodes it,
// and shipping both invites the two to disagree. The database DOES need a
// discriminator column, so it is derived here on the way in -- computed, never
// taken on trust from the sender.
inline bool deriveMessageType(const MessageContent &c, MessageType *out) {
    switch (c.body_case()) {
        case MessageContent::kText:   *out = MessageType::TEXT;   return true;
        case MessageContent::kImage:  *out = MessageType::IMAGE;  return true;
        case MessageContent::kFile:   *out = MessageType::FILE;   return true;
        case MessageContent::kSpeech: *out = MessageType::SPEECH; return true;
        case MessageContent::BODY_NOT_SET:
        default:
            return false;  // no branch set at all -- see validateEnvelope
    }
}

// ============================================================================
//  Envelope validation
// ============================================================================

// Decides whether a consumed message can ever be stored.
//
// Parsing successfully is not the same as being valid. proto3 has no `required`,
// so a payload carrying nothing but a message_id deserializes perfectly well;
// storing it would produce a row no query can ever return and no user can ever
// see. Such a message is poison in exactly the same sense as unparseable bytes:
// the defect is in the message, so redelivering it reproduces the failure
// forever. Both therefore take the same route -- reject without requeue, into
// the dead-letter queue, where the bytes survive for inspection instead of
// either spinning the consumer or vanishing.
//
// `why` is filled in on rejection: the dead-letter queue keeps the payload, but
// nothing in AMQP carries a reason, so if this text is not logged here the
// reason is lost.
// kMaxIdLen and kMaxTextBytes come from common/message_limits.hpp, which this
// file includes. They are shared with the transmit service on purpose: the
// producer and the consumer of the queue have to enforce the same numbers, or a
// message passes one and is dead-lettered by the other after the sender has
// already been told it was sent. See that header for the full argument.
//
// ⚠️ This service checks anyway, even though the producer checks first. The
// queue can hold bytes serialised by an older build of the producer, and a
// consumer that assumes its input was validated is trusting a contract that is
// versioned asynchronously.

inline ConsumeResult validateEnvelope(const MessageEnvelope &env, std::string *why) {
    if (env.has_message() == false) {
        *why = "envelope carries no message";
        return ConsumeResult::Reject;
    }
    const MessageInfo &m = env.message();

    if (m.message_id().empty()) {
        *why = "message_id is empty";
        return ConsumeResult::Reject;
    }
    if (m.chat_session_id().empty()) {
        *why = "chat_session_id is empty";
        return ConsumeResult::Reject;
    }
    if (m.has_sender() == false || m.sender().user_id().empty()) {
        *why = "sender user_id is empty";
        return ConsumeResult::Reject;
    }
    // Oversized ids are poison, not transient: the value is in the message and
    // will be just as long on every redelivery.
    if (m.message_id().size() > kMaxIdLen ||
        m.chat_session_id().size() > kMaxIdLen ||
        m.sender().user_id().size() > kMaxIdLen) {
        *why = "an identifier exceeds " + std::to_string(kMaxIdLen) + " bytes";
        return ConsumeResult::Reject;
    }
    if (m.timestamp() <= 0) {
        *why = "timestamp is not set";
        return ConsumeResult::Reject;
    }

    MessageType type;
    if (m.has_content() == false || deriveMessageType(m.content(), &type) == false) {
        *why = "message content has no body set";
        return ConsumeResult::Reject;
    }

    // Per-type requirements. A text message with no text and a file message
    // with no file id are both unrenderable, and no retry changes that.
    //
    // The three attachment types share their checks, so the switch only picks
    // out which field to look at. Note what is deliberately NOT checked: the
    // SHAPE of a file_id. That format belongs to the file service, and encoding
    // it here would mean a naming change over there silently starts rejecting
    // valid ids in this process, at runtime, with an error pointing at the wrong
    // service. What this service may legitimately assert is what its OWN storage
    // can hold -- the column is VARCHAR(64).
    const std::string *file_id = nullptr;
    const char *kind = nullptr;
    switch (type) {
        case MessageType::TEXT:
            if (m.content().text().content().empty()) {
                *why = "text message has empty content";
                return ConsumeResult::Reject;
            }
            if (m.content().text().content().size() > kMaxTextBytes) {
                *why = "text body exceeds " + std::to_string(kMaxTextBytes) + " bytes";
                return ConsumeResult::Reject;
            }
            break;
        case MessageType::IMAGE:
            file_id = &m.content().image().file_id();
            kind    = "image";
            break;
        case MessageType::FILE:
            file_id = &m.content().file().file_id();
            kind    = "file";
            break;
        case MessageType::SPEECH:
            file_id = &m.content().speech().file_id();
            kind    = "speech";
            break;
        default:
            *why = "unknown message type";
            return ConsumeResult::Reject;
    }
    if (file_id != nullptr) {
        if (file_id->empty()) {
            *why = std::string(kind) + " message has empty file_id";
            return ConsumeResult::Reject;
        }
        if (file_id->size() > kMaxIdLen) {
            *why = std::string(kind) + " message file_id exceeds " +
                   std::to_string(kMaxIdLen) + " bytes";
            return ConsumeResult::Reject;
        }
    }

    return ConsumeResult::Ok;
}

// ============================================================================
//  Cursor ordering
// ============================================================================

// Mirrors the SQL predicate used for keyset pagination:
//
//   (create_time < :t) OR (create_time = :t AND message_id < :mid)
//
// The second half is the part that is easy to leave out and expensive to leave
// out. Timestamps here have one-second resolution while a busy group produces
// several messages per second, so ordering by time alone is not a total order:
// with a plain `<` every message sharing the cursor's second is skipped, and
// with `<=` they all come back a second time. message_id breaks the tie, which
// is also why it is the third column of the composite index.
inline bool isOlderThanCursor(long long create_time, const std::string &message_id,
                              const MsgCursor &cursor) {
    if (create_time != cursor.create_time()) return create_time < cursor.create_time();
    return message_id < cursor.message_id();
}

// ============================================================================
//  Safe truncation
// ============================================================================

// Truncates to at most `max_bytes` WITHOUT splitting a UTF-8 sequence.
//
// Two independent reasons this cannot be a plain substr. A file name arrives
// from the client and may be any length, so it has to be cut to fit
// VARCHAR(128) -- but cutting mid-character produces invalid UTF-8, which MySQL
// rejects outright (so the row fails instead of being shortened) and which
// protobuf also refuses to serialize in a `string` field. The same applies to
// the diagnostic text recorded in the index backlog, where a failure to store
// the error would turn "indexing failed" into "recording the failure failed
// too".
//
// UTF-8 continuation bytes are 10xxxxxx, so backing up to the first byte that
// is not one lands on a character boundary. At most 3 steps: no encoded
// character is longer than 4 bytes.
inline std::string truncateUtf8(const std::string &s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t end = max_bytes;
    while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80) --end;
    return s.substr(0, end);
}

}  // namespace chat_im
