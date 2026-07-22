# brpc + protobuf —— 工业级 RPC 框架（全项目最重点）

---
## 一、逻辑设计（面试怎么答）

### brpc 是什么？RPC 解决什么问题？

- RPC = Remote Procedure Call（远程过程调用）。核心思想：让"调用远程服务器上的函数"像调用**本地函数**一样简单。
- 你想调用户服务的登录逻辑，本来要自己处理：建 socket、把参数序列化成字节流、发网络、等响应、反序列化……RPC 框架把这些全部藏起来，你只需要 `stub.UserLogin(&cntl, &req, &rsp, nullptr)`，就像调本地函数。
- brpc 是百度开源的工业级 C++ RPC 框架，性能极高，是这个项目微服务之间通信的**唯一方式**。

### 面试话术：

▎ "微服务之间需要跨进程、跨机器通信。我们用 brpc 做 RPC 框架，它让远程调用在代码上表现得像本地函数调用——底层的连接管理、序列化、网络收发都由框架处理。选 brpc 是因为它是 C++ 原生、性能高、有完善的中文文档，而且内置了负载均衡、超时重试等机制。"

### ★核心：一次 RPC 调用的完整链路（面试骨架，必须会画）

```
客户端                                              服务端
stub.UserLogin(req)  ──① 序列化(protobuf)──►  网络字节流
                     ──② 通过Channel发送 ───►  brpc::Server 收到
                                                ③ 反序列化成 req 对象
                                                ④ 调用 UserServiceImpl::UserLogin()
                                                ⑤ 填充 rsp
   rsp 对象  ◄──⑦ 反序列化◄── 网络字节流 ◄──⑥ 序列化 rsp
```
一句话：客户端把请求对象序列化→发送→服务端反序列化→执行业务→把结果序列化→回传→客户端反序列化。protobuf 负责①③⑥⑦（序列化），brpc 负责②的传输和调度。

### 三个角色（面试要能分清）

| 角色 | 是什么 | 谁用 |
|---|---|---|
| **.proto 文件** | 定义接口：有哪些方法、请求/响应长什么样 | 双方共享的"契约" |
| **Server + ServiceImpl** | 服务端：继承生成的 Service 基类，实现业务逻辑 | 服务提供方 |
| **Channel + Stub** | 客户端：Channel 是"连接"，Stub 是"本地代理" | 服务调用方 |

关键理解：.proto 用 protoc 编译后会**自动生成一堆 C++ 代码**——服务端的 `XxxService` 基类（你继承它写实现）和客户端的 `XxxService_Stub`（你直接用它发起调用）。双方基于同一个 proto 生成代码，所以接口天然一致。

### 同步 vs 异步调用（高频）

- **同步**：`stub.Echo(&cntl, &req, &rsp, nullptr)` 最后一个参数（done）传 NULL → 阻塞等响应回来才返回。写起来简单，**你项目全用这个**。
- **异步**：传一个回调对象 done → 调用立即返回，响应回来时框架自动调 `done->Run()` 处理。适合"不想阻塞、要并发发很多请求"的场景。
- 面试点：异步的难点是**生命周期管理**——response 和 cntl 必须 new 在堆上，在回调里用完再 delete（课件用 `unique_ptr` 自动删）。因为 `CallMethod` 返回不代表 RPC 结束，栈上对象会提前析构导致访问野内存。

---
## 二、语法/技术点（只挑关键）

### ★ 1. protobuf 三要素：message / service / rpc（最重要）

看项目真实的 user.proto：
```proto
syntax = "proto3";                  // 用 proto3 语法
package bite_im;                    // 命名空间
option cc_generic_services = true;  // ★关键：让 protoc 生成 RPC 服务代码

// message = 数据结构（请求/响应）
message UserLoginReq {
    string request_id = 1;      // "= 1" 是字段编号(tag)，不是值！
    string nickname = 2;
    string password = 3;
    optional string verify_code = 5;
}
message UserLoginRsp {
    string request_id = 1;
    bool success = 2;
    string errmsg = 3;
    string login_session_id = 4;
}
// service = RPC 接口集合
service UserService {
    rpc UserLogin(UserLoginReq) returns (UserLoginRsp);   // 定义一个远程方法
}
```

面试必考的三个点：
- **字段后的 `= 1` `= 2` 是"字段编号（tag）"，不是赋值。** 序列化时用编号标识字段，所以编号一旦上线就**不能改**——改了老数据就解析错乱。这是 protobuf 兼容性的核心。
- **`option cc_generic_services = true`**：告诉 protoc "不光生成数据结构，还要生成 RPC 服务的桩代码（Service 基类 + Stub）"。没这行就只有 message、没有 service。
- **`optional`**：字段可有可无。proto3 里普通字段都有默认值，optional 用来区分"没设置"和"设了默认值"。

### ★ 2. 为什么用 protobuf 序列化（对比 JSON，高频）

| | protobuf | JSON |
|---|---|---|
| 格式 | 二进制 | 文本 |
| 体积 | 小（字段用编号，无字段名） | 大（带字段名、括号引号） |
| 速度 | 快 | 慢（要解析文本） |
| 类型 | 强类型，编译期检查 | 弱类型 |
| 可读性 | 差（二进制） | 好（人能读） |

面试话术："protobuf 是二进制序列化，比 JSON 更小更快、强类型。它用字段编号代替字段名，所以报文体积小；跨语言时基于同一份 proto 生成各语言代码，保证一致。代价是二进制不可读、要工具查看。高性能内部服务通信用 protobuf，对外开放 API 才用 JSON。"

### ★ 3. 客户端三件套：Channel / Stub / Controller

```cpp
brpc::Channel channel;                        // ① 通信线路（一条到服务器的连接）
channel.Init("127.0.0.1:10003", &options);
example::UserService_Stub stub(&channel);     // ② 本地代理，方法名和 proto 一致
example::UserLoginReq req; req.set_nickname("猪妈妈");
example::UserLoginRsp rsp;
brpc::Controller cntl;                        // ③ 控制器：管超时/重试/错误信息
stub.UserLogin(&cntl, &req, &rsp, nullptr);   // 发起调用
if (cntl.Failed()) { ... cntl.ErrorText() }   // 检查是否失败
```
- Channel=连接，Stub=本地代理（帮你把本地调用变成网络请求），Controller=这次调用的"控制台"（设超时、查错误、拿 RPC 层信息）。
- 记忆：你不直接用 Channel 发请求，而是把 Channel 包进 Stub，通过 Stub 调用——Stub 才是那个"看起来像本地函数"的东西。

### ★ 4. 服务端的 Closure / ClosureGuard（RAII 又出现了）

```cpp
void UserLogin(cntl_base, req, rsp, done) {
    brpc::ClosureGuard done_guard(done);  // ★ RAII：函数结束自动 done->Run()
    // ... 业务逻辑，填充 rsp ...
}   // 函数退出，done_guard 析构 → 自动调 done->Run() 把响应发回客户端
```
- `done->Run()` 负责"序列化响应+发回客户端"，必须调用且只调一次。
- 手动调容易忘（尤其中途 return 时）。ClosureGuard 用 RAII——析构时自动调 `done->Run()`，无论从哪个分支 return 都不会漏。这和 etcd 那课的 RAII 是同一个思想。

---
## 三、项目使用（你老师的真封装 —— 重点）

课件说"RPC 调用封装的意义不大（不同服务 Stub 不同），我们只封装 Channel 的管理"。你项目 `channel.hpp` 就是干这个，**两层封装**：

### 第一层：ServiceChannel —— 管理"单个服务"的多个实例信道

```cpp
class ServiceChannel {
    void append(host) {        // 某实例上线：建一条 brpc::Channel 存起来
        auto channel = make_shared<brpc::Channel>();
        channel->Init(host, &options);
        _channels.push_back(channel);        // vector 存所有实例的信道
        _hosts[host] = channel;              // map 记录 host→信道，方便删除
    }
    void remove(host) { ... }   // 某实例下线：从 vector 和 map 里删掉
    ChannelPtr choose() {       // ★ RR 轮询选一条信道
        int idx = _index++ % _channels.size();
        return _channels[idx];
    }
};
```
这就是"**客户端负载均衡**"的落地：一个用户服务可能有 3 个实例，ServiceChannel 存着 3 条信道，`choose()` 用 `_index++ % size` 轮流返回一条 → 请求被均匀分给 3 个实例。

### 第二层：ServiceManager —— 管理"所有服务"

```cpp
class ServiceManager {
    unordered_map<string, ServiceChannel::ptr> _services;  // 服务名→该服务的信道管理器
    unordered_set<string> _follow_services;                // 我关心哪些服务

    void declared(name)  { _follow_services.insert(name); }  // 声明关心
    void onServiceOnline(instance, host)  { ... service->append(host); }  // etcd上线回调
    void onServiceOffline(instance, host) { ... service->remove(host); }  // etcd下线回调
    ChannelPtr choose(service_name) { return _services[service_name]->choose(); }  // 对外：取一条信道
};
```

### 两个设计亮点（面试讲这个）：

1. **declared 声明机制**：一个服务不需要调用所有其他服务。网关只关心它要调的那几个。`declared` 先声明"我关心 user_service"，`onServiceOnline` 里会先检查 `_follow_services`——**不关心的服务即使上线也不建连接，省资源**。
2. **线程安全**：`onServiceOnline`（etcd 后台线程调）和 `choose`（业务线程调）会**并发读写** `_channels/_services`，所以全程 `std::mutex` 加锁。这是并发考点。

### ★ 完整调用链（把 etcd + brpc 彻底串起来 —— 面试王炸）

```
【启动阶段】
Discovery 发现 user_service 实例上线
  → put_cb = ServiceManager::onServiceOnline("/service/user_service/instance-1", "10.0.0.235:10003")
  → 检查 _follow_services，是我关心的
  → ServiceChannel::append("10.0.0.235:10003")
  → brpc::Channel.Init(host)  建立一条到该实例的信道，存进 vector

【调用阶段】某个请求要调用户登录
  → channel = ServiceManager::choose("/service/user_service")   // RR 轮询选一条信道
  → UserService_Stub stub(channel.get())                        // 用信道构造 Stub
  → stub.UserLogin(&cntl, &req, &rsp, nullptr)                  // 发起真正的 RPC
  → 阻塞等响应 → rsp 拿到 login_session_id

【实例下线】某实例挂了
  → etcd 租约过期 → DELETE 事件 → del_cb = onServiceOffline
  → ServiceChannel::remove(host)  从 vector 删掉那条信道
  → 之后 choose() 不会再选到它
```

### 面试话术总结：

▎ "服务发现拿到实例地址后，我用两层封装管理 RPC 信道：ServiceChannel 管单个服务的多个实例信道，用 `_index++ % size` 做 RR 轮询实现客户端负载均衡；ServiceManager 管所有服务，并通过 declared 声明只关心的服务、避免为无关服务建连接。etcd 的上线/下线回调直接驱动信道的新增和删除。调用时通过服务名 choose 出一条信道构造 Stub，再发起 RPC。因为回调在 etcd 后台线程、调用在业务线程，共享数据全程用互斥锁保护。"

---
## 四、面试可能问到的（延伸）

- **Q：RPC 和 HTTP/REST 的区别？** → RPC 面向"方法调用"、通常二进制+长连接、性能高、多用于内部服务间；REST 面向"资源"、文本(JSON)+HTTP、通用易调试、多用于对外 API。你项目内部用 brpc(RPC)，对客户端用 HTTP/WebSocket(网关)。
- **Q：brpc 为什么性能高？** → 核心是 **bthread（M:N 协程/用户态线程）**——用少量系统线程调度大量 bthread，避免线程切换开销，能扛高并发。能说出"bthread、M:N"就很到位。
- **Q：客户端负载均衡 vs 服务端负载均衡？**（见下方 session Q6）
- **Q：protobuf 字段编号能改吗？删字段怎么办？** → 不能改已用的编号（破坏兼容）。删字段要保留其编号（标记 `reserved`），防止将来复用导致老数据解析错。这是版本兼容的关键。
- **Q：RPC 调用失败怎么处理？** → brpc 内置超时（timeout_ms）+ 重试（max_retry）。`cntl.Failed()` 判失败、`cntl.ErrorText()` 看原因。配合上层：某实例连不上，可以摘除信道、选别的实例。
- **Q：一条 Channel 是一个连接吗？** → 一个 Channel 对应一个 server 地址，内部维护连接（可连接池）。多个实例就是多个 Channel（你项目正是这样）。
- **Q：为什么请求里都有 request_id？** → 分布式链路追踪用。一个请求经过多个服务，靠 request_id 把日志串起来，方便排查。你看每个 proto 的 message 第一个字段都是 request_id。

---
## 小结 / 自测

1. RPC 解决什么问题？→ 让远程调用像本地函数一样。
2. 一次 RPC 的完整链路？→ 序列化→发送→反序列化→执行→序列化→回传→反序列化。
3. proto 里 `= 1` `= 2` 是什么？→ 字段编号（tag），不能改。
4. Channel / Stub / Controller 各是什么？→ 连接 / 本地代理 / 控制器。
5. ClosureGuard 干嘛？→ RAII 自动调 `done->Run()` 发响应。
6. 客户端负载均衡在哪实现？→ `ServiceChannel::choose()` 的 RR 轮询。
7. declared 有什么用？→ 只为关心的服务建连接，省资源。

> 这一课把前面全串起来了：gflags（配端口地址）→ spdlog（记日志）→ etcd（发现服务）→ brpc（真正调用）。到这里，微服务的"骨架"就完整了。后面的课（redis/mq/es/mysql）都是给具体业务服务加"血肉"。

---
---

# 📌 本次 Session 我问过的问题（复习用，只列要点）

### Q1. 为什么选 brpc 而不用 gRPC？
- **性能**：brpc bthread(M:N协程) + baidu_std 轻量二进制协议，比 gRPC 的 HTTP/2 更快更省。
- **运维**：brpc 自带内置 HTTP 监控页（QPS/P99/火焰图），gRPC 要自己接。
- **契合度**：我们服务发现(etcd)+负载均衡(RR)都是自研的，brpc 的 Channel 薄、好嵌入；gRPC 要适配它自己的 resolver/LB。
- **让步收尾**：gRPC 强在跨语言、云原生生态、HTTP/2 标准；但我们是**纯 C++ 内网**，用不上，还要为它性能开销买单。→ 一句话收尾"**技术选型看场景**"。
- 共同点：两者都用 protobuf 做 IDL + 序列化，区别在传输协议和运行时。

### Q2. icsearch 里的序列化 vs proto 序列化，区别？
- icsearch(`server/common/icsearch.hpp`)用的是 **jsoncpp**：`Json::Value ↔ JSON 文本字符串`（因为要塞进 HTTP body 发给 ES）。
- proto 序列化：message 对象 ↔ **二进制**字节流。
- 区别：JSON=文本/弱schema/大/慢/可读/对外；proto=二进制/强schema/小/快/不可读/对内。
- 本质：**看通信对端选格式** —— 对端是 ES/前端就 JSON，对端是自己服务就 proto。

### Q3. 同步 vs 异步 RPC 调用（从零）？
- **同步**：done 传 nullptr，线程**阻塞干等**结果，下一行直接拿 rsp，代码顺序写。**项目全用这个**。rsp/cntl 放栈上即可。
- **异步**：传 done 回调，`CallMethod` **立即返回**不阻塞，响应回来框架自动调回调。适合并发发大量请求。
- **异步核心坑=生命周期**：`CallMethod 返回 ≠ RPC 结束`，rsp/cntl **必须 new 在堆上**（栈上会提前析构→回调时访问野内存），回调里用完再 delete（unique_ptr 自动删）。

### Q4. proto 比 JSON 优势？为什么微服务间用 proto 不用 JSON？
- proto 优势：**类型安全、有IDL契约、体积小、快、自动生成代码、好演进**。
- 微服务间用 proto：①内网高频调用要**性能**；②多服务协作要**强类型契约**（改字段编译期就报错，避免线上对接错）。
- 我的洞察（被肯定）：stub 的 req/rsp 是 protoc 生成的**强类型对象**（`req.set_xxx()`/`rsp.xxx()`），JSON 纯文本给不了这种编程模型 → 从参数就看出必须是 proto。

### Q5. 为什么 ES 只支持 JSON，不支持 proto？
- ①proto 前提是**双方共享 .proto、结构编译期固定**；ES 是通用引擎、要存**未知/动态结构**文档(schema-free/dynamic mapping)，与 proto 强 schema 冲突。
- ②ES 定位就是 **RESTful HTTP + JSON** 服务，这是它的协议标准，用别人系统就得守别人规矩。
- ③ES 查询 DSL 是**深层嵌套、结构灵活**的表达式，JSON 自由结构天然匹配，proto 固定 message 表达不了。
- 记忆：proto=熟人暗号(要提前对好)，JSON=通用普通话(谁都懂)；ES 面向全世界只能说普通话。

### Q6. 客户端 LB vs 服务端 LB？
- 核心问题：**"选哪个实例"这个决定谁来做**。
- **客户端 LB（本项目）**：客户端自己拿实例清单(etcd)、自己 RR 选(`_index++ % size`)、**直连**目标。优点=少一跳/延迟低/无中心瓶颈；缺点=客户端逻辑重(要自己做发现+LB)。
- **服务端 LB（Nginx/ALB）**：客户端只认一个 LB 地址，LB 帮选帮转发。优点=客户端极简；缺点=多一跳/LB 可能成瓶颈单点。
- 记忆：客户端LB=自己拿通讯录打电话；服务端LB=打总机转接。
- 补充：内部东西向调用常用客户端LB；对外南北向入口常用服务端LB。
