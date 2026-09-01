#pragma once
// Who is connected, and on which socket.
//
// This is the only mutable state in the whole gateway, and it is the reason a
// gateway cannot be scaled by simply adding processes: a notification can only
// be delivered by the instance that happens to hold the recipient's socket.
// Everything else here is stateless request forwarding.
//
// ── ★ One connection per user ─────────────────────────────────────────────
//
// Binding a user who already has a connection EVICTS the old one, mirroring the
// user service, where a new login invalidates the previous session. Keeping both
// would mean holding a socket whose credential has already been revoked and
// pushing another device's messages down it.
//
// The consequence is that this system does not support multiple devices. That is
// a product limitation, not a bug, and it is the reason the new-message push
// drops the sender entirely instead of pushing to the sender's other sockets.
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <websocketpp/common/connection_hdl.hpp>

#include "logger.hpp"

namespace chat_im {

// What the gateway knows about one live socket.
struct ConnectionInfo {
    websocketpp::connection_hdl hdl;
    std::string user_id;
    std::string session_id;  // kept so the periodic sweep can re-resolve it
};

class ConnectionRegistry {
public:
    using ptr = std::shared_ptr<ConnectionRegistry>;
    using hdl_t = websocketpp::connection_hdl;

    struct BindResult {
        bool  evicted = false;  // this user already had a connection
        hdl_t evicted_hdl;      // ...and the caller must close it
    };

    // ★ Returns the connection it displaced rather than closing it here.
    //
    // Closing a websocketpp connection from inside a lock invites a deadlock:
    // close() can run the close handler synchronously, and that handler calls
    // back into this class. Handing the handle out and closing it after the lock
    // is released keeps this object free of any knowledge of the socket library
    // beyond the handle type.
    BindResult bind(const hdl_t &hdl, const std::string &uid, const std::string &ssid) {
        BindResult res;
        std::lock_guard<std::mutex> lock(_mutex);

        auto existing = _by_user.find(uid);
        if (existing != _by_user.end() && !sameHandle(existing->second, hdl)) {
            res.evicted = true;
            res.evicted_hdl = existing->second;
            // Drop the old handle's reverse entry NOW. Its close handler will
            // fire later and call unbind(), which is written to be a no-op once
            // the entry is gone.
            _by_hdl.erase(existing->second);
            LOG_INFO("user {} reconnected; evicting the previous connection", uid);
        }

        _by_user[uid] = hdl;
        _by_hdl[hdl] = ConnectionInfo{hdl, uid, ssid};
        return res;
    }

    // ⚠️ Removes this handle only, and only if the user still points AT it.
    //
    // The order that makes this necessary: user U reconnects, bind() evicts the
    // old socket and repoints U at the new one, and only THEN does the old
    // socket's close handler run. A naive `_by_user.erase(uid)` at that point
    // would unregister the connection that is currently live, and U would stop
    // receiving notifications while apparently connected.
    void unbind(const hdl_t &hdl) {
        std::lock_guard<std::mutex> lock(_mutex);
        auto it = _by_hdl.find(hdl);
        if (it == _by_hdl.end()) return;  // already evicted, or never bound
        const std::string uid = it->second.user_id;
        _by_hdl.erase(it);

        auto u = _by_user.find(uid);
        if (u != _by_user.end() && sameHandle(u->second, hdl)) _by_user.erase(u);
    }

    // The socket to push to, or false when the user is offline. Offline is the
    // normal case, not an error: notifications are best effort.
    bool handleOf(const std::string &uid, hdl_t *out) const {
        std::lock_guard<std::mutex> lock(_mutex);
        auto it = _by_user.find(uid);
        if (it == _by_user.end()) return false;
        *out = it->second;
        return true;
    }

    bool userOf(const hdl_t &hdl, std::string *uid) const {
        std::lock_guard<std::mutex> lock(_mutex);
        auto it = _by_hdl.find(hdl);
        if (it == _by_hdl.end()) return false;
        *uid = it->second.user_id;
        return true;
    }

    bool isBound(const hdl_t &hdl) const {
        std::lock_guard<std::mutex> lock(_mutex);
        return _by_hdl.find(hdl) != _by_hdl.end();
    }

    // A copy, on purpose. The sweep re-resolves every session through the user
    // service, which costs a round trip per connection; holding the lock across
    // that would stall every push and every connect for the duration.
    std::vector<ConnectionInfo> snapshot() const {
        std::lock_guard<std::mutex> lock(_mutex);
        std::vector<ConnectionInfo> out;
        out.reserve(_by_hdl.size());
        for (const auto &kv : _by_hdl) out.push_back(kv.second);
        return out;
    }

    size_t size() const {
        std::lock_guard<std::mutex> lock(_mutex);
        return _by_hdl.size();
    }

private:
    // `connection_hdl` is a weak_ptr, which has no operator== and no hash. Two
    // handles refer to the same connection when they share a control block, and
    // owner_less is the only comparison that answers that -- comparing the
    // pointed-to addresses would be undefined once the connection is gone.
    static bool sameHandle(const hdl_t &a, const hdl_t &b) {
        return !a.owner_before(b) && !b.owner_before(a);
    }

    mutable std::mutex _mutex;
    std::unordered_map<std::string, hdl_t> _by_user;
    std::map<hdl_t, ConnectionInfo, std::owner_less<hdl_t>> _by_hdl;
};

}  // namespace chat_im
