# websocketpp —— WebSocket 长连接与服务端推送

---
## 一、逻辑设计（面试怎么答）

### WebSocket 是什么？解决什么问题？

- HTTP 是"一问一答"、服务器只能**被动响应**；但 IM 里服务器要**主动推**消息给客户端（别人加你好友、来新消息）。
- HTTP 想做推送只能靠**轮询**（客户端不停问"有没有新消息"），成本高、不实时。
- **WebSocket 就是为"服务器主动推送 + 全双工长连接"而生的协议。**

### 和上一课 HTTP 的互补关系（项目架构的关键认知）

| | HTTP | WebSocket |
|---|---|---|
| 通信模式 | 一问一答，客户端发起 | **全双工**，双方都能主动发 |
| 连接 | 短连接（一次请求一断） | **长连接**（一直保持） |
| 谁能主动 | 只有客户端 | 客户端和服务器**都能** |
| 项目里干啥 | 登录/发消息/搜索等请求响应 | **服务器推通知给在线客户端** |

### ★ 协议原理（面试高频，必答）

**WebSocket 本质是基于 TCP 的协议，靠一次 HTTP"握手升级"建立：**
```
1. TCP 三次握手
2. 客户端发一个特殊的 HTTP 请求：
      Connection: Upgrade
      Upgrade: websocket
      Sec-WebSocket-Key: xxx      ← 客户端的"钥匙"
3. 服务器回 101 Switching Protocols：
      Sec-WebSocket-Accept: yyy   ← 用 Key 算出来的应答，证明支持 WS
4. 升级完成，之后走 WebSocket 帧格式，全双工通信
```

**记住这三点就够答面试：** ① 基于 **TCP**；② 借一次 HTTP 请求完成"协议升级"，状态码 **101**；③ 升级后**不再是 HTTP**，走 WebSocket 自己的**帧格式**。

> 这也解释了**为什么 gateway 能同时开 HTTP 和 WS**——WebSocket 起手就是个 HTTP 请求，websocketpp 天然同时支持两者。

### 面试话术：

▎ "HTTP 是半双工、短连接、只能客户端发起；WebSocket 是全双工、长连接，服务器能主动推。IM 需要服务器实时推通知（新消息、好友申请），HTTP 只能靠轮询、又慢又费，所以用 WebSocket。项目里 HTTP 管请求响应，WS 管服务端推送，两者在同一个网关进程里互补。"

---
## 二、语法/技术点（只挑关键）

### ★ 1. 服务器类型定义与两种句柄

```cpp
typedef websocketpp::server<websocketpp::config::asio> server_t;  // 不带 TLS 的 WS 服务器
// 三个关键类型：
//   server_t::connection_hdl  —— 连接的"弱句柄"(weak_ptr)，标识一个连接
//   server_t::connection_ptr  —— 连接的"强指针"(shared_ptr)，能真正操作连接(send/close)
//   server_t::message_ptr     —— 收到的消息
```

**为什么有 hdl 和 conn 两个东西（面试易考）：** `connection_hdl` 是 **`weak_ptr`**，库回调时给你的是它（轻量、不延长生命周期）；要真正操作连接（send/close）得用 **`get_con_from_hdl`** 换成 **`connection_ptr`（`shared_ptr`）**。

### ★ 2. 四个事件回调（务必能背）

websocketpp 是**事件驱动**的：你不主动收发，而是**注册回调**，库在事件发生时回调你。

```cpp
server.set_open_handler(...);    // 握手成功、连接建立   void(connection_hdl)
server.set_close_handler(...);   // 连接断开             void(connection_hdl)
server.set_message_handler(...); // 收到消息             void(connection_hdl, message_ptr)
server.set_http_handler(...);    // 收到普通 HTTP 请求    void(connection_hdl)
```

### ★ 3. 启动骨架（标准写法，顺序不能乱）

```cpp
server_t server;
server.set_access_channels(websocketpp::log::alevel::none); // 关掉库自带日志
server.init_asio();                    // ★ 初始化底层 asio 调度器
server.set_open_handler(...);          // 注册回调
server.set_message_handler(...);
server.set_reuse_addr(true);           // 地址重用，重启不用等 TIME_WAIT
server.listen(port);                   // 监听端口
server.start_accept();                 // 开始 accept 连接
server.run();                          // ★ 启动事件循环(阻塞)
```

### ★ 4. 关键操作接口

```cpp
conn->send(payload, websocketpp::frame::opcode::binary);  // 主动发数据（推送）
server.close(hdl, code, reason);                          // 关连接
server.get_con_from_hdl(hdl);   // hdl(弱句柄) → connection_ptr(强指针)
server.set_timer(ms, callback); // 定时器（项目用它做心跳保活）
```

---
## 三、项目使用（连接管理 + 身份绑定 + 推送）

项目里 WebSocket 用途非常聚焦：**维护"用户 ↔ 长连接"的映射，以便服务器随时找到某个在线用户并推消息。**

### 1. 四个回调各自干什么（`gateway_server.hpp`）

**`onMessage`（line 154）—— 身份认证，最关键**
WebSocket 连上后客户端发的**第一条消息**是认证请求（带 `session_id`）：
```cpp
ClientAuthenticationReq request;
request.ParseFromString(msg->get_payload());            // 反序列化第一条消息
auto uid = _redis_session->uid(request.session_id());   // ssid → uid
if (!uid) { _ws_server.close(...); return; }            // 认证失败，踢掉
_connections->insert(conn, *uid, ssid);                 // ★ 建立 用户↔连接 映射
keepAlive(conn);                                        // 启动心跳
```
> **注意：WebSocket 本身不做业务，只做"认证 + 登记连接"。真正的业务消息还是走 HTTP。**

**`onClose`（line 128）—— 清理**
```cpp
_connections->client(conn, uid, ssid);  // 反查：连接 → 用户
_redis_session->remove(ssid);           // 清 Redis 登录会话
_redis_status->remove(uid);             // 清 Redis 登录状态
_connections->remove(conn);             // 清内存映射
```

**`onOpen`（line 125）** —— 仅打日志。因为此刻**还不知道是谁**（还没认证）。

**`keepAlive`（line 146）—— 心跳保活**
```cpp
conn->ping("");
_ws_server.set_timer(60000, std::bind(&GatewayServer::keepAlive, this, conn));
```
每 60 秒发一个 ping，探测连接是否还活着，防止 NAT/防火墙掐掉空闲长连接。

### 2. ★ `Connection` 连接管理器（`connection.hpp`）—— 面试重点

核心是**两张互查的哈希表（双向映射）**：
```cpp
struct Client { std::string uid; std::string ssid; };
std::unordered_map<std::string, connection_ptr> _uid_connections;  // uid → 连接（推送时用）
std::unordered_map<connection_ptr, Client>      _conn_clients;     // 连接 → uid/ssid（断开时用）
std::mutex _mutex;   // ★ 加锁
```

- **为什么要两张表？** 两个方向都要查：推送时"给 uid=X 的人发" → 用第一张；连接断开时"这条连接是谁" → 用第二张。**用空间换双向 O(1) 查找。**
- **为什么要加锁（必考）？** websocketpp 是**多线程**的（asio 线程池），多个连接的回调可能**并发读写**这两张表，`std::mutex` 保证线程安全。

### 3. ★ 推送的完整闭环（HTTP + WS 配合，架构最漂亮的地方）

以"A 加 B 好友"为例（`FriendAdd` line 617）：
```cpp
// HTTP handler 里，好友服务处理成功后：
auto conn = _connections->connection(req.respondent_id());  // ① 按被申请人 uid 找 WS 连接
if (rsp.success() && conn) {
    NotifyMessage notify;
    notify.set_notify_type(NotifyType::FRIEND_ADD_APPLY_NOTIFY);
    // ...填充通知内容...
    conn->send(notify.SerializeAsString(),                  // ② 通过 WS 主动推给 B
        websocketpp::frame::opcode::value::binary);
}
```
**请求走 HTTP 进来，处理完通过 WebSocket 把结果实时推给"另一个"在线用户。** 推送点分布在 `gateway_server.hpp:617, 680, 683, 760, 956, 1311`。

### 面试话术：

▎ "客户端连上后**第一条消息做身份认证**，用 session_id 去 Redis 换 user_id，然后在内存里维护 `uid→连接` 和 `连接→uid` **两张哈希表**。推送时按 uid 查第一张表拿到连接直接 send；断开时按连接查第二张表知道该清理谁。两张表是为了双向 O(1) 查找，并用互斥锁保证多线程安全。"

---
## 四、面试可能问到的（延伸）

- **Q：WebSocket 建立连接的过程？为什么状态码是 101？** → TCP 三次握手 → 客户端发带 `Upgrade: websocket` 和 `Sec-WebSocket-Key` 的 HTTP 请求 → 服务器回 `101 Switching Protocols` 和 `Sec-WebSocket-Accept` → 之后走 WebSocket 帧格式。**101 = 协议切换**。
- **Q：长连接怎么保活？为什么要心跳？** → 用 **ping/pong 帧（opcode 0x9/0xA）**。空闲 TCP 长连接可能被 NAT 网关、防火墙、负载均衡因超时**静默断开**，服务端还以为连着；定时 ping 既能探活又能维持中间设备的连接表项。项目用 `set_timer` 每 60 秒 ping 一次。
- **Q：`connection_hdl` 和 `connection_ptr` 什么区别？** → hdl 是 `weak_ptr`，库回调时传给你，轻量、不影响生命周期；要 send/close 得用 `get_con_from_hdl` 换成 `connection_ptr`(`shared_ptr`)。**项目里存进映射表的是 `connection_ptr`**，因为要主动持有并操作它。
- **Q：用户如果不在线，加好友通知怎么办？**（易被追问）→ 推送只对**在线用户**生效。离线用户查不到连接，通知不会实时送达——所以好友申请这类事件会**落库**（friend 服务存申请事件），用户下次登录时通过 HTTP 主动拉取（`GetPendingFriendEventList`）补上。**在线走推送、离线靠拉取**，结合保证不丢。
- **Q：帧里 opcode 有哪些？mask 是干嘛的？**（协议细节）→ opcode：`0x0` 延续帧、`0x1` 文本、`0x2` 二进制、`0x8` 关闭、`0x9` ping、`0xA` pong。mask 表示 payload 是否掩码编码——**客户端发给服务器的帧必须掩码**（防代理缓存污染等安全考虑），服务器发给客户端的不用。
- **Q：`onOpen` 里为什么什么都不做？** → 此时握手刚完成，**还没认证，不知道这条连接属于谁**，无法建立映射。身份绑定必须等第一条认证消息。

---
## 小结 / 自测

1. WebSocket 解决什么问题？→ 服务器主动推送 + 全双工长连接。
2. 握手过程？状态码？→ HTTP Upgrade 请求 → **101** Switching Protocols。
3. 四个回调是哪四个？→ open / close / message / http。
4. 启动顺序？→ `init_asio` → `set_*_handler` → `set_reuse_addr` → `listen` → `start_accept` → `run`。
5. hdl 和 conn 区别？→ weak_ptr vs shared_ptr，靠 `get_con_from_hdl` 转换。
6. 连接管理器为什么两张表？→ 双向 O(1) 查找（推送用 uid→conn，断开用 conn→uid）。
7. 为什么要加锁？→ asio 线程池并发回调。
8. 心跳干什么？→ ping/pong 探活 + 防 NAT/防火墙掐断。
9. 离线用户的通知怎么办？→ 落库，登录后主动拉取。

> **串起来记：** WebSocket = 借 HTTP 握手升级(101) → 建立 TCP 长连接 → 事件驱动四回调 → 首条消息认证并登记"uid↔连接"双向映射 → HTTP 处理业务后按 uid 找连接主动 push → 心跳保活 → 断开清理 → 离线用户靠登录后拉取兜底。

> 到这儿 gateway 的两条腿（**HTTP 入站 + WebSocket 推送**）就完整了：`cpp-httplib`(入站) + `websocketpp`(推送) + `brpc`(出站) + `Redis`(鉴权) + `etcd`(服务发现) 在同一个进程里协同。
