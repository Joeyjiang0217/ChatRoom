#include "cpp-httplib/httplib.h"
#include <iostream>

// 辅助函数：打印响应内容（重复用，封一下）
void PrintResponse(const std::string &label, const httplib::Result &res) {
    std::cout << "=== " << label << " ===" << std::endl;
    if (!res) {
        std::cout << "Network error: "
                  << httplib::to_string(res.error()) << std::endl;
        return;
    }
    std::cout << "Status: " << res->status << std::endl;
    std::cout << "Body:   " << res->body << std::endl;
    // 只打印自定义响应头（X- 开头的），其他忽略
    for (const auto &kv : res->headers) {
        if (kv.first.rfind("X-", 0) == 0) {  // 以 "X-" 开头
            std::cout << "  " << kv.first << ": " << kv.second << std::endl;
        }
    }
    std::cout << std::endl;
}

int main() {
    httplib::Client cli("localhost", 8080);

    // ① GET /greet?name=joey  ——  带 query 参数
    //    cpp-httplib 没有"传 params 字典"的便捷重载，最简单的方式是
    //    把 query string 直接拼在 path 里
    {
        auto res = cli.Get("/greet?name=joey");
        PrintResponse("GET /greet?name=joey", res);
    }

    // ② POST /echo  ——  发送 body
    //    Post 的三个参数：path、body、Content-Type
    {
        std::string body = R"({"user":"joey","msg":"hello"})";
        auto res = cli.Post("/echo", body, "application/json");
        PrintResponse("POST /echo (json)", res);
    }

    // ③ GET /headers  ——  发自定义请求头给 server
    //    Get 的第二个参数可以传 Headers（multimap-like 初始化列表）
    {
        httplib::Headers headers = {
            {"X-Custom",   "from-cpp-client"},
            {"X-Trace-Id", "abc-123"}
        };
        auto res = cli.Get("/headers", headers);
        PrintResponse("GET /headers (with custom headers)", res);
    }

    // ④ GET /me  ——  读取响应的自定义 header
    //    这次响应里的 X-Server-Name / X-Author 会被打印出来
    {
        auto res = cli.Get("/me");
        PrintResponse("GET /me", res);
    }

    return 0;
}