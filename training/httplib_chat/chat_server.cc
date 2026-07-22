#include "httplib.h"
#include <iostream>
#include <vector>
#include <mutex>
#include <ctime>
#include <optional>

// 消息数据结构
struct Message {
    int id;
    std::string user;
    std::string text;
    long timestamp;
};

// === 临时手撸的 JSON 工具（生产环境请用 nlohmann/json） ===
// 从形如 {"user":"joey","text":"hi"} 的 JSON 中提取指定字符串字段的值
// 不支持转义、嵌套、空白可变等情况，仅供本练习用
static std::optional<std::string>
extract_string_field(const std::string &json, const std::string &field) {
    // 找 "field"
    std::string key = "\"" + field + "\"";
    size_t key_pos = json.find(key);
    if (key_pos == std::string::npos) return std::nullopt;

    // 找冒号
    size_t colon = json.find(':', key_pos + key.size());
    if (colon == std::string::npos) return std::nullopt;

    // 找冒号后的第一个双引号（值的开头）
    size_t val_start = json.find('"', colon + 1);
    if (val_start == std::string::npos) return std::nullopt;

    // 找值的结尾双引号
    size_t val_end = json.find('"', val_start + 1);
    if (val_end == std::string::npos) return std::nullopt;

    return json.substr(val_start + 1, val_end - val_start - 1);
}

class ChatServer {
public:
    ChatServer(int port) : _port(port), _next_id(1) {
        // 注册 POST /send 路由
        _server.Post("/send", [this](const httplib::Request &req,
                                     httplib::Response &rsp) {
            HandleSend(req, rsp);
        });
    }

    void run() {
        std::cout << "ChatServer listening on 0.0.0.0:" << _port << std::endl;
        _server.listen("0.0.0.0", _port);
    }

private:
    void HandleSend(const httplib::Request &req, httplib::Response &rsp) {
        // 1. 从 JSON body 里提取 user 和 text
        auto user_opt = extract_string_field(req.body, "user");
        auto text_opt = extract_string_field(req.body, "text");

        if (!user_opt || !text_opt) {
            // 400 Bad Request: 客户端发的请求不合法
            rsp.status = 400;
            rsp.set_content(R"({"error":"missing user or text field"})",
                            "application/json");
            return;
        }

        // 业务规则校验：user/text 不能为空
        if (user_opt->empty() || text_opt->empty()) {
            rsp.status = 400;
            rsp.set_content(R"({"error":"user or text is empty"})",
                            "application/json");
            return;
        }

        // 2. 修改共享状态：必须加锁
        int new_id;
        {
            std::lock_guard<std::mutex> lock(_mutex);
            new_id = _next_id++;
            Message msg{
                new_id,
                *user_opt,
                *text_opt,
                static_cast<long>(std::time(nullptr))
            };
            _messages.push_back(std::move(msg));
            // 离开作用域，lock 自动释放

            // 顺便打印到 server 终端，方便观察
            std::cout << "[#" << new_id << "] "
                      << *user_opt << ": " << *text_opt << std::endl;
        }

        // 3. 返回新消息的 id
        std::string body = "{\"id\":" + std::to_string(new_id) + "}";
        rsp.status = 200;
        rsp.set_content(body, "application/json");
    }

private:
    int _port;
    httplib::Server _server;

    std::vector<Message> _messages;
    int _next_id;
    std::mutex _mutex;
};

int main() {
    ChatServer server(8080);
    server.run();
    return 0;
}