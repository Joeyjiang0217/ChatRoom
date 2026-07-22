#include "icsearch.hpp"
#include "logger.hpp"
#include <iostream>
#include <thread>
#include <chrono>

int main() {
    // 1. 初始化日志器（调试模式：输出到 stdout，最低 trace 级别）
    bite_im::init_logger(false, "", 0);

    // 2. 创建 elasticlient 客户端，指向你的 ES
    auto client = std::make_shared<elasticlient::Client>(
        std::vector<std::string>{"http://127.0.0.1:9200/"}
    );

    // 注意：跳过 ESIndex(...).create()，因为它有 bug
    // 假设 user 索引已经在 Kibana 里手动建好（你之前已经建过了）

    std::cout << "\n===== 1. 插入第一条文档 =====" << std::endl;
    bool ok1 = bite_im::ESInsert(client, "user")
        .append("user_id",  std::string("USERtest-001"))
        .append("nickname", std::string("测试用户A"))
        .append("phone",    std::string("13700000001"))
        .append("avatar_id", std::string("avatar_test_001"))
        .insert("USERtest-001");
    std::cout << "插入结果: " << (ok1 ? "成功" : "失败") << std::endl;

    std::cout << "\n===== 2. 插入第二条文档 =====" << std::endl;
    bool ok2 = bite_im::ESInsert(client, "user")
        .append("user_id",  std::string("USERtest-002"))
        .append("nickname", std::string("测试小明"))
        .append("phone",    std::string("13700000002"))
        .append("avatar_id", std::string("avatar_test_002"))
        .insert("USERtest-002");
    std::cout << "插入结果: " << (ok2 ? "成功" : "失败") << std::endl;

    std::cout << "\n===== 等待 1 秒（让 ES refresh） =====" << std::endl;
    std::this_thread::sleep_for(std::chrono::seconds(1));

    std::cout << "\n===== 3. 搜索：昵称含'测试'，排除 001 =====" << std::endl;
    auto hits = bite_im::ESSearch(client, "user")
        .append_must_match("nickname", "测试")
        .append_must_not_terms("user_id", {"USERtest-001"})
        .search();

    std::cout << "命中 " << hits.size() << " 条:" << std::endl;
    for (Json::Value::ArrayIndex i = 0; i < hits.size(); i++) {
        std::cout << "  _id=" << hits[i]["_id"].asString()
                  << "  nickname=" << hits[i]["_source"]["nickname"].asString()
                  << "  _score=" << hits[i]["_score"].asFloat()
                  << std::endl;
    }

    std::cout << "\n===== 4. 清理测试数据 =====" << std::endl;
    bite_im::ESRemove(client, "user").remove("USERtest-001");
    bite_im::ESRemove(client, "user").remove("USERtest-002");
    std::cout << "清理完成" << std::endl;

    return 0;
}