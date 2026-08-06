#pragma once
// Size limits for a chat message, shared by the transmit service (which
// produces messages) and the storage service (which consumes them).
//
// ★ These live in common/ rather than in either service because the two MUST
// agree, and the failure mode when they disagree is silent.
//
// The producer checks on the synchronous path, where a rejection reaches the
// sender and they can shorten the message. The consumer checks again on the
// asynchronous path, where nobody is waiting and the only outcome is the dead
// letter queue. So:
//
//   producer limit >  consumer limit -> a message passes the sync check, is
//                                       reported as SENT, and then dies in the
//                                       DLQ. The user is told it worked.
//   producer limit <= consumer limit -> the message is refused up front, where
//                                       it can be acted on.
//
// One constant is the only way to be sure which side of that you are on.
//
// The consumer cannot skip its check on the grounds that the producer already
// did one: the queue can hold bytes serialised by an older build of the
// producer, and anything with credentials can publish directly. A consumer that
// trusts its input is trusting a contract that is versioned asynchronously.
#include <cstddef>

namespace chat_im {

// Identifier columns (message_id, chat_session_id, user_id, file_id) are all
// VARCHAR(64). Checking here rather than letting MySQL do it turns a driver
// error naming a COLUMN into a rejection naming a MESSAGE and a field.
inline constexpr std::size_t kMaxIdLen = 64;

// Text bodies land in a MySQL TEXT column, which holds 65,535 BYTES. This cap
// sits far below that on purpose: 8 KiB is already orders of magnitude past any
// real chat message, and the headroom means a body that passes cannot then fail
// at the driver because UTF-8 made it longer in bytes than it looked in
// characters.
inline constexpr std::size_t kMaxTextBytes = 8 * 1024;

}  // namespace chat_im
