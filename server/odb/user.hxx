#pragma once
// Persistent object for the `user` table: the authoritative record of identity
// in this system. Every other service stores a user_id and nothing else, so
// this is the only row that has to change when a person renames themselves.
//
// ── username vs nickname ───────────────────────────────────────────────────
//
// Two columns, because they are two different things that the design this
// replaces conflated into one:
//
//   _username -- the login identifier. Unique, immutable, ASCII.
//   _nickname -- the display name. Not unique, freely mutable, utf8mb4.
//
// Using the nickname as the login name cannot hold: it has to be unique because
// it is a credential, and it has to be mutable because it is a display name, so
// renaming yourself takes your login away and offers it to whoever claims it
// next.
//
// ── NULL rather than empty string ──────────────────────────────────────────
//
// ⚠️ _username, _phone and _password are nullable, and "absent" MUST be stored
// as NULL and never as "". A MySQL unique index permits any number of NULLs but
// only one empty string, so writing "" for "this account has no phone number"
// works for the first such account and then collides for every one after it --
// surfacing as an opaque duplicate-key error on registration.
#include <cstddef>
#include <string>
#include <odb/core.hxx>
#include <odb/nullable.hxx>

namespace chat_im {

// `optimistic` is not decoration. Every profile edit is a read-modify-write:
// the handler loads the row, changes one field, and writes the object back --
// and ODB's update() writes EVERY column, not just the changed one. Without a
// version check, two concurrent edits both load the same row and the second
// write silently reverts the first: changing an avatar on one device while
// changing a nickname on another loses whichever landed first, with both calls
// reporting success.
//
// This is the same defect this service's design notes criticise in the
// reference implementation, and the first version of this file reproduced it.
// With a version column, the losing update throws odb::object_changed instead,
// which the caller retries against freshly loaded state.
#pragma db object table("user") optimistic
class User {
public:
    User() = default;

    // Registration by username and password.
    User(const std::string &uid, const std::string &username,
         const std::string &password_hash, const std::string &nickname,
         long long created_at)
        : _user_id(uid), _username(username), _password(password_hash),
          _nickname(nickname), _create_time(created_at) {}

    // Registration by phone. There is no password, and the nickname defaults to
    // something readable rather than to the user id.
    User(const std::string &uid, const std::string &phone,
         const std::string &nickname, long long created_at)
        : _user_id(uid), _nickname(nickname), _phone(phone),
          _create_time(created_at) {}

    const std::string &user_id() const { return _user_id; }
    void user_id(const std::string &v) { _user_id = v; }

    const std::string &nickname() const { return _nickname; }
    void nickname(const std::string &v) { _nickname = v; }

    long long create_time() const { return _create_time; }

    // ⚠️ The nullable accessors deliberately expose PRESENCE, not a defaulted
    // value. The implementation this replaces returns std::string() when the
    // column is NULL, which is how its login ends up comparing "" against ""
    // and authenticating anyone who submits an empty password against an
    // account that has none.
    bool hasUsername() const { return static_cast<bool>(_username); }
    std::string username() const { return _username ? *_username : std::string(); }
    void username(const std::string &v) { _username = v; }

    bool hasPassword() const { return static_cast<bool>(_password); }
    std::string password() const { return _password ? *_password : std::string(); }
    void password(const std::string &v) { _password = v; }

    bool hasPhone() const { return static_cast<bool>(_phone); }
    std::string phone() const { return _phone ? *_phone : std::string(); }
    void phone(const std::string &v) { _phone = v; }

    std::string description() const { return _description ? *_description : std::string(); }
    void description(const std::string &v) { _description = v; }

    std::string avatar_id() const { return _avatar_id ? *_avatar_id : std::string(); }
    void avatar_id(const std::string &v) { _avatar_id = v; }

private:
    friend class odb::access;

    // Surrogate auto-increment key. The public identity is _user_id; this exists
    // only so InnoDB appends rows in insertion order rather than scattering
    // writes across the clustered index by a random string key.
    #pragma db id auto
    unsigned long long _id;

    // The id every other service holds as a foreign key. VARCHAR(64) matches
    // kMaxIdLen and the id columns in the message tables.
    #pragma db type("VARCHAR(64)") unique
    std::string _user_id;

    // Login identifier. NULL for accounts registered by phone.
    #pragma db type("VARCHAR(32)") unique
    odb::nullable<std::string> _username;

    // PBKDF2 output in its self-describing encoded form
    // (pbkdf2-sha256$iterations$salt$digest). Never the password itself, and
    // never indexed -- nothing should ever query by it.
    #pragma db type("VARCHAR(255)")
    odb::nullable<std::string> _password;

    // Display name. NOT unique: two people may call themselves the same thing,
    // which is why it cannot also be the login name.
    #pragma db type("VARCHAR(32)")
    std::string _nickname;

    #pragma db type("VARCHAR(15)") unique
    odb::nullable<std::string> _phone;

    // Bounded, unlike the reference's TEXT column: the whole value is re-sent to
    // Elasticsearch on every unrelated profile edit, so an unbounded signature
    // is unbounded traffic.
    #pragma db type("VARCHAR(255)")
    odb::nullable<std::string> _description;

    // A file id, not image bytes. The file service owns the image.
    #pragma db type("VARCHAR(64)")
    odb::nullable<std::string> _avatar_id;

    // Milliseconds since epoch, from nowMs(). Same unit as every other
    // timestamp in this project -- the unit is decided in one place so two
    // services cannot disagree about it.
    long long _create_time;

    // Bumped by ODB on every successful update; the WHERE clause of an update
    // includes the value the object was loaded with.
    #pragma db version
    unsigned long long _version;
};

}  // namespace chat_im
