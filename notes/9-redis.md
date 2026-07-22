# Redis —— 内存 KV 存储 / 会话与状态管理

---
## 一、逻辑设计（面试怎么答）

### Redis 是什么？项目为什么用它？

- **Redis = 基于内存的高性能 KV 数据库**，单线程处理命令（6.0 后网络 I/O 多线程），数据结构丰富，支持持久化。
- **⚠️ 关键认知：这个项目里 Redis 不是当"缓存"用的，是当"会话存储"用的。** 它存的不是 MySQL 数据的副本，而是**只存在于 Redis 里的临时状态**（登录会话、在线状态、验证码）。

### 面试话术：

▎ "Redis 在项目里承担三类**短生命周期状态**的存储：登录会话（ssid→uid）、用户登录状态（用于单点登录互踢）、短信验证码（带 5 分钟 TTL）。这些数据的特点是**读写极频繁、可容忍丢失、有时效性**——放 MySQL 每次请求都要一次磁盘查询，网关每个接口都要鉴权，扛不住；放进程内存又没法在多个网关实例间共享。Redis 正好满足'快 + 跨进程共享 + 支持过期'三个需求。"

### ★ 为什么会话必须放 Redis 而不是进程内存？（高频追问）

网关是**可水平扩容的多实例**。如果 session 存在网关进程的内存里：
- 用户第一次请求打到网关A、登录态存在A的内存；
- 第二次请求被负载均衡打到网关B → B 查不到 → 用户莫名其妙被登出。

**Redis 是所有网关实例共享的外部存储**，这样任何一个网关实例都能认出同一个用户 → **网关本身保持无状态，才能随意扩缩容**。

### Redis 五种基本数据结构（面试常识题）

| 类型 | 说明 | 典型场景 |
|---|---|---|
| **String** | 最简单的 KV | **本项目只用了这一种** |
| Hash | 字段-值的散列 | 存对象 |
| List | 有序可重复列表 | 消息队列、时间线 |
| Set | 无序不重复集合 | 好友集合、去重 |
| ZSet | 带分数的有序集合 | 排行榜 |

> 课件明确写了："聊天室项目中**只涉及到了字符串键值对的操作**"。

---
## 二、语法/技术点（只挑关键）

### ★ 1. redis-plus-plus（redis++）—— 项目用的 C++ 客户端

- **底层依赖 hiredis**（官方 C 客户端），redis++ 在其上封装了 C++ 接口。
- 编译链接：`-lredis++ -lhiredis`
- 安装顺序：先 hiredis，再 cmake 编译 redis++。

### ★ 2. 连接配置 `ConnectionOptions`

```cpp
sw::redis::ConnectionOptions opts;
opts.host       = host;        // Redis 服务器地址
opts.port       = port;        // 默认 6379
opts.db         = db;          // 库编号（0~15）
opts.keep_alive = keep_alive;  // TCP 保活
auto client = std::make_shared<sw::redis::Redis>(opts);
```
> 对比 ODB 的 `ODBFactory::create(7个位置参数)`——**redis++ 提供的是"参数对象(Parameter Object)"式接口**，具名赋值不会传错顺序，这是更好的 API 设计。

### ★ 3. 核心 API（只需记这几个）

```cpp
client->set(key, value);                              // 设置
client->set(key, value, std::chrono::milliseconds(t)); // ★ 带过期时间
client->get(key);      // 返回 sw::redis::OptionalString
client->del(key);      // 删除
client->exists(key);   // 是否存在
```

### ★ 4. `OptionalString` = `std::optional<std::string>`

```cpp
auto uid = _redis_session->uid(ssid);
if (!uid) { /* key 不存在 */ }
req.set_user_id(*uid);        // ★ 解引用才拿到值
```
**为什么用 optional 而不是返回空串？** 因为要区分"**key 不存在**"和"**key 存在但值是空串**"。项目的 `Status` 类正好把 uid 的值存成 `""`，如果用空串表示"不存在"就彻底歧义了。

> **注意项目里两种 API 风格并存**：`data_redis.hpp` 用 `optional` 返回值；`connection.hpp` 的 `client(conn, uid, ssid)` 用**输出型参数 + bool 返回**。前者更现代，后者是传统 C++ 风格。

### ★ 5. 服务器配置（部署时的坑）

`/etc/redis/redis.conf`：
```
bind 0.0.0.0        # 默认只绑 127.0.0.1，别的机器连不上
protected-mode no   # 保护模式关掉，否则拒绝外部连接
```

---
## 三、项目使用（`common/data_redis.hpp` —— 只有 75 行）

一个工厂 + **三个业务封装类**，每个类就是一种 key 的语义：

### `RedisClientFactory` —— 和 ODBFactory / ESClientFactory 同款套路

```cpp
class RedisClientFactory {
public:
    static std::shared_ptr<sw::redis::Redis> create(host, port, db, keep_alive) {
        sw::redis::ConnectionOptions opts;
        opts.host = host; opts.port = port; opts.db = db; opts.keep_alive = keep_alive;
        return std::make_shared<sw::redis::Redis>(opts);
    }
};
```
配合 gflags：`-redis_host=10.0.0.235 -redis_port=6379 -redis_db=0 -redis_keep_alive=true`

> ⚠️ **诚实点**：`sw::redis::Redis` 没有任何父类，返回类型 = 创建类型，**这里根本没有多态**。它真正做的只是"把散装参数打包成 ConnectionOptions"，叫 Factory 是**团队命名习惯**（所有外部依赖统一 `XxxFactory::create`），不是设计模式。

### 三个业务类

| 类 | key → value | 语义 | TTL |
|---|---|---|---|
| **`Session`** | `ssid` → `uid` | 登录会话：凭证换身份 | ❌ 无 |
| **`Status`** | `uid` → `""` | 登录状态：key 存在即"已登录" | ❌ 无 |
| **`Codes`** | `code_id` → `验证码` | 短信验证码 | ✅ **5 分钟** |

```cpp
class Session {   // ssid → uid
    void append(ssid, uid) { _redis_client->set(ssid, uid); }
    void remove(ssid)      { _redis_client->del(ssid); }
    sw::redis::OptionalString uid(ssid) { return _redis_client->get(ssid); }
};
class Status {    // uid → ""，只用"存在与否"表达状态
    void append(uid) { _redis_client->set(uid, ""); }
    void remove(uid) { _redis_client->del(uid); }
    bool exists(uid) { auto res = _redis_client->get(uid); if (res) return true; return false; }
};
class Codes {     // code_id → code，带过期
    void append(cid, code, const std::chrono::milliseconds &t = std::chrono::milliseconds(300000)) {
        _redis_client->set(cid, code, t);   // ★ 默认 5 分钟自动过期
    }
};
```

### ★ 三条完整业务链路（面试骨架）

**① 登录时写入**（`user_server.hpp:136-145`）
```cpp
if (_redis_status->exists(uid)) { return err("用户已在其他地方登录"); }  // ★ 单点登录互踢
std::string ssid = uuid();
_redis_session->append(ssid, uid);   // 会话：ssid → uid
_redis_status->append(uid);          // 状态：标记该用户已登录
// 把 ssid 返回给客户端
```

**② 每个 HTTP 请求鉴权**（`gateway_server.hpp` 20+ 个 handler 全都有）
```cpp
std::string ssid = req.session_id();
auto uid = _redis_session->uid(ssid);          // ← 每个接口都查一次 Redis
if (!uid) return err_response("获取登录会话关联用户信息失败！");
req.set_user_id(*uid);                          // ★★ 安全基石：强制覆盖客户端传的 user_id
```

**③ WebSocket 断开时清理**（`gateway_server.hpp:128-145`）
```cpp
_connections->client(conn, uid, ssid);   // 反查这条连接属于谁
_redis_session->remove(ssid);            // 删会话
_redis_status->remove(uid);              // 删登录状态
_connections->remove(conn);
```

### 面试话术：

▎ "登录成功后服务端生成一个 UUID 作为 ssid，Redis 里存 `ssid→uid`，把 ssid 返回给客户端。之后客户端每个请求带 ssid，网关用它查 Redis 换出 uid，再 `set_user_id` 塞进 RPC 请求转发给内部微服务。**认证收敛在网关，内部服务无条件信任 user_id 字段**。同时用 `uid→""` 这个 Status key 做单点登录：登录时先检查 key 存在就拒绝，实现互踢。验证码用带 TTL 的 key，5 分钟自动过期，不用写清理逻辑。"

---
## 四、面试可能问到的（延伸）

- **Q：Redis 为什么快？** → ①纯**内存**操作；②**单线程**处理命令，无锁无上下文切换；③**I/O 多路复用**（epoll）；④自研高效数据结构和紧凑编码。
- **Q：Redis 持久化两种方式？** → **RDB**（定时快照，文件小、恢复快，但可能丢最后一段数据）和 **AOF**（追加写命令日志，丢数据少但文件大、恢复慢）。生产常两者混用。**本项目的数据丢了只是要求用户重新登录，所以不依赖持久化。**
- **Q：Redis 和 Memcached 区别？** → Redis 数据结构丰富、支持持久化、支持主从/集群；Memcached 只有 KV、纯缓存、不持久化。
- **Q：为什么验证码有 TTL 而会话没有？**（好问题）→ 验证码天然有时效性，TTL 让 Redis 自动清理。会话**依赖 WebSocket 的 `onClose` 显式删除**——**这是个设计缺陷**，见下方"⚠️ 缺陷"。

### ⚠️ 项目的两个缺陷（诚实作答加分项）

**1. Session / Status 没有 TTL —— 会产生"僵尸登录态"**
如果**网关进程崩溃**，`onClose` 回调根本不会执行 → Redis 里的 `ssid` 和 `uid` 状态 key **永远留着**。后果：
- 用户下次登录时 `_redis_status->exists(uid)` 返回 true → 提示"**用户已在其他地方登录**" → **该账号被永久锁死**，除非人工去 Redis 删 key。
- 正确做法：给 session/status **加一个 TTL**（比如 7 天），并在每次鉴权成功时**续期**；或者用 Redis 的 keyspace notification 做兜底清理。

**2. 三类 key 挤在同一个 db、没有命名空间前缀**
`ssid`、`uid`、`code_id` 都是 `uuid()` 生成的同构字符串，全塞在 db=0。虽然 UUID 碰撞概率低，但**运维上无法区分一个 key 属于哪类业务**，也没法按类型批量清理。正确做法：`session:{ssid}`、`status:{uid}`、`code:{cid}` 加前缀。

---
## 小结 / 自测

1. 项目里 Redis 是缓存吗？→ **不是**，是会话/状态存储。
2. 为什么会话不能存进程内存？→ 网关多实例，必须共享；网关要保持无状态才能扩容。
3. 三个业务类分别存什么？→ Session(ssid→uid)、Status(uid→"")、Codes(cid→code, TTL 5min)。
4. `OptionalString` 为什么必要？→ 区分"key 不存在"和"值是空串"。
5. 单点登录怎么实现？→ 登录前查 Status key 是否存在。
6. 安全基石是哪一行？→ `req.set_user_id(*uid)`，强制覆盖客户端传的 user_id。
7. 项目的最大缺陷？→ session/status 无 TTL，网关崩溃会留下僵尸登录态锁死账号。

---
---

# 📌 本次 Session 我问过的问题（复习用，只列要点）

### Q1. `_connections->client(conn, uid, ssid)` 这行是什么意思？

- **`_connections`** 是 `Connection::ptr`（`gateway_server.hpp:1339` 声明，`:75` 创建），即 `connection.hpp` 里那个**长连接管理器**。
- **`client`** 是一个**名词命名的 getter**：`bool client(const connection_ptr &conn, std::string &uid, std::string &ssid)`。
- **它做的是反向查找**：拿一条 WebSocket 连接，去 `_conn_clients` 表里查出这条连接属于哪个用户（uid + ssid）。

**为什么需要这个反向映射？** 因为 websocketpp 回调里只给你 `connection_hdl`——库只知道"连接"，**不知道业务身份**。而 `onClose` 必须知道 uid/ssid 才能去 Redis 清理登录态。

**API 风格**：用的是**输出型参数（out-param）+ bool 返回**——查到就填进两个引用参数返回 true，查不到打日志返回 false。
更现代的写法是返回 `std::optional<Client>`（`data_redis.hpp` 正是这种风格）。**项目里两种风格并存**，面试可以点出来。

### Q2. ssid 和 uid 分别长什么样？ssid 比 uid 复杂吗？

**⚠️ 结论可能反直觉：它们结构完全相同、熵完全相同。** 两者都来自 `common/utils.hpp` 里**同一个** `uuid()` 函数：

```cpp
std::string uuid() {
    std::random_device rd;
    std::mt19937 generator(rd());                       // ★ PRNG，不是 CSPRNG
    std::uniform_int_distribution<int> distribution(0,255);
    std::stringstream ss;
    for (int i = 0; i < 6; i++) {                       // 6 字节 = 12 位十六进制
        if (i == 2) ss << "-";
        ss << std::setw(2) << std::setfill('0') << std::hex << distribution(generator);
    }
    ss << "-";
    static std::atomic<short> idx(0);                   // 2 字节静态计数器
    short tmp = idx.fetch_add(1);
    ss << std::setw(4) << std::setfill('0') << std::hex << tmp;
    return ss.str();
}
```
**格式：`4位-8位-4位`，共 16 个十六进制字符 + 3 个短横 = 19 字符**，例如 `a3f9-1c2b7e04-0007`。
- 前 12 位十六进制 = **48 位真随机**
- 后 4 位十六进制 = **进程内自增计数器**（不提供随机性，只保证同进程内不重复）

> **我之前说错过一句**："不让客户端传 uid 是因为 uid 可预测、可伪造"——**这个理由对本项目不成立**，因为 uid 和 ssid 熵完全一样。

**正确的理由是「公开标识符 vs 私密凭证」：**

| | uid | ssid |
|---|---|---|
| 是否对外公开 | ✅ **故意公开**——搜索结果、好友列表、消息发送者里到处都是 | ❌ 只有本人持有 |
| 角色 | **标识（Identification）**：你是谁 | **认证（Authentication）**：证明你是你 |
| 可否撤销 | ❌ 终身不变 | ✅ **服务端 `del` 一下就强制下线** |
| 生命周期 | 永久 | 一次登录 |

**核心一句话**：uid 是"名字"，ssid 是"钥匙"。名字人人都知道，所以不能拿名字当凭证。**任何一个用户都能从好友列表里看到别人的 uid**，如果客户端传 uid 就能被认作那个人，那等于人人可冒充。

**安全基石**是网关那一行 `req.set_user_id(*uid)`：**客户端自己填的 user_id 字段永远被服务端覆盖掉**。

### Q3. 之前哪个组件用了 uuid 但只取了 12 位？

**查证结论：不是任何课件里的内容。** 我用 `pdftotext` 扫了 `material/` 下全部 10 个 PDF，**"uuid" 零命中**。

你记的"12"来自 **`common/utils.hpp:18` 的注释**：
```cpp
// 1. 生成6个0~255之间的随机数字(1字节-转换为16进制字符)--生成12位16进制字符
```
即 `uuid()` 里**随机部分正好是 12 位十六进制**（后面还有 4 位是计数器）。同一段代码在 `training/file_server_demo/mini_file_server.cc:15` 原样复制了一份。

### Q4. `mt19937` 有什么安全问题？（延伸，面试加分）

`std::mt19937` 是**伪随机数生成器（PRNG）不是密码学安全的（CSPRNG）**：
- 观察到足够多的输出后**可以反推内部状态**，从而预测后续所有输出；
- `rd()` 只提供 **32 位种子**，理论上可暴力枚举。

生产环境生成会话令牌应该用 `/dev/urandom` 或 OpenSSL 的 `RAND_bytes()`。**本项目 48 位随机 + 短生命周期，实际风险不高，但这是面试可以主动点出的深度。**
