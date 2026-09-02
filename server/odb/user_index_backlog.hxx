#pragma once
// Persistent object for `user_index_backlog`: users written to MySQL whose
// Elasticsearch document could not be written.
//
// Same mechanism and the same reasoning as index_backlog.hxx, which serves the
// message service. A SEPARATE table rather than a shared one, deliberately:
// generalising the existing table means altering the schema of a service that
// is already deployed and tested, to suit a service that is not yet written.
// The duplication is a few dozen lines; the alternative is a migration on
// working code for no behavioural gain.
//
// WHY IT EXISTS
//
// Registration and every profile edit touch two stores: MySQL (the truth) and
// Elasticsearch (a derived index that makes users findable). No transaction
// spans them, so the two failures cannot be treated alike:
//
//   MySQL write fails -> the change did not happen -> fail the RPC.
//   ES write fails    -> the change DID happen     -> succeed, and repair later.
//
// Failing the RPC on an ES error is what the reference does, and it produces a
// specific, permanent bug: the account is created in MySQL, the caller is told
// registration failed, and every retry now answers "username already taken".
// The user can never register and can never log in, and nothing records that
// the account exists but is unsearchable.
#include <string>
#include <odb/core.hxx>

namespace chat_im {

#pragma db object table("user_index_backlog")
class UserIndexBacklog {
public:
    UserIndexBacklog() = default;
    UserIndexBacklog(const std::string &uid, long long failed_at,
                     const std::string &err)
        : _user_id(uid), _failed_at(failed_at), _attempts(1), _last_error(err) {}

    const std::string &user_id() const { return _user_id; }
    void user_id(const std::string &v) { _user_id = v; }

    long long failed_at() const { return _failed_at; }
    void failed_at(long long v) { _failed_at = v; }

    unsigned int attempts() const { return _attempts; }
    void attempts(unsigned int v) { _attempts = v; }

    const std::string &last_error() const { return _last_error; }
    void last_error(const std::string &v) { _last_error = v; }

private:
    friend class odb::access;

    // The user id is the key, with no surrogate: re-recording a failure for the
    // same user collides and updates instead of appending, so the backlog holds
    // one row per user however many times indexing has been retried. The
    // repair job reads the current row from MySQL, so only the identity needs
    // recording, never the values.
    #pragma db id type("VARCHAR(64)")
    std::string _user_id;

    long long    _failed_at;
    unsigned int _attempts;

    #pragma db type("VARCHAR(255)")
    std::string _last_error;
};

}  // namespace chat_im
