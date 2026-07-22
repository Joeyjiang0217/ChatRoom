#include "mqclient.hpp"

int main()
{
    // 一行构造：连接 + 后台事件循环
    MQClient client("root", "123456", "localhost");

    // 声明交换机、队列、绑定（和生产者一样，幂等，复用已存在的）
    client.declareComponents("test-exchange", "test-queue", "test-key");

    // 订阅队列：只需传"收到消息后干什么"，其余(转string、ack)封装内部全包了
    client.consume("test-queue", [](const std::string &content) {
        std::cout << "收到消息：" << content << std::endl;
    });

    std::cout << "消费者已启动，等待消息中... (Ctrl+C 退出)" << std::endl;

    // 消费者要持续运行等消息，所以这里不能让 main 退出
    // 用一个死循环阻塞主线程（后台线程在收消息）
    while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    return 0;
}