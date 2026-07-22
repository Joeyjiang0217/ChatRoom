#include <iostream>
#include <sstream>
#include <set>
#include <websocketpp/config/asio_no_tls.hpp>
#include <websocketpp/server.hpp>

using namespace std;

typedef websocketpp::server<websocketpp::config::asio> websocketsvr;
typedef websocketsvr::message_ptr message_ptr;

using websocketpp::lib::placeholders::_1;
using websocketpp::lib::placeholders::_2;
using websocketpp::lib::bind;

// 用 set 存所有活跃连接的 hdl
// std::owner_less 是 STL 提供的、专门比较 weak_ptr 的比较器
typedef set<websocketpp::connection_hdl,
            std::owner_less<websocketpp::connection_hdl>> ConnSet;
ConnSet g_connections;

void OnOpen(websocketsvr *server, websocketpp::connection_hdl hdl) {
    g_connections.insert(hdl);
    cout << "[WS] 连接建立 (当前在线: " << g_connections.size() << ")" << endl;
}

void OnClose(websocketsvr *server, websocketpp::connection_hdl hdl) {
    g_connections.erase(hdl);
    cout << "[WS] 连接关闭 (当前在线: " << g_connections.size() << ")" << endl;
}

void OnMessage(websocketsvr *server, websocketpp::connection_hdl hdl,
               message_ptr msg) {
    cout << "[WS] 收到消息: " << msg->get_payload()
         << " (广播给 " << g_connections.size() << " 人)" << endl;

    // 广播: 遍历所有活跃连接, 都发一份
    for (auto &target_hdl : g_connections) {
        server->send(target_hdl, msg->get_payload(),
                     websocketpp::frame::opcode::text);
    }
}

void OnHttp(websocketsvr *server, websocketpp::connection_hdl hdl) {
    cout << "[HTTP] 收到请求" << endl;
    websocketsvr::connection_ptr con = server->get_con_from_hdl(hdl);

    stringstream ss;
    ss << "<!doctype html><html><head>"
       << "<title>hello websocket</title></head><body>"
       << "<h1>hello websocketpp</h1>"
       << "</body></html>";

    con->set_body(ss.str());
    con->set_status(websocketpp::http::status_code::ok);
}

int main() {
    websocketsvr server;
    server.set_access_channels(websocketpp::log::alevel::none);
    server.init_asio();

    server.set_http_handler(bind(&OnHttp, &server, ::_1));
    server.set_open_handler(bind(&OnOpen, &server, ::_1));
    server.set_close_handler(bind(&OnClose, &server, ::_1));
    server.set_message_handler(bind(&OnMessage, &server, ::_1, ::_2));

    server.listen(8888);
    server.start_accept();

    cout << "广播服务器启动, 监听 8888 端口..." << endl;
    server.run();

    return 0;
}