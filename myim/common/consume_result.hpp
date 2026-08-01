#pragma once
// The vocabulary a queue consumer uses to report what happened to a message.
//
// Kept apart from mq.hpp on purpose: deciding WHAT a failure means is domain
// logic, while acking and rejecting is transport. Splitting them lets the
// decision functions -- and their tests -- be written without linking an AMQP
// library or an event loop.

namespace chat_im {

// Three outcomes, not two.
//
// A bool cannot express what a consumer needs to say, because "I failed" splits
// into two cases that require opposite handling:
//
//   Retry  -- the cause is in the ENVIRONMENT (database busy, upstream down).
//             The same bytes may well succeed later, so put the message back.
//   Reject -- the cause is in the MESSAGE (unparseable, missing required
//             fields). The same bytes will fail identically forever: a "poison
//             message". Requeueing one is fatal for a single-threaded consumer,
//             which then spins on it at thousands of attempts per second and
//             blocks every message behind it -- one malformed message takes the
//             whole pipeline down.
//
// The reference implementation returns void from its callback and acknowledges
// unconditionally afterwards, so the outcome is not merely misclassified, it is
// never observed: a message whose storage failed is deleted from the queue
// exactly like one that succeeded.
//
// Note what these values map to on the wire. AMQP has only two verbs for
// finishing a delivery, ack and reject; there is no "retry" verb. Retrying is
// what `reject` PLUS the requeue flag produces -- reject answers "did I handle
// it", requeue answers "what happens to it now".
enum class ConsumeResult {
    Ok,      // handled            -> ack
    Retry,   // transient failure  -> reject + requeue (then dead-letter)
    Reject,  // poison message     -> reject, no requeue -> dead-letter queue
};

inline const char *toString(ConsumeResult r) {
    switch (r) {
        case ConsumeResult::Ok:     return "Ok";
        case ConsumeResult::Retry:  return "Retry";
        case ConsumeResult::Reject: return "Reject";
    }
    return "?";
}

}  // namespace chat_im
