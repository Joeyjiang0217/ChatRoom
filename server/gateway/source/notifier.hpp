#pragma once
// Delivering a notification to a user, if that user happens to be connected.
//
// ── Why this is an interface ──────────────────────────────────────────────
//
// Deciding WHO is told and WHAT they are told is the gateway's only real logic
// (gateway_policy.hpp). Actually writing bytes to a socket is not. Splitting
// them means the HTTP handlers can be tested by asserting on the pushes they
// produce, with no WebSocket anywhere -- and the WebSocket implementation is
// left with nothing to get wrong except the write itself.
#include <memory>
#include <string>
#include <vector>

#include "gateway_policy.hpp"
#include "logger.hpp"

namespace chat_im {

class INotifier {
public:
    virtual ~INotifier() = default;

    // ⚠️ Best effort, by contract. A recipient with no live connection is
    // silently skipped -- not queued, not retried. Every event pushed here has
    // an authoritative pull counterpart (see notify.proto), and inventing a
    // delivery guarantee at this layer would be inventing one the system does
    // not actually have.
    virtual void push(const std::vector<Push> &pushes) = 0;
};

// Used where notifications are out of scope (unit tests of the forwarding path,
// and any future non-interactive deployment of these handlers).
class NullNotifier : public INotifier {
public:
    void push(const std::vector<Push> &) override {}
};

}  // namespace chat_im
