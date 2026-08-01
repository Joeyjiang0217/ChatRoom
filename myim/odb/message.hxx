#pragma once
// Persistent object for the `message` table: the SOURCE OF TRUTH for chat
// messages. Elasticsearch holds a derived full-text index and the file service
// holds attachment bytes, but this table is the only place that holds every
// message, which is what makes the other two rebuildable from it.
#include <string>
#include <odb/core.hxx>
#include <odb/nullable.hxx>

namespace chat_im {

#pragma db object table("message")
class Message {
public:
    Message() = default;
    Message(const std::string &mid, const std::string &ssid,
            const std::string &uid, unsigned char mtype, long long ctime)
        : _message_id(mid), _session_id(ssid), _user_id(uid),
          _message_type(mtype), _create_time(ctime) {}

    const std::string &message_id() const { return _message_id; }
    void message_id(const std::string &v) { _message_id = v; }

    const std::string &session_id() const { return _session_id; }
    void session_id(const std::string &v) { _session_id = v; }

    const std::string &user_id() const { return _user_id; }
    void user_id(const std::string &v) { _user_id = v; }

    unsigned char message_type() const { return _message_type; }
    void message_type(unsigned char v) { _message_type = v; }

    long long create_time() const { return _create_time; }
    void create_time(long long v) { _create_time = v; }

    // Nullable members expose has_xxx() alongside the getter. Collapsing "unset"
    // into an empty string (as a getter returning std::string() would) throws
    // away the only thing the nullable was there to record.
    bool has_content() const { return !_content.null(); }
    const std::string &content() const { return *_content; }
    void content(const std::string &v) { _content = v; }

    bool has_file_id() const { return !_file_id.null(); }
    const std::string &file_id() const { return *_file_id; }
    void file_id(const std::string &v) { _file_id = v; }

    bool has_file_name() const { return !_file_name.null(); }
    const std::string &file_name() const { return *_file_name; }
    void file_name(const std::string &v) { _file_name = v; }

    bool has_file_size() const { return !_file_size.null(); }
    long long file_size() const { return *_file_size; }
    void file_size(long long v) { _file_size = v; }

private:
    friend class odb::access;

    // Two keys, on purpose.
    //
    // _id (surrogate, auto-increment) is the PHYSICAL key. InnoDB clusters rows
    // by primary key, so rows are stored in primary-key order; a monotonically
    // increasing key appends at the end of the B+ tree, while a random one
    // (a UUID) scatters inserts across pages and causes page splits and write
    // amplification.
    //
    // _message_id (UUID) is the LOGICAL key. It has to exist before the row
    // does: the transmit service mints it, uses it for the websocket push and
    // publishes it to the queue, all before anything reaches this table. An
    // auto-increment value is only known after INSERT, so it cannot serve that
    // role.
    //
    // The UNIQUE constraint on _message_id is not just hygiene -- it is the
    // mechanism that makes redelivery safe. A retried insert collides with it
    // (MySQL error 1062), which the data layer maps to "already stored,
    // success". Without the constraint, at-least-once delivery would silently
    // produce duplicate messages.
    #pragma db id auto
    unsigned long long _id;

    #pragma db type("VARCHAR(64)") unique
    std::string _message_id;

    #pragma db type("VARCHAR(64)")
    std::string _session_id;   // owning chat session

    #pragma db type("VARCHAR(64)")
    std::string _user_id;      // sender

    unsigned char _message_type;  // chat_im::MessageType, persisted as TINYINT

    // Seconds since epoch, stored as BIGINT rather than as a TIMESTAMP column
    // holding a boost::posix_time::ptime.
    //
    // The wire format already carries an int64, so ptime would mean converting
    // int64 -> ptime -> TIMESTAMP on write and back on read, purely to end up
    // where we started. TIMESTAMP also brings two problems this table does not
    // need: it is a 32-bit value that overflows in 2038, and MySQL converts it
    // between the session time zone and UTC on the way in and out, so the value
    // read back depends on the connection's time zone setting.
    long long _create_time;

    // Text body. Null for non-text messages -- the column does not apply to
    // them, which is different from "an empty message".
    odb::nullable<std::string> _content;

    // Set for image/file/speech messages. The bytes themselves live in the file
    // service; this table only ever stores the reference.
    #pragma db type("VARCHAR(64)")
    odb::nullable<std::string> _file_id;

    // Only file messages carry a name. It belongs to the message rather than to
    // the file because the file service never persists original names, so the
    // same bytes can be referenced under different names by different messages.
    #pragma db type("VARCHAR(128)")
    odb::nullable<std::string> _file_name;

    odb::nullable<long long> _file_size;

    // One composite index instead of a single-column index on _session_id.
    //
    // Every read is "filter by session, order by time, take N". A single-column
    // index only accelerates the WHERE: MySQL still has to fetch every row of
    // that session and filesort them, then discard all but the first N. With
    // the columns in this order the index is already sorted the way the query
    // wants, so ORDER BY costs nothing and LIMIT N really reads N rows.
    //
    // _message_id is the third column so the ordering key is TOTAL. Timestamps
    // here have one-second resolution and a busy group produces several
    // messages per second, so a cursor over create_time alone either skips or
    // repeats the messages sharing a second. The same index therefore serves
    // ordering, pagination and cursor uniqueness at once.
    //
    // This REPLACES the single-column index rather than adding to it: by the
    // leftmost-prefix rule (_session_id) already covers everything the old one
    // did. Index count is unchanged, so write amplification is unchanged too --
    // which matters, because this table is write-heavy.
    #pragma db index("session_time_id_i") members(_session_id, _create_time, _message_id)
};

}  // namespace chat_im
