#include <sw/redis++/redis.h>
#include <gflags/gflags.h>
#include <iostream>
#include <thread>
#include <vector>
#include <chrono>

using namespace sw::redis;

// ===== gflags 配置 =====
DEFINE_string(redis_host, "127.0.0.1", "Redis 服务器 IP 地址");
DEFINE_int32(redis_port, 6379, "Redis 服务器端口");
DEFINE_int32(redis_db, 0, "Redis 库编号 (0-15)");
DEFINE_bool(redis_keep_alive, true, "是否保持长连接");

// 全局连接，方便各个测试函数使用
std::shared_ptr<Redis> g_redis;

// ============================================================
// 实验 1: session 的写入和读取
// 场景: 用户登录成功后，服务端保存"session_id → user_id"
// ============================================================
void exp1_session_basic() {
    std::cout << "\n--- 实验 1: session 基础读写 ---\n";

    g_redis->set("session:abc123", "user_1001");
    g_redis->set("session:def456", "user_1002");

    auto u1 = g_redis->get("session:abc123");
    auto u2 = g_redis->get("session:def456");
    auto u3 = g_redis->get("session:not_exist");  // 不存在的 key

    std::cout << "session:abc123 -> " << (u1 ? *u1 : "(空)") << "\n";
    std::cout << "session:def456 -> " << (u2 ? *u2 : "(空)") << "\n";
    std::cout << "session:not_exist -> " << (u3 ? *u3 : "(空)") << "\n";
}

// ============================================================
// 实验 2: session 自动过期 (TTL)
// 场景: 设置 2 秒后过期，模拟登录态时间限制
// ============================================================
void exp2_session_ttl() {
    std::cout << "\n--- 实验 2: TTL 自动过期 ---\n";

    // 设置 2 秒过期
    g_redis->set("session:short_lived", "user_2001",
                 std::chrono::milliseconds(2000));

    auto before = g_redis->get("session:short_lived");
    std::cout << "立即读取: " << (before ? *before : "(空)") << "\n";

    std::cout << "等待 3 秒...\n";
    std::this_thread::sleep_for(std::chrono::seconds(3));

    auto after = g_redis->get("session:short_lived");
    std::cout << "3 秒后读取: " << (after ? *after : "(空 - 已过期)") << "\n";
}

// ============================================================
// 实验 3: 主动删除 session
// 场景: 用户点击"退出登录"，服务端删除其 session
// ============================================================
void exp3_logout() {
    std::cout << "\n--- 实验 3: 主动删除（退出登录）---\n";

    g_redis->set("session:to_remove", "user_3001");

    auto before = g_redis->exists("session:to_remove");
    std::cout << "删除前 exists: " << before << "\n";

    auto deleted = g_redis->del("session:to_remove");
    std::cout << "del 返回值: " << deleted << " (1 表示删了 1 个)\n";

    auto after = g_redis->exists("session:to_remove");
    std::cout << "删除后 exists: " << after << "\n";
}

// ============================================================
// 实验 4: 群成员列表
// 场景: 群 100 当前在线成员管理
// ============================================================
void exp4_group_members() {
    std::cout << "\n--- 实验 4: 群成员列表 ---\n";

    const std::string key = "group:100:online";

    // 清理上次的残留（实验重复运行时避免叠加）
    g_redis->del(key);

    // 4 个用户上线
    g_redis->rpush(key, "user_1001");
    g_redis->rpush(key, "user_1002");
    g_redis->rpush(key, "user_1003");
    g_redis->rpush(key, "user_1004");

    // 取出全部在线成员
    std::vector<std::string> members;
    g_redis->lrange(key, 0, -1, std::back_inserter(members));

    std::cout << "群 100 当前在线成员 (" << members.size() << " 人):\n";
    for (const auto& m : members) {
        std::cout << "  - " << m << "\n";
    }

    // user_1002 下线（从列表里移除）
    auto removed = g_redis->lrem(key, 0, "user_1002");
    std::cout << "user_1002 下线，移除了 " << removed << " 个匹配项\n";

    // 再次查看
    members.clear();
    g_redis->lrange(key, 0, -1, std::back_inserter(members));
    std::cout << "下线后在线成员 (" << members.size() << " 人):\n";
    for (const auto& m : members) {
        std::cout << "  - " << m << "\n";
    }
}

int main(int argc, char* argv[]) {
    // 解析命令行参数
    gflags::ParseCommandLineFlags(&argc, &argv, true);

    try {
        ConnectionOptions opts;
        opts.host = FLAGS_redis_host;
        opts.port = FLAGS_redis_port;
        opts.db = FLAGS_redis_db;
        opts.keep_alive = FLAGS_redis_keep_alive;

        g_redis = std::make_shared<Redis>(opts);

        std::cout << "连接 Redis "
                  << FLAGS_redis_host << ":" << FLAGS_redis_port
                  << " (db=" << FLAGS_redis_db << ")"
                  << " -> " << g_redis->ping() << "\n";

        exp1_session_basic();
        exp2_session_ttl();
        exp3_logout();
        exp4_group_members();

        std::cout << "\n所有实验完成\n";
        return 0;
    } catch (const Error &e) {
        std::cerr << "Redis 错误: " << e.what() << std::endl;
        return 1;
    }
}