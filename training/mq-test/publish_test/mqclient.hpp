#ifndef AEA311B9_53FA_47C3_B81B_139A28E1EDCD
#define AEA311B9_53FA_47C3_B81B_139A28E1EDCD
#include <amqpcpp.h>
#include <amqpcpp/libev.h>
#include <ev.h>
#include <thread>
#include <memory>
#include <functional>
#include <iostream>

class MQClient
{
public:
    // 消费回调的类型：收到消息后，把消息内容(string)交给用户的处理函数
    using MessageCallback = std::function<void(const std::string &)>;

    // ───── 构造：建立连接 + 开后台线程跑事件循环 ─────
    MQClient(const std::string &user,
             const std::string &password,
             const std::string &host)
    {
        // 1. 创建事件循环
        _loop = EV_DEFAULT;

        // 2. 创建适配器
        _handler = std::make_unique<AMQP::LibEvHandler>(_loop);

        // 3. 拼连接串并建立连接
        AMQP::Address address("amqp://" + user + ":" + password + "@" + host + "/");
        _connection = std::make_unique<AMQP::TcpConnection>(_handler.get(), address);

        // 4. 创建 channel
        _channel = std::make_unique<AMQP::TcpChannel>(_connection.get());

        // 5. 关键：开一个后台线程专门跑 ev_run，不阻塞主线程
        _loop_thread = std::make_unique<std::thread>([this]() {
            ev_run(_loop, 0);
        });
    }

    // ───── 析构：停止循环、回收线程、断开连接 ─────
    ~MQClient()
    {
        // 通知事件循环退出（ev_break 让 ev_run 返回）
        // 注意：要在循环所在的上下文安全地停，这里用最简单方式
        if (_connection) _connection->close();
        ev_break(_loop, EVBREAK_ALL);

        // 等后台线程结束
        if (_loop_thread && _loop_thread->joinable())
            _loop_thread->join();
    }

    // ───── 功能1：声明交换机、队列并绑定 ─────
    void declareComponents(const std::string &exchange,
                           const std::string &queue,
                           const std::string &routingKey)
    {
        _channel->declareExchange(exchange, AMQP::direct);
        _channel->declareQueue(queue);
        _channel->bindQueue(exchange, queue, routingKey);
    }

    // ───── 功能2：发布消息 ─────
    void publish(const std::string &exchange,
                 const std::string &routingKey,
                 const std::string &message)
    {
        _channel->publish(exchange, routingKey, message);
    }

    // ───── 功能3：订阅队列，收到消息时调用用户给的回调 ─────
    void consume(const std::string &queue, const MessageCallback &cb)
    {
        _channel->consume(queue)
            .onReceived([this, cb](const AMQP::Message &message,
                                   uint64_t deliveryTag,
                                   bool redelivered)
            {
                // 把字节转成 string 交给用户回调
                std::string content(message.body(), message.bodySize());
                cb(content);
                // 自动 ack
                _channel->ack(deliveryTag);
            })
            .onError([](const char *msg)
            {
                std::cout << "订阅失败：" << msg << std::endl;
            });
    }

private:
    struct ev_loop *_loop;
    std::unique_ptr<AMQP::LibEvHandler> _handler;
    std::unique_ptr<AMQP::TcpConnection> _connection;
    std::unique_ptr<AMQP::TcpChannel> _channel;
    std::unique_ptr<std::thread> _loop_thread;
};


#endif /* AEA311B9_53FA_47C3_B81B_139A28E1EDCD */
