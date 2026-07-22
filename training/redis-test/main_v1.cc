#include <sw/redis++/redis.h>
#include <iostream>

int main() {
    try {
        // 连接本机 Redis
        sw::redis::Redis redis("tcp://127.0.0.1:6379");

        // 最简单的健康检查：ping 一下
        auto pong = redis.ping();
        std::cout << "Redis 返回: " << pong << std::endl;

        // 写一个键值对
        redis.set("hello", "redis-plus-plus");

        // 读出来
        auto val = redis.get("from_cli");
        if (val) {
            std::cout << "读到 from_cli = " << *val << std::endl;
        } else {
            std::cout << "hello 不存在" << std::endl;
        }

        return 0;
    } catch (const sw::redis::Error &e) {
        std::cerr << "Redis 错误: " << e.what() << std::endl;
        return 1;
    }
}