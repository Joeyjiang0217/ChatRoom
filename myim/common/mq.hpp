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
#include <functional>
#include <memory>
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
        _loop = EV_DEFAULT;

        // Started here, before the loop thread exists, rather than in the
        // destructor. libev watchers must not be started concurrently with a
        // running loop; ev_async_send is the only thread-safe libev call, and
        // it requires the watcher to already be active.
        ev_async_init(&_async_watcher, breakLoop);
        ev_async_start(_loop, &_async_watcher);

        const std::string url = "amqp://" + user + ":" + passwd + "@" + host + "/";
        AMQP::Address address(url);
        _handler    = std::make_unique<AMQP::LibEvHandler>(_loop);
        _connection = std::make_unique<AMQP::TcpConnection>(_handler.get(), address);
        _channel    = std::make_unique<AMQP::TcpChannel>(_connection.get());

        _loop_thread = std::thread([this]() { ev_run(_loop, 0); });
    }

    ~MQClient() { stop(); }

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
        ev_async_send(_loop, &_async_watcher);  // the one thread-safe libev call
        if (_loop_thread.joinable()) _loop_thread.join();
    }

    // Declares exchange, queue, binding, and the dead-letter pair behind them.
    //
    // The dead-letter arguments are set at DECLARATION time and cannot be
    // changed afterwards: re-declaring an existing queue with different
    // arguments fails with PRECONDITION_FAILED. Adding dead-lettering to a
    // deployment that already has the queue therefore needs a new queue name,
    // not an edited declaration.
    void declareComponents(const std::string &exchange,
                           const std::string &queue,
                           const std::string &routing_key,
                           const std::string &dlx_exchange,
                           const std::string &dlq_queue,
                           AMQP::ExchangeType type = AMQP::ExchangeType::direct) {
        // Dead-letter side first, so it exists before anything can be routed
        // to it.
        _channel->declareExchange(dlx_exchange, type)
            .onError([dlx_exchange](const char *m) {
                LOG_FATAL("failed to declare dlx exchange {}: {}", dlx_exchange, m);
                abort();
            });
        _channel->declareQueue(dlq_queue)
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
        _channel->declareExchange(exchange, type)
            .onError([exchange](const char *m) {
                LOG_FATAL("failed to declare exchange {}: {}", exchange, m);
                abort();
            });

        AMQP::Table args;
        args["x-dead-letter-exchange"]    = dlx_exchange;
        args["x-dead-letter-routing-key"] = kDeadRoutingKey;
        _channel->declareQueue(queue, args)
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

    // ⚠️ A true return means the message was handed to the local AMQP library,
    // NOT that the broker received or persisted it. Confirming that needs
    // publisher confirms, which are not enabled here.
    bool publish(const std::string &exchange, const std::string &msg,
                 const std::string &routing_key) {
        if (_channel->publish(exchange, routing_key, msg) == false) {
            LOG_ERROR("failed to publish to exchange {}", exchange);
            return false;
        }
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

    static constexpr const char *kDeadRoutingKey = "dead";
    static constexpr const char *kConsumerTag    = "chat-im-consumer";

    struct ev_async  _async_watcher;
    struct ev_loop  *_loop = nullptr;
    std::atomic<bool> _stopped{false};

    std::unique_ptr<AMQP::LibEvHandler>  _handler;
    std::unique_ptr<AMQP::TcpConnection> _connection;
    std::unique_ptr<AMQP::TcpChannel>    _channel;
    std::thread _loop_thread;
};

}  // namespace chat_im
