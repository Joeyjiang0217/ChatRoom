#include "cpp-httplib/httplib.h"
#include <iostream>

class EchoServer {
public:
    EchoServer(int port) : _port(port) {
        // ① GET /greet?name=xxx  ——  读 query 参数
        _server.Get("/greet", [this](const httplib::Request &req,
                                     httplib::Response &rsp) {
            Greet(req, rsp);
        });

        // ② POST /echo  ——  把 body 原样返回
        _server.Post("/echo", [this](const httplib::Request &req,
                                     httplib::Response &rsp) {
            Echo(req, rsp);
        });

        // ③ GET /headers  ——  把客户端发来的所有请求头列出来
        _server.Get("/headers", [this](const httplib::Request &req,
                                       httplib::Response &rsp) {
            ShowHeaders(req, rsp);
        });

        // ④ GET /me  ——  演示自定义响应头
        _server.Get("/me", [this](const httplib::Request &req,
                                  httplib::Response &rsp) {
            Me(req, rsp);
        });
    }

    void run() {
        std::cout << "Server listening on 0.0.0.0:" << _port << std::endl;
        _server.listen("0.0.0.0", _port);
    }

private:
    // ① 演示 Request::params（URL ?key=value）
    void Greet(const httplib::Request &req, httplib::Response &rsp) {
        // req.params 是 std::multimap<string, string>
        // has_param / get_param_value 是 cpp-httplib 提供的便捷方法
        std::string name = "stranger";
        if (req.has_param("name")) {
            name = req.get_param_value("name");
        }
        std::string body = "Hello, " + name + "!";
        rsp.set_content(body, "text/plain");
        rsp.status = 200;
    }

    // ② 演示 Request::body（POST/PUT 的请求体）
    void Echo(const httplib::Request &req, httplib::Response &rsp) {
        // 把客户端发来的 body 原封不动塞回响应里
        // 用客户端声明的 Content-Type；如果没有，默认 text/plain
        std::string ct = "text/plain";
        if (req.has_header("Content-Type")) {
            ct = req.get_header_value("Content-Type");
        }
        rsp.set_content(req.body, ct);
        rsp.status = 200;
    }

    // ③ 演示 Request::headers（请求头是 multimap）
    void ShowHeaders(const httplib::Request &req, httplib::Response &rsp) {
        std::string body;
        for (const auto &kv : req.headers) {
            body += kv.first + ": " + kv.second + "\n";
        }
        rsp.set_content(body, "text/plain");
        rsp.status = 200;
    }

    // ④ 演示 Response::set_header（往响应里塞自定义头）
    void Me(const httplib::Request &req, httplib::Response &rsp) {
        rsp.set_header("X-Server-Name", "EchoServer");
        rsp.set_header("X-Author", "joey");
        rsp.set_content("check the headers", "text/plain");
        rsp.status = 200;
    }

private:
    int _port;
    httplib::Server _server;
};

int main() {
    EchoServer server(8080);
    server.run();
    return 0;
}