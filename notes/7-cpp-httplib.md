# cpp-httplib —— 网关的 HTTP 接入层

---
## 一、逻辑设计（面试怎么答）

### cpp-httplib 是什么？解决什么问题？

- **单头文件（header-only）的 C++ HTTP 库**，`#include "httplib.h"` 就能用，**零外部依赖**，同时提供 **Server（服务端）** 和 **Client（客户端）** 两套能力。
- 项目里它只出现在**一个地方**：**gateway（网关）的 HTTP 接入层**——整个系统对外的唯一 HTTP 入口。

### 面试话术：

▎ "网关需要一个轻量 HTTP 服务器来接客户端的 REST 请求。cpp-httplib 头文件引入、零配置、API 极简、性能够用，不像引入 nginx/muduo 那么重，非常适合做微服务网关的接入层。如果追求极致高并发才会考虑 muduo 这类 Reactor 网络库或上 nginx——**选型看场景**。"

### ★ 项目架构分工（必须能画）

```
客户端 ──HTTP(cpp-httplib)──► 网关gateway ──RPC(brpc)──► 各微服务(user/friend/message...)
客户端 ◄──WebSocket(websocketpp)── 网关gateway     (服务器主动推送通知)
```

**关键认知：cpp-httplib 和 websocketpp 在同一个 gateway 进程里并存。**
- HTTP 处理**请求-响应**类操作（登录、发消息、搜索…）
- WebSocket 处理**服务器主动推送**（好友申请通知、新消息通知）
- `gateway_server.hpp:116` HTTP server 被丢进一个 **detach 的独立线程**跑，主线程留给 WebSocket 的 `run()`。

---
## 二、语法/技术点（只挑关键）

### ★ 1. 三个核心类型（面试要能默写）

```cpp
struct Request  { std::string method, path, body; Headers headers; Params params; };
struct Response { int status; std::string body;
                  void set_content(const std::string &s, const std::string &content_type); };
class Server {
    using Handler = std::function<void(const Request&, Response&)>;  // ★ 路由回调签名
    Server& Get(const std::string &pattern, Handler handler);
    Server& Post(const std::string &pattern, Handler handler);
    bool listen(const std::string &host, int port);   // ★ 阻塞式监听
};
```

**三点必记：**
- **Handler 签名**：`void(const Request&, Response&)` —— 请求进来，你往 Response 里填内容。
- **路由注册**：`Get/Post(路径, 回调)`，把 URL 路径映射到处理函数。
- **`listen` 是阻塞的** —— 所以项目里必须放到独立线程。

### ★ 2. 最小可运行骨架

```cpp
httplib::Server server;
server.Get("/hi", [](const httplib::Request &req, httplib::Response &rsp){
    rsp.set_content("<h1>HelloWorld</h1>", "text/html");
    rsp.status = 200;
});
server.listen("0.0.0.0", 8080);   // 阻塞
```

### ★ 3. 成员函数当 Handler —— `std::bind`（项目的实际写法）

Handler 要求可调用对象，而项目的处理函数是**类成员函数**（带隐藏的 `this`），所以用 `std::bind`：

```cpp
_http_server.Post(USERNAME_REGISTER,
    (httplib::Server::Handler)std::bind(&GatewayServer::UserRegister, this,
        std::placeholders::_1, std::placeholders::_2));
```
- `std::placeholders::_1` → Request，`_2` → Response（延迟到调用时才传入）
- 前面那个 `(httplib::Server::Handler)` **强转是为了消除重载歧义**
- 现代等价写法：`[this](const auto& req, auto& rsp){ UserRegister(req, rsp); }` —— 面试可以提一句"也可以用 lambda 更清晰"

### ★ 4. protobuf 序列化四件套（和 httplib 咬合的地方）

| 方法 | 方向 | 说明 |
|---|---|---|
| `SerializeToString(&s)` | 对象 → 字节 | 返回 bool，失败可判断 |
| `SerializeAsString()` | 对象 → 字节 | 直接返回 string，失败返回空 |
| `ParseFromString(s)` | 字节 → 对象 | 返回 bool，解析失败返回 false |
| `ParseFromArray(ptr, len)` | 字节 → 对象 | 从裸指针+长度解析（`message_server` 的 `onMessage` 用这个） |

---
## 三、项目使用（网关三段式）

gateway 构造函数里一口气注册了 **20 多条路由**（`gateway_server.hpp:88~115`），如 `/service/user/username_register`、`/service/friend/search_friend`。

### ★ 每个 Handler 都是雷打不动的"三段式"（以 `UserRegister` line 210 为例）

```cpp
void UserRegister(const httplib::Request &request, httplib::Response &response) {
    // ① 反序列化请求正文（body 是 protobuf 二进制，不是 JSON！）
    UserRegisterReq req; UserRegisterRsp rsp;
    req.ParseFromString(request.body);

    // ② 转发给对应微服务（brpc RPC 调用）
    auto channel = _mm_channels->choose(_user_service_name);  // 服务发现选节点
    UserService_Stub stub(channel.get());
    brpc::Controller cntl;
    stub.UserRegister(&cntl, &req, &rsp, nullptr);            // 真正业务在子服务

    // ③ 把子服务的响应序列化，塞回 HTTP 响应正文
    response.set_content(rsp.SerializeAsString(), "application/x-protbuf");
}
```

### 四个值得点出的设计细节

1. **body 里装的是 protobuf 二进制**，`content_type` 是 `application/x-protbuf`。**cpp-httplib 只负责搬运字节，不关心内容格式。**
2. **网关只做三件事：反序列化 → 鉴权 → 转发，不含业务逻辑。** 鉴权那步：从 body 取 `session_id` → 去 Redis 查 `user_id` → 查不到直接拒绝 → `req.set_user_id(*uid)` 覆盖。**登录态校验统一收口在网关。**
3. **`err_response` lambda**：每个 Handler 开头定义一个闭包捕获 `response`，任何一步失败就调它填错误响应并 `return` —— 统一错误出口。
4. **HTTP 与 WebSocket 协作**：像 `FriendAdd`（line 579），HTTP 拿到子服务结果后，如果成功且被申请人在线，就通过 `_connections` 找到对方的 **WebSocket 长连接主动 push 通知**。

### 面试话术：

▎ "网关是系统统一入口，做**协议转换（HTTP→RPC）、身份鉴权、请求路由、负载均衡**。每个 HTTP handler 都是三段式：`ParseFromString` 反序列化 protobuf body → 用 session_id 查 Redis 鉴权并覆盖 user_id → 通过服务发现选一条 brpc 信道转发给子服务 → `SerializeAsString` 把响应塞回 HTTP body。网关本身不含任何业务逻辑。"

---
## 四、面试可能问到的（延伸）

- **Q：为什么要有网关？**（高频）→ ①客户端只需对接**一个地址**，不用感知后端有多少微服务；②鉴权、限流等**横切逻辑统一收口**，不用每个子服务重复实现；③后端服务可自由伸缩，**对客户端透明**。
- **Q：HTTP 和 WebSocket 在网关里分别负责什么？** → HTTP 是"请求-响应"半双工，适合客户端主动发起的操作；服务器要**主动推送**时 HTTP 做不到，所以用 WebSocket 长连接。两者在网关一个进程里**分线程并存**。
- **Q：`listen` 是阻塞的，项目怎么处理？** → 放进单独的 `std::thread` 并 `detach`，主线程留给 WebSocket 的事件循环 `run()`。
- **Q：请求正文为什么用 protobuf 不用 JSON？** → 体积小、快、强类型 schema，且后端子服务用 brpc + protobuf，网关**直接透传结构体最省事**，避免 JSON↔protobuf 的多余转换。
- **Q：`std::bind` 那两个占位符是什么？** → 成员函数有隐含 this，`std::bind(&Class::Fn, this, _1, _2)` 把 this 绑进去，`_1`/`_2` 是延迟到调用时才传入的 Request 和 Response。

---
## 小结 / 自测

1. cpp-httplib 的三个核心类型？→ Request / Response / Server。
2. Handler 签名？→ `void(const Request&, Response&)`。
3. `listen` 有什么特点？→ 阻塞，必须放独立线程。
4. 网关 handler 的三段式？→ 反序列化 → 鉴权+转发RPC → 序列化响应。
5. body 里装的是什么？→ protobuf 二进制，不是 JSON。
6. 为什么要网关？→ 协议转换 + 安全边界 + 服务解耦。
7. HTTP 和 WS 怎么分工？→ HTTP 请求响应、WS 主动推送，同进程分线程。

---
---

# 📌 本次 Session 我问过的问题（复习用，只列要点）

### Q1. `ParseFromString` 是哪来的？是老师写的吗？是从 JSON 加载吗？

**来源：protoc 自动生成 + protobuf 库基类，不是老师写的。**
```
proto/user.proto (老师写的 .proto 定义)
      │  protoc 编译器生成
      ▼
user.pb.h / user.pb.cc  (自动生成，class UserRegisterReq)   ← 不在仓库里，编译时生成
      │  继承自
      ▼
google::protobuf::MessageLite  (protobuf 库自带基类)
      └── bool ParseFromString(const std::string& data);   ← 就在这里
```
老师**只写了 schema**（`message UserRegisterReq { ... }`），`ParseFromString` / `SerializeAsString` 是所有 protobuf 消息**白拿的基类方法**。

**⚠️ 关键纠正：它解析的不是 JSON，是 protobuf 的二进制 wire format。**

| | 你以为的 | 实际的 |
|---|---|---|
| body 内容 | `{"nickname":"tom",...}` 文本 | 一串**二进制字节**，如 `0x12 0x03 t o m ...`（字段号+类型+值） |
| 解析函数 | JSON parser | 按 protobuf wire format 解码 |

名字里的 `String` 只指"以 `std::string` 装的**字节容器**"，不代表内容是人类可读文本。

### Q2. 用户是用 httplib 连 gateway 的，那 request 怎么会是 protobuf 二进制？

**核心认知：HTTP 和 protobuf 在不同层，不冲突。**
```
┌──────────────────────────────────────────┐
│  应用数据   ← protobuf 负责（body 里装什么）  │
├──────────────────────────────────────────┤
│  HTTP 协议  ← httplib 负责（怎么把 body 送过去）│
├──────────────────────────────────────────┤
│  TCP        ← 操作系统负责（可靠字节流）        │
└──────────────────────────────────────────┘
```
- **HTTP 是"运输协议"**，它规定请求行/头/空行/请求体的格式，但**根本不管 body 里装什么**——JSON、protobuf、图片对 HTTP 都只是"一段字节"。
- **protobuf 决定 body 里装什么内容、怎么编码。**

**客户端侧发送流程：**
```cpp
UserRegisterReq req;                          // 和 gateway 同一份 user.proto 生成
req.set_nickname("tom");
std::string body = req.SerializeAsString();   // ① 对象 → 二进制，装进 std::string
httplib::Client cli("gateway_host", 9000);
cli.Post("/service/user/username_register",   // ② 走 HTTP 运输
         body, "application/x-protbuf");      //    声明"我是 protobuf"
```
**双方能对上的根本原因**：共享同一份 `.proto`，wire format **平台/语言无关**，字段号（`nickname = 2`）就是约定好的暗号。
**body 凭什么能装二进制**：C++ 的 `std::string` 本质是**字节容器**，能装任意字节（包括 `\0`），httplib 按 `Content-Length` 原样搬运，不解读不改动。

### Q3. 客户端既然有 proto 定义，为什么不直接用 brpc 调内部服务？为什么要网关？

**核心答案：客户端在"信任边界"之外，而 brpc 是只适合内网的重型框架。**

1. **技术上够不着**：brpc 需要 **etcd 服务发现**才能找到节点，让客户端直连等于把 **etcd 地址和内部所有微服务 IP 暴露给公网**；而且 brpc 是**重型 C++ 框架**，浏览器(JS)/App(Java/Swift) 根本集成不了。**HTTP 是万能的**——任何语言、任何平台、穿透防火墙都没问题。
2. **安全上不能**：客户端是**不可信外部实体**。直连就等于**任何人都能绕过鉴权**直接调内部接口。鉴权必须**统一收口**在网关做一次，否则每个子服务都要重复实现一遍。
3. **解耦**：客户端只对接网关一个地址，后端拆分/合并/扩容**对客户端完全透明**。
4. **本项目的硬性理由**：网关还**持有所有客户端的 WebSocket 长连接**（`_connections`）负责主动推送——各后端微服务是**无状态**的、不持有客户端连接。

```
       公网 / 不可信                    │        内网 / 可信
  客户端 ──HTTP(万能,protobuf body)──► 网关 ──brpc(+etcd服务发现)──► user服务
  (浏览器/App)                          │  ├─ 鉴权(Redis session)      friend服务
  客户端 ◄──WebSocket(主动推送)────────┤  └─ WS连接管理/推送          message服务
                              ★ 信任边界在这条线上 ★
```

### Q4. HTTP handler 和 brpc impl 都是"req/rep + 回调"，为什么入站不用 brpc？

**先纠正概念混淆：brpc 是"框架"，HTTP 是"协议"，不是一个层面的东西。** brpc 自己能说好几种协议——默认 `baidu_std` 二进制协议，但**它也能当 HTTP server 用**。所以"用 brpc 还是用 HTTP"这个对立本身不成立。

**问题一：客户端"用 brpc 连进来"指什么？** 如果指客户端说 brpc 原生协议（baidu_std），那客户端必须**自己是一个 brpc 客户端**、链进 brpc 这套 C++ 库——浏览器和手机 App **做不到**。→ **决定入站必须是 HTTP/WebSocket 的不是性能，而是"谁能连上你"。**

**问题二：那把 gateway 做成"提供 HTTP 服务的 brpc::Server"不行吗？技术上行。** 所以要诚实回答"为什么这个项目没这么做"：

1. **gateway 本质不是"RPC 服务"，是"自定义网络接入进程"** —— 它同时要跑 websocketpp 长连接 + HTTP，是混合 I/O 的边缘节点。cpp-httplib 头文件、独立、极简，能干净地和 websocketpp 各占一个线程共存。
2. **brpc 的 HTTP service 是"URL → protobuf method"映射，路由不自由**；cpp-httplib 是**纯字符串路由**，想加什么路径就加什么。网关要挂 20 多条任意 REST 路径，cpp-httplib 更直接。
3. **解耦：公网边缘不该和内网 RPC 框架绑死。** 入站 cpp-httplib、出站 brpc，两层解耦；内部换 RPC 框架，公网接入层一行不用动。

▎ **面试话术**："在编程模型上它们确实同构。区别不在编程模型，在**角色和触达能力**：入站要'任何客户端都能连'+'扛 WebSocket 长连接'+'当鉴权边缘'，所以选通用轻量独立的 cpp-httplib；出站要'高性能+服务发现+负载均衡'，所以选 RPC 框架 brpc。同一个网关用两套东西，是因为它一只脚在公网、一只脚在内网。**补充一句：brpc 其实也支持 HTTP，理论上能统一掉，这个项目选 cpp-httplib 更多是工程取舍。**"
