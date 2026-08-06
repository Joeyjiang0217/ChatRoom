#pragma once
// RabbitMQ access layer (AMQP-CPP over a libev event loop).
//
// The consumer side is where most of this file's design lives, because a queue
// consumer has a property no RPC handler has: THERE IS NO CALLER. Nothing is
// waiting on the result, so a failure cannot be returned to anyone. The only
// channel back to the outside world is the acknowledgement, which is why
// getting ack/reject right is the difference between at-least-once delivery and
// silent data loss.
#include <ev.h>
#include <amqpcpp.h>
#include <amqpcpp/libev.h>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include "consume_result.hpp"
#include "logger.hpp"

namespace chat_im {

// ============================================================================
//  Client
// ============================================================================

class MQClient {
public:
    using ptr = std::shared_ptr<MQClient>;
    using MessageCallback = std::function<ConsumeResult(const char *, size_t)>;

    MQClient(const std::string &user, const std::string &passwd,
             const std::string &host) {
        // ⚠️ A PRIVATE loop, not EV_DEFAULT.
        //
        // EV_DEFAULT is a process-wide singleton. Since every client below
        // starts its own thread running ev_run() on whatever loop it holds, two
        // MQClient instances sharing the default loop means two threads calling
        // ev_run() on the same loop -- which libev detects and aborts on:
        //   "libev: ev_loop recursion during release detected"
        //
        // Nothing in the services needs two clients, which is why this went
        // unnoticed; the transmit service's tests do, because each case stands
        // up its own consumer on a private queue to read back what was
        // published. A type that starts its own event loop has to own that loop.
        _loop = ev_loop_new(EVFLAG_AUTO);
        if (_loop == nullptr) {
            LOG_FATAL("failed to create an event loop for the AMQP client");
            abort();
        }

        // Both watchers are started here, before the loop thread exists, rather
        // than on demand. libev watchers must not be started concurrently with a
        // running loop; ev_async_send is the only thread-safe libev call, and it
        // requires the watcher to already be active.
        ev_async_init(&_async_watcher, breakLoop);
        ev_async_start(_loop, &_async_watcher);

        ev_async_init(&_publish_watcher, onPublishWakeup);
        _publish_watcher.data = this;  // after init: how the callback finds us
        ev_async_start(_loop, &_publish_watcher);

        const std::string url = "amqp://" + user + ":" + passwd + "@" + host + "/";
        AMQP::Address address(url);
        _handler    = std::make_unique<AMQP::LibEvHandler>(_loop);
        _connection = std::make_unique<AMQP::TcpConnection>(_handler.get(), address);
        _channel    = std::make_unique<AMQP::TcpChannel>(_connection.get());

        _loop_thread = std::thread([this]() { ev_run(_loop, 0); });
    }

    ~MQClient() {
        stop();
        // Order matters. The AMQP objects hold the loop, so they go first; the
        // loop is only safe to destroy once nothing references it and no thread
        // is running it (stop() has joined). Left to the implicit member
        // destruction that runs AFTER this body, they would be torn down after
        // the loop they point at.
        _channel.reset();
        _connection.reset();
        _handler.reset();
        if (_loop != nullptr) {
            ev_loop_destroy(_loop);
            _loop = nullptr;
        }
    }

    // Stops consuming and joins the event-loop thread. Idempotent.
    //
    // ★ Callers must invoke this EXPLICITLY, before tearing down whatever the
    // consumer callback points at.
    //
    // The callback is typically bound to a service object owned by something
    // else (a brpc::Server owns its services and deletes them on destruction).
    // C++ destroys members in reverse declaration order, so whether the service
    // object outlives this event-loop thread depends on the order two member
    // variables happen to appear in -- and if the service is destroyed first,
    // the loop thread can dispatch a message into freed memory. Relying on
    // declaration order for a lifetime guarantee is a use-after-free waiting
    // for someone to tidy up the member list; an explicit shutdown says it out
    // loud instead.
    void stop() {
        if (_stopped.exchange(true)) return;

        // Flush first. publish() already returned true for anything still
        // queued, so breaking the loop now would drop messages the caller was
        // told had been accepted -- precisely the silent loss the rest of this
        // class exists to prevent.
        //
        // Bounded, because a dead broker must not turn shutdown into a hang: at
        // that point the messages are unpublishable anyway, and saying so in the
        // log beats blocking the process forever.
        ev_async_send(_loop, &_publish_watcher);
        for (int i = 0; i < 50; ++i) {
            {
                std::lock_guard<std::mutex> lock(_pending_mutex);
                if (_pending.empty()) break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        {
            std::lock_guard<std::mutex> lock(_pending_mutex);
            if (_pending.empty() == false) {
                LOG_ERROR("{} accepted messages were never published", _pending.size());
            }
        }

        ev_async_send(_loop, &_async_watcher);  // the one thread-safe libev call
        if (_loop_thread.joinable()) _loop_thread.join();
    }

    // Declares exchange, queue, binding, and the dead-letter pair behind them.
    //
    // ★ Everything here is declared DURABLE, and publish() marks every message
    // persistent. The two are useless apart: a durable queue holding transient
    // messages comes back empty after a broker restart, and persistent messages
    // in a transient queue die with the queue itself. Only both together mean
    // "an accepted message survives the broker going down".
    //
    // ⚠️ Durability -- like the dead-letter arguments below -- is fixed at
    // DECLARATION time and cannot be changed afterwards: re-declaring an
    // existing entity with different properties fails with PRECONDITION_FAILED,
    // and the error handlers here abort(), so a build that declares
    // `durable` against entities a previous build created transient does not
    // degrade -- it crash-loops on startup. Adding durability to a deployment
    // therefore means NEW NAMES, which is why the defaults in message_server.cc
    // carry a generation suffix rather than being edited in place.
    void declareComponents(const std::string &exchange,
                           const std::string &queue,
                           const std::string &routing_key,
                           const std::string &dlx_exchange,
                           const std::string &dlq_queue,
                           AMQP::ExchangeType type = AMQP::ExchangeType::direct) {
        // Dead-letter side first, so it exists before anything can be routed
        // to it.
        _channel->declareExchange(dlx_exchange, type, AMQP::durable)
            .onError([dlx_exchange](const char *m) {
                LOG_FATAL("failed to declare dlx exchange {}: {}", dlx_exchange, m);
                abort();
            });
        _channel->declareQueue(dlq_queue, AMQP::durable)
            .onError([dlq_queue](const char *m) {
                LOG_FATAL("failed to declare dead-letter queue {}: {}", dlq_queue, m);
                abort();
            });
        _channel->bindQueue(dlx_exchange, dlq_queue, kDeadRoutingKey)
            .onError([dlx_exchange, dlq_queue](const char *m) {
                LOG_FATAL("failed to bind {} -> {}: {}", dlx_exchange, dlq_queue, m);
                abort();
            });

        // Main side. The broker moves a message here on its own whenever a
        // consumer rejects it without requeue (also on TTL expiry or queue
        // overflow) -- the application does not publish to it.
        _channel->declareExchange(exchange, type, AMQP::durable)
            .onError([exchange](const char *m) {
                LOG_FATAL("failed to declare exchange {}: {}", exchange, m);
                abort();
            });

        AMQP::Table args;
        args["x-dead-letter-exchange"]    = dlx_exchange;
        args["x-dead-letter-routing-key"] = kDeadRoutingKey;
        _channel->declareQueue(queue, AMQP::durable, args)
            .onError([queue](const char *m) {
                LOG_FATAL("failed to declare queue {}: {}", queue, m);
                abort();
            });
        _channel->bindQueue(exchange, queue, routing_key)
            .onError([exchange, queue](const char *m) {
                LOG_FATAL("failed to bind {} -> {}: {}", exchange, queue, m);
                abort();
            });
        // Aborting rather than logging is deliberate: these run at startup, and
        // a service whose queues are not wired up correctly should fail loudly
        // instead of coming up half-configured and quietly dropping traffic.
    }

    // Caps how many unacknowledged messages the broker will push to us.
    //
    // Without it the broker streams the entire backlog to the single consumer
    // as fast as the socket allows, and all of it sits in client memory: a
    // queue that has built up during an outage becomes an out-of-memory kill on
    // recovery. A small window also limits how far a requeued message can slip
    // behind the messages already in flight ahead of it.
    void setPrefetch(uint16_t count) {
        _channel->setQos(count).onError([count](const char *m) {
            LOG_ERROR("failed to set prefetch to {}: {}", count, m);
        });
    }

    // Queues a message for publishing. Safe to call from any thread.
    //
    // ★ The handoff is not an optimisation, it is a correctness requirement.
    // AMQP-CPP is single-threaded by design: every operation on a channel has to
    // happen on the thread running the event loop, because publishing writes
    // AMQP frames into one shared output buffer while that same loop thread is
    // parsing incoming frames on the same connection. Calling publish() straight
    // from an RPC handler means N brpc workers interleaving frames -- the stream
    // goes malformed, the broker closes the channel, `_state` leaves
    // state_ready, and from then on EVERY publish returns false
    // (channelimpl.h:268). Not a crash; just a service that silently stops
    // producing.
    //
    // So the caller only enqueues and wakes the loop; the actual publish happens
    // in drainPending() below, on the loop thread. ev_async_send is the one
    // libev call documented as thread-safe, which is exactly what it is for.
    //
    // ⚠️ A true return means the message was ACCEPTED FOR PUBLISHING -- not that
    // the broker has it, and now not even that the local library has serialised
    // it yet. The previous `true` was already only "handed to the local
    // library", so this is the same guarantee one step earlier. Confirming the
    // broker actually took it needs publisher confirms, which are not enabled.
    // A broken connection is reported on the NEXT call, via the flag below.
    bool publish(const std::string &exchange, const std::string &msg,
                 const std::string &routing_key) {
        if (_publish_broken.load()) {
            LOG_ERROR("refusing to publish to {}: the channel is no longer usable",
                      exchange);
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(_pending_mutex);
            // Bounded on purpose. If the broker is unreachable the loop thread
            // stops draining, and an unbounded queue would turn a broker outage
            // into an out-of-memory kill -- trading a visible failure for an
            // invisible one.
            if (_pending.size() >= kMaxPending) {
                LOG_ERROR("publish backlog is full ({} messages); dropping the publish "
                          "to {} rather than growing without bound", kMaxPending, exchange);
                return false;
            }
            _pending.push_back({exchange, routing_key, msg});
        }
        ev_async_send(_loop, &_publish_watcher);
        return true;
    }

    void consume(const std::string &queue, const MessageCallback &cb) {
        _channel->consume(queue, kConsumerTag)
            .onReceived([this, cb](const AMQP::Message &msg, uint64_t tag,
                                   bool redelivered) {
                ConsumeResult r;
                // An exception escaping the callback would leave the delivery
                // unacknowledged forever, and once prefetch fills with such
                // deliveries the consumer stops receiving anything at all. A
                // callback that throws is by definition not something a retry
                // fixes, so it is treated as poison.
                try {
                    r = cb(msg.body(), msg.bodySize());
                } catch (const std::exception &e) {
                    LOG_ERROR("consumer callback threw, routing to DLQ: {}", e.what());
                    r = ConsumeResult::Reject;
                }

                switch (r) {
                    case ConsumeResult::Ok:
                        _channel->ack(tag);
                        break;

                    case ConsumeResult::Retry:
                        // `redelivered` is the retry budget. It is not a
                        // counter -- AMQP only reports "this may have been
                        // delivered before" -- but it is enough for a single
                        // retry, and it is already in the signature (the
                        // reference implementation accepts the parameter and
                        // never looks at it). An exact count needs either a
                        // header maintained by the application or a quorum
                        // queue's x-delivery-count.
                        if (redelivered) {
                            LOG_ERROR("retry budget exhausted, routing to DLQ");
                            _channel->reject(tag);
                        } else {
                            // ⚠️ AMQP::requeue, not `true`. reject() takes an
                            // int of FLAGS, and AMQP::requeue is 32768 --
                            // passing `true` silently means 1, which is no flag
                            // at all, i.e. the exact opposite: the message is
                            // dead-lettered instead of retried. bool converts
                            // to int without a warning.
                            _channel->reject(tag, AMQP::requeue);
                        }
                        break;

                    case ConsumeResult::Reject:
                        _channel->reject(tag);  // no requeue -> dead-letter
                        break;
                }
            })
            .onError([queue](const char *m) {
                LOG_FATAL("failed to consume from {}: {}", queue, m);
                abort();
            });
    }

private:
    static void breakLoop(struct ev_loop *loop, ev_async *, int) {
        ev_break(loop, EVBREAK_ALL);
    }

    static void onPublishWakeup(struct ev_loop *, ev_async *w, int) {
        static_cast<MQClient *>(w->data)->drainPending();
    }

    // Runs ONLY on the event-loop thread, which is the whole point: this is the
    // single place that touches the channel for publishing.
    void drainPending() {
        std::deque<Pending> batch;
        {
            std::lock_guard<std::mutex> lock(_pending_mutex);
            batch.swap(_pending);
        }
        for (const auto &p : batch) {
            // setPersistent() is delivery_mode=2: the broker writes the message
            // to disk before considering it queued. Without it a broker restart
            // drops every message still in the queue even when the queue itself
            // is durable -- the two settings are useless apart.
            //
            // ⚠️ AMQP::Envelope does NOT own its body, it keeps a bare pointer
            // (envelope.h:50: "The data buffer ... must be valid during the
            // lifetime of the Envelope object"). `p` outlives the envelope here;
            // constructing one over a temporary would not be safe.
            AMQP::Envelope envelope(p.body.data(), p.body.size());
            envelope.setPersistent();
            if (_channel->publish(p.exchange, p.routing_key, envelope) == false) {
                // Latched rather than logged and forgotten. A channel that has
                // left state_ready never recovers on its own, so every later
                // publish would fail identically -- callers should be told on
                // their own call instead of discovering it in the log.
                LOG_ERROR("publish to exchange {} failed; marking the channel broken",
                          p.exchange);
                _publish_broken.store(true);
            }
        }
    }

    struct Pending {
        std::string exchange;
        std::string routing_key;
        std::string body;
    };

    static constexpr const char *kDeadRoutingKey = "dead";
    static constexpr const char *kConsumerTag    = "chat-im-consumer";
    // Roughly a burst of a few seconds at this service's expected rate. Small
    // enough that a stuck broker is noticed, large enough to absorb a blip.
    static constexpr std::size_t kMaxPending = 10000;

    struct ev_async  _async_watcher;
    struct ev_async  _publish_watcher;
    struct ev_loop  *_loop = nullptr;
    std::atomic<bool> _stopped{false};

    std::mutex        _pending_mutex;
    std::deque<Pending> _pending;
    std::atomic<bool> _publish_broken{false};

    std::unique_ptr<AMQP::LibEvHandler>  _handler;
    std::unique_ptr<AMQP::TcpConnection> _connection;
    std::unique_ptr<AMQP::TcpChannel>    _channel;
    std::thread _loop_thread;
};

}  // namespace chat_im
