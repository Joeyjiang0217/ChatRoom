#include "mqclient.hpp"     // 引入我们封装的 MQClient

int main()
{
    // 一行构造：连接 + 后台事件循环全在里面了
    MQClient client("root", "123456", "localhost");

    // 声明交换机、队列、绑定（封装成一个方法）
    client.declareComponents("test-exchange", "test-queue", "test-key");

    // 发布消息
    client.publish("test-exchange", "test-key", "Hello from MQClient!");
    std::cout << "消息已发送" << std::endl;

    // 给后台线程一点时间把消息真正发出去（见下方说明）
    std::this_thread::sleep_for(std::chrono::seconds(1));

    return 0;
}