#pragma once
// MySQL access layer: connection factory, failure classification, retry policy.
// Service-agnostic; the per-table code lives with the service that owns it.
#include <memory>
#include <string>
#include <chrono>
#include <thread>
#include <odb/database.hxx>
#include <odb/exceptions.hxx>
#include <odb/mysql/database.hxx>
#include <odb/mysql/exceptions.hxx>
#include <odb/mysql/connection-factory.hxx>
#include "logger.hpp"

namespace chat_im {

// ============================================================================
//  Failure classification
// ============================================================================

// Why the data layer does not just return bool.
//
// A `catch (std::exception &) { return false; }` compresses every possible
// failure into one bit, and it does so BEFORE the information reaches the code
// that has to decide what happens next. The caller then cannot tell "the
// database is momentarily busy, try again in 50ms" from "this row can never be
// written" -- and ends up either retrying forever or discarding good data.
//
// Note that MySQL itself never retries anything. It executes a statement and
// reports the outcome; even for a deadlock, all it does is roll one transaction
// back and hand the error to the client. ODB does not retry either -- it only
// classifies, which is exactly why its exception hierarchy has a `recoverable`
// base. Every retry decision in this system is made here.
enum class DbResult {
    Ok,         // committed
    Duplicate,  // unique-key collision; what that MEANS is the caller's call
    Retry,      // transient: the cause is in the environment, so retrying helps
    Reject,     // permanent: the cause is in the data, so retrying never helps
    Systemic,   // the schema or configuration is wrong -- EVERY row will fail
};

inline const char *toString(DbResult r) {
    switch (r) {
        case DbResult::Ok:        return "Ok";
        case DbResult::Duplicate: return "Duplicate";
        case DbResult::Retry:     return "Retry";
        case DbResult::Reject:    return "Reject";
        case DbResult::Systemic:  return "Systemic";
    }
    return "?";
}

// MySQL server/client error numbers we care about. Named rather than inlined so
// the classification below reads as intent instead of as magic numbers.
enum MysqlErr : unsigned int {
    kErrDupEntry         = 1062,  // ER_DUP_ENTRY
    kErrLockWaitTimeout  = 1205,  // ER_LOCK_WAIT_TIMEOUT
    kErrLockDeadlock     = 1213,  // ER_LOCK_DEADLOCK
    kErrTooManyConns     = 1040,  // ER_CON_COUNT_ERROR
    kErrServerShutdown   = 1053,  // ER_SERVER_SHUTDOWN
    kErrDataTooLong      = 1406,  // ER_DATA_TOO_LONG
    kErrWrongValue       = 1366,  // ER_TRUNCATED_WRONG_VALUE_FOR_FIELD
    kErrNoSuchTable      = 1146,  // ER_NO_SUCH_TABLE
    kErrBadField         = 1054,  // ER_BAD_FIELD_ERROR
    kErrServerGone       = 2006,  // CR_SERVER_GONE_ERROR
    kErrServerLost       = 2013,  // CR_SERVER_LOST
};

// Pure function: no database, no I/O, directly unit-testable.
inline DbResult classifyMysqlError(unsigned int err) {
    switch (err) {
        // The caller decides what a duplicate means. For the message table it
        // means "this message was already stored" and is treated as success,
        // which is what makes at-least-once redelivery idempotent. Baking that
        // interpretation in here would impose it on every other table.
        case kErrDupEntry:
            return DbResult::Duplicate;

        // Transient: the cause is outside the statement and will pass.
        //
        // kErrServerGone is the one to expect in practice, not deadlock. MySQL
        // closes connections idle longer than wait_timeout (8 hours by
        // default), so a pooled connection can be dead on the server side while
        // the client still believes it is open. The signature is a service that
        // runs fine all evening and fails on the first request of the morning,
        // then works again immediately on retry.
        case kErrLockWaitTimeout:
        case kErrLockDeadlock:
        case kErrTooManyConns:
        case kErrServerShutdown:
        case kErrServerGone:
        case kErrServerLost:
            return DbResult::Retry;

        // Permanent and specific to this row: retrying is pure waste.
        //
        // kErrWrongValue is worth recognising: it is what MySQL reports when a
        // 4-byte UTF-8 character (any emoji) is written through a connection or
        // into a column using utf8mb3 -- which MySQL confusingly calls "utf8".
        // In a chat system that is not an edge case, so the connection charset
        // below is utf8mb4.
        case kErrDataTooLong:
        case kErrWrongValue:
            return DbResult::Reject;

        // Not about this row at all: the schema is missing or does not match
        // the code, so every single row will fail the same way. Retrying spins
        // forever; rejecting quietly empties a day of production data into the
        // dead-letter queue. Neither is acceptable -- the service should fail
        // loudly and be rolled back.
        case kErrNoSuchTable:
        case kErrBadField:
            return DbResult::Systemic;

        default:
            return DbResult::Reject;
    }
}

// Classify a caught exception.
//
// ODB reports transient conditions as typed exceptions under `recoverable`
// (deadlock, timeout, connection_lost), so that check comes first. The errno
// path behind it is a safety net for backend errors ODB passes through
// untranslated -- notably the duplicate-key collision, which arrives as a plain
// database_exception because message_id is a SECONDARY unique index rather than
// the object id (odb::object_already_persistent covers only the object id).
inline DbResult classifyDbException(const std::exception &e) {
    // An optimistic-concurrency conflict: someone else updated the row between
    // this caller loading it and writing it back. Retrying against freshly
    // loaded state is exactly the right response, but ODB does NOT derive this
    // from odb::recoverable, so without this line it falls through to Reject
    // and is treated as a permanent data error.
    if (dynamic_cast<const odb::object_changed *>(&e) != nullptr)
        return DbResult::Retry;
    if (dynamic_cast<const odb::recoverable *>(&e) != nullptr)
        return DbResult::Retry;
    if (auto *me = dynamic_cast<const odb::mysql::database_exception *>(&e))
        return classifyMysqlError(me->error());
    return DbResult::Reject;
}

// ============================================================================
//  Local retry policy
// ============================================================================

// Retry in-process before handing the failure back to the message queue.
//
// The alternative -- rejecting straight to RabbitMQ with requeue -- looks
// equivalent but is not, for three reasons:
//   1) RabbitMQ requeue has NO delay. The message returns and is redelivered
//      immediately, so "retry later" is not something the broker can express;
//      a delay needs a TTL queue plus a dead-letter hop, or a plugin.
//   2) Requeue can reorder. The redelivered message goes back to the queue
//      while later messages are already in flight, so it lands behind them --
//      and per-session ordering is the one correctness property the
//      single-threaded consumer gives us for free.
//   3) It costs a round trip to do what a sleep does locally.
//
// Requeue is still the right tool once the fault outlasts these few hundred
// milliseconds; local retry handles the millisecond-scale ones. Matching the
// retry mechanism to the expected duration of the fault is the whole point.
inline constexpr int kDbMaxAttempts = 3;

// Backoff before attempt `attempt` (0-based). Attempt 0 is the initial try.
//
// The first retry does not sleep at all: a deadlock means the competing
// transaction has ALREADY been rolled back by InnoDB, so the contention is gone
// by the time control returns here.
//
// The total (200ms) has a hard ceiling that is easy to miss: this sleep runs on
// the AMQP event-loop thread, so while it blocks, heartbeats are not being sent
// either. It must stay far below the heartbeat interval -- which also means
// local retry can never be the answer for anything needing seconds of patience.
inline int dbRetryBackoffMs(int attempt) {
    switch (attempt) {
        case 0:  return 0;
        case 1:  return 50;
        case 2:  return 150;
        default: return -1;  // exhausted
    }
}

// Runs `op` (returning DbResult) under the retry policy above. Only Retry is
// retried; every other verdict returns immediately, so a Reject does not burn
// 200ms proving that bad data is still bad.
template <typename Op>
DbResult withDbRetry(Op &&op, const std::string &what) {
    DbResult r = DbResult::Retry;
    for (int attempt = 0; attempt < kDbMaxAttempts; ++attempt) {
        const int backoff = dbRetryBackoffMs(attempt);
        if (backoff > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(backoff));
        r = op();
        if (r != DbResult::Retry) return r;
        LOG_WARN("{}: transient db failure, attempt {}/{}", what, attempt + 1, kDbMaxAttempts);
    }
    return r;  // still Retry -> caller escalates to the queue
}

// ============================================================================
//  Connection factory
// ============================================================================

class ODBFactory {
public:
    // `charset` defaults to utf8mb4 and callers should leave it alone.
    //
    // MySQL's "utf8" is an alias for utf8mb3, which encodes at most 3 bytes per
    // character and therefore cannot represent anything outside the BMP --
    // including essentially every emoji. Setting it on the CONNECTION breaks
    // emoji even when the column itself is utf8mb4, because the conversion
    // happens on the way in. A chat backend that cannot store emoji is broken
    // in a way users notice immediately.
    static std::shared_ptr<odb::core::database> create(
        const std::string &user,
        const std::string &passwd,
        const std::string &host,
        const std::string &db,
        int port,
        int conn_pool_count,
        const std::string &charset = "utf8mb4") {
        // The pool bounds concurrency against MySQL. max = pool size, min = 0
        // so idle connections are released rather than held open -- which also
        // limits how many can be sitting around long enough for the server's
        // wait_timeout to reap them.
        std::unique_ptr<odb::mysql::connection_factory> cf(
            new odb::mysql::connection_pool_factory(conn_pool_count, 0));
        return std::make_shared<odb::mysql::database>(
            user, passwd, db, host, static_cast<unsigned int>(port),
            /*socket*/ nullptr, charset, /*client_flags*/ 0, std::move(cf));
    }
};

}  // namespace chat_im
