#pragma once
// Persistent object for the `index_backlog` table: messages that were stored
// successfully but could not be indexed into Elasticsearch.
//
// WHY THIS TABLE EXISTS
//
// Writing a message touches two stores, MySQL (the truth) and Elasticsearch (a
// derived full-text index), with no transaction spanning them. The two failures
// therefore must NOT be handled the same way:
//
//   MySQL write fails -> the message does not exist yet -> nack, redeliver.
//   ES write fails    -> the message already exists     -> ack, and repair later.
//
// Nacking on an ES failure would be actively harmful. Redelivery re-runs the
// MySQL insert, and if ES is genuinely down rather than merely flaky, every
// message nacks forever: RabbitMQ requeues with NO delay, so a single-threaded
// consumer spins at thousands of iterations per second, blocks every subsequent
// message -- including plain text ones that need no index at all -- and buries
// the logs. A search-index outage would have escalated into total loss of
// message persistence, letting the derived store's availability decide the
// source of truth's availability.
//
// So the consumer acks. But "ack and log the error" is not good enough either:
// a lone LOG_ERROR is something nobody greps, and the message stays
// unsearchable forever with no record that it should have been indexed. This
// table turns that silent hole into a structured work list -- five thousand
// rows here is something monitoring can alert on, and a repair job can drain it
// by re-reading the messages from MySQL.
//
// Repair is always possible because ES holds nothing MySQL does not: that is
// what "derived" means. Note this property only holds once MySQL is written
// FIRST -- with the original ordering (ES, then MySQL) an ES failure aborted
// before the message was ever persisted, leaving nothing to rebuild from.
#include <string>
#include <odb/core.hxx>

namespace chat_im {

#pragma db object table("index_backlog")
class IndexBacklog {
public:
    IndexBacklog() = default;
    IndexBacklog(const std::string &mid, long long failed_at,
                 const std::string &err)
        : _message_id(mid), _failed_at(failed_at), _attempts(1),
          _last_error(err) {}

    const std::string &message_id() const { return _message_id; }
    void message_id(const std::string &v) { _message_id = v; }

    long long failed_at() const { return _failed_at; }
    void failed_at(long long v) { _failed_at = v; }

    unsigned int attempts() const { return _attempts; }
    void attempts(unsigned int v) { _attempts = v; }

    const std::string &last_error() const { return _last_error; }
    void last_error(const std::string &v) { _last_error = v; }

private:
    friend class odb::access;

    // message_id is the primary key directly, with no surrogate id.
    //
    // Unlike the message table there is no ordering argument for a
    // monotonically increasing key here (this table is tiny and drained
    // continuously), and a natural key gives something better: re-recording the
    // same failure collides instead of appending a second row, so the backlog
    // holds one entry per message no matter how many times indexing is retried.
    #pragma db id type("VARCHAR(64)")
    std::string _message_id;

    long long    _failed_at;   // seconds since epoch, of the most recent failure
    unsigned int _attempts;    // bumped on each retry, so a poison entry stands out

    // Truncated before insert: this is diagnostic text of unknown length coming
    // out of a client library, and letting MySQL reject an oversized value
    // would turn "indexing failed" into "recording the failure also failed".
    #pragma db type("VARCHAR(255)")
    std::string _last_error;
};

}  // namespace chat_im
