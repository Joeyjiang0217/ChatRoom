#pragma once
// Redis connection construction, plus the one error-handling rule every caller
// in this project follows.
//
// Nothing domain-specific lives here: what gets stored under which key is the
// business of the service that owns those keys (see user/source/user_session.hpp).
// ⚠️ INCLUDE ORDER MATTERS in any translation unit that also uses brpc.
//
// hiredis, which redis-plus-plus pulls in, defines REDIS_REPLY_STRING and its
// siblings as preprocessor MACROS (hiredis/read.h:50). brpc declares an enum
// with the same enumerator names (brpc/redis_reply.h:32) for its own Redis
// protocol support. Whichever is included second loses: with hiredis first,
// brpc's `REDIS_REPLY_STRING = 1` is rewritten to `1 = 1` and the compiler
// reports "expected identifier before numeric constant" inside a header nobody
// here asked for.
//
// So brpc headers must come FIRST. This header does not include them itself:
// nothing about a Redis client should depend on an RPC framework, and the
// tests that use one without the other would then pay for both.
#include <sw/redis++/redis++.h>

#include <chrono>
#include <memory>
#include <string>

#include "logger.hpp"

namespace chat_im {

class RedisClientFactory {
public:
    // ⚠️ The timeouts are the point of this function.
    //
    // redis-plus-plus defaults both connect_timeout and socket_timeout to 0,
    // which means "wait forever". The reference implementation this project is
    // modelled on leaves them at the default, so a half-open connection -- a
    // machine that vanished rather than refused -- parks an RPC worker
    // permanently. With brpc running nine workers, nine such calls take the
    // whole service down while every health check still passes.
    //
    // A session lookup is on the path of every single request, so the timeout
    // has to be short: if Redis cannot answer in a fraction of a second it is
    // not going to, and failing fast lets the request be rejected cleanly.
    static std::shared_ptr<sw::redis::Redis> create(const std::string &host, int port,
                                                    int db, const std::string &password,
                                                    int connect_timeout_ms,
                                                    int socket_timeout_ms,
                                                    std::size_t pool_size) {
        sw::redis::ConnectionOptions opts;
        opts.host            = host;
        opts.port            = port;
        opts.db              = db;
        opts.keep_alive      = true;
        opts.connect_timeout = std::chrono::milliseconds(connect_timeout_ms);
        opts.socket_timeout  = std::chrono::milliseconds(socket_timeout_ms);
        // Left empty when unset, which is what an unauthenticated local Redis
        // wants. Worth stating that this is a knowing choice for a development
        // box: an open Redis holding session tokens is an impersonation oracle
        // for anyone who can reach the port.
        if (!password.empty()) opts.password = password;

        sw::redis::ConnectionPoolOptions pool;
        // One connection per RPC worker plus headroom. brpc raises its worker
        // count but never lowers it, so the real figure is at least nine; a
        // pool smaller than that turns Redis access into a queue.
        pool.size         = pool_size;
        pool.wait_timeout = std::chrono::milliseconds(connect_timeout_ms);

        return std::make_shared<sw::redis::Redis>(opts, pool);
    }
};

// Every Redis call goes through here.
//
// redis-plus-plus reports every failure by throwing -- connection refused,
// timeout, WRONGTYPE, a script error. An uncaught throw inside a brpc handler
// escapes past ClosureGuard and takes down the connection rather than producing
// an error response, so a Redis restart turns into corrupted RPC behaviour
// instead of a clean failure. The reference implementation wraps none of its
// nine Redis calls.
//
// `op` must return bool: true when the operation achieved what the caller
// wanted. On any exception this returns false, and callers treat false as
// "denied" rather than "allowed" -- with sessions, failing open would mean an
// unreachable Redis authenticates everyone.
template <typename Op>
bool redisTry(Op &&op, const std::string &what) {
    try {
        return op();
    } catch (const sw::redis::Error &e) {
        LOG_ERROR("redis {} failed: {}", what, e.what());
        return false;
    } catch (const std::exception &e) {
        LOG_ERROR("redis {} failed: {}", what, e.what());
        return false;
    }
}

}  // namespace chat_im
