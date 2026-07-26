# RabbitMQ / AMQP-CPP —— 消息队列 / 服务解耦

---
## 一、逻辑设计（面试怎么答）

### RabbitMQ 是什么？项目为什么用它？

- **RabbitMQ = 基于 AMQP 协议的消息中间件**，生产者把消息扔进队列、消费者从队列取，两端互不感知。
- **⚠️ 关键认知：这个项目里 MQ 是当"服务间解耦层"用的**，专门横在 `transmite`（消息转发服务，生产者）和 `message`（消息存储服务，消费者）之间。

### 面试话术：

▎ "用户发一条消息，`transmite` 服务要做两件事：**实时转发**给在线好友、**持久化存储**（存 ES、存文件）。如果同步做存储，ES 或文件服务一慢，用户发消息就跟着卡。所以我们用 RabbitMQ 把这两件事解耦：`transmite` 只把消息 publish 进队列就立刻响应用户，`message` 服务作为消费者在另一头慢慢消费落库。存储再慢、甚至短暂宕机，都不影响用户发消息的体验。"

> MQ 的三大经典价值：**解耦、异步、削峰**。回答时始终从这个项目场景出发。

### ★ 核心模型：四个角色（面试必背）

```
Producer → Exchange(交换机) --routing_key绑定--> Queue(队列) → Consumer
```

| 角色 | 职责 |
|---|---|
| **Producer 生产者** | 发消息。**从不直接发给队列，只发给交换机** |
| **Exchange 交换机** | 消息的"路由器"，**自己不存消息**，只按规则决定进哪些队列 |
| **Queue 队列** | 真正**存消息**的地方，消息在此排队等消费 |
| **Binding 绑定** | 用 `routing_key` 把 Exchange 和 Queue 连起来的规则 |

### ★ 为什么要 Exchange 这一层，不让生产者直接写队列？（高频追问）

**为了路由灵活 + 解耦**：同一条消息经交换机可以**同时投递到多个队列**（比如既要存储又要审计），生产者完全不用关心下游有几个队列、是谁在消费。生产者与队列彻底解耦。

### ★ Exchange 的四种类型（常问）

| 类型 | 路由规则 | 场景 |
|---|---|---|
| **direct**（直接） | `routing_key` 与 `binding_key` **完全相等**才投递 | **★ 本项目用的就是这个**，精确一对一 |
| **fanout**（广播） | 忽略 key，**绑定的所有队列都收到** | 广播、群发 |
| **topic**（主题） | key 做**模式匹配**（`*`单词 `#`多词） | 按规则订阅、日志分级 |
| **headers** | 按消息头属性匹配（少用） | — |

> 项目全程用 `direct`，因为需求就是"一台主机把消息精确发给另一台主机处理"。

### ★ Connection vs Channel（爱问的一对概念）

- **Connection**：一条真正的 **TCP 连接**，建立成本高。
- **Channel（信道）**：Connection 之上的**虚拟连接**，一条 Connection 可开多个 Channel，**所有 AMQP 指令都走 Channel**。
- **为什么要 Channel？** TCP 连接创建/销毁开销大，用 Channel **复用同一条 TCP 连接**降低开销——和 HTTP/2 多路复用一个道理。

---
## 二、语法/技术点（只挑关键）

### ★ 1. AMQP-CPP 的两个反直觉设计（总钥匙）

1. **它不负责网络 IO**：库只做"AMQP 协议编解码"，真正的收发字节交给一个**事件循环**驱动。项目用 **libev**（所以代码里全是 `ev_loop`/`ev_run`）。
2. **所有操作全异步**：`declareExchange`/`declareQueue`/`publish`/`consume` 调用后**不立刻执行、不立刻返回结果**，而是返回一个 **`Deferred`（延迟对象）**，你在上面挂 `.onSuccess()` / `.onError()` 回调，库执行完再回调你。

编译链接：`g++ -std=c++17 xx.cc -lamqpcpp -lev`（**必须 C++17**）。

### ★ 2. 链式调用 + Lambda 回调（Deferred 模式）

```cpp
_channel->declareExchange(exchange, AMQP::ExchangeType::direct)
    .onError([](const char *message)   { LOG_ERROR("声明交换机失败：{}", message); exit(0); })
    .onSuccess([exchange]()             { LOG_INFO("{} 交换机创建成功！", exchange); });
```

- **能链式 `.onError().onSuccess()`**：因为每个方法都返回 `Deferred&`（引用），可一直点下去 —— **fluent interface（流式接口）**。
- **★ `[exchange]` 按值捕获是重点**：回调是**将来某刻**才执行，那时局部变量早已销毁。**必须按值捕获拷贝一份**；若写 `[&]` 按引用捕获局部变量，回调触发时就是**悬空引用**——面试高频陷阱。

### ★ 3. `std::function` + `std::bind` 把成员函数变回调

连接"MQ 消费"和"业务处理"的胶水：

```cpp
using MessageCallback = std::function<void(const char*, size_t)>;   // 通用回调类型

auto callback = std::bind(&MessageServiceImpl::onMessage, msg_service,
                          std::placeholders::_1, std::placeholders::_2);
_mq_client->consume(_queue_name, callback);
```

- **`std::bind(&类::成员, 对象, _1, _2)`**：成员函数有隐藏 `this`，不能直接当普通回调；bind 把 `msg_service` 绑成 `this`，`_1/_2` 是占位符（等 MQ 把 body、size 传进来时再填）。
- 这套路和之前 etcd、brpc 的回调一模一样，**是全项目通用的回调机制**。

### ★ 4. `unique_ptr` 成员 + 声明顺序（RAII 考点）

```cpp
std::unique_ptr<AMQP::LibEvHandler> _handler;
std::unique_ptr<AMQP::TcpConnection> _connection;  // ★ 必须在 _channel 之前
std::unique_ptr<AMQP::TcpChannel>    _channel;
```

- `unique_ptr`：独占所有权 + 自动析构，不泄漏。
- **成员按声明顺序构造、逆序析构**。Channel 依赖 Connection，所以 `_connection` 要声明在 `_channel` 前面，保证析构时**先销毁 Channel 再销毁 Connection**。

### ★★ 5. libev 后台线程 + 优雅退出（最深考点）

`MQClient` 里最值得讲、最容易被深挖的地方：

```cpp
// 构造：开一个后台线程专门跑事件循环（ev_run 是阻塞的死循环）
_loop_thread = std::thread([this]() { ev_run(_loop, 0); });

// 析构：怎么安全停掉那个后台死循环？
~MQClient() {
    ev_async_init(&_async_watcher, watcher_callback);  // 初始化"异步唤醒器"
    ev_async_start(_loop, &_async_watcher);            // 注册到 loop
    ev_async_send(_loop, &_async_watcher);             // 跨线程发信号唤醒 → 触发 callback
    _loop_thread.join();                               // 等后台线程干净退出
}
static void watcher_callback(struct ev_loop *loop, ev_async *w, int revents) {
    ev_break(loop, EVBREAK_ALL);   // 打断事件循环，ev_run 才会返回
}
```

**要讲清的逻辑链**：`ev_run` 阻塞在后台线程死循环。主线程要析构对象时不能硬杀线程（会泄漏）→ 用 `ev_async`（libev 的**跨线程唤醒机制**）从主线程发信号 → 循环被唤醒执行 `watcher_callback` → `ev_break` 让 `ev_run` 返回、线程退出 → 主线程 `join()` 收尾。这是**多线程优雅退出**的经典范式。

> ev 关键 API：`EV_DEFAULT`（默认 loop）、`ev_run`（启动）、`ev_break`（打断）、`ev_async_init/start/send`（跨线程唤醒）。

---
## 三、项目使用（`common/rabbitmq.hpp` —— 只有 104 行）

### ★ 二次封装思想：`MQClient`

老师没让业务代码直接调 AMQP-CPP，而是封装了 `MQClient`，对外只暴露三个傻瓜接口：

| 接口 | 作用 |
|---|---|
| `declareComponents(exchange, queue, routing_key)` | 一步到位：声明交换机 + 声明队列 + 绑定 |
| `publish(exchange, msg, routing_key)` | 生产者发消息 |
| `consume(queue, callback)` | 消费者订阅 + 收到消息回调 + **自动 ack** |

> **为什么二次封装？** 项目只需 direct 交换机的简单转发，把 AMQP-CPP 那堆异步声明/绑定/回调样板收进一个类，业务层三行搞定。**这是全项目一以贯之的模式**：logger 封 spdlog、channel 封 brpc、etcd 封 etcd-cpp、MQClient 封 amqpcpp——面试可拎出来讲设计能力。

### ★ 真实数据流：transmite（生产者）→ message（消费者）

**生产者 `transmite_server.hpp`：**
```cpp
_mq_client = std::make_shared<MQClient>(user, passwd, host);
_mq_client->declareComponents(exchange_name, queue_name, binding_key);   // 启动时声明
// 收到用户消息、组织好 MessageInfo(protobuf) 后：
bool ret = _mq_client->publish(_exchange_name, message.SerializeAsString(), _routing_key);
```

**消费者 `message_server.hpp`：**
```cpp
_mq_client = std::make_shared<MQClient>(user, passwd, host);
_mq_client->declareComponents(exchange_name, queue_name, binding_key);
auto callback = std::bind(&MessageServiceImpl::onMessage, msg_service, _1, _2);
_mq_client->consume(_queue_name, callback);

void onMessage(const char *body, size_t sz) {
    bite_im::MessageInfo message;
    message.ParseFromArray(body, sz);                    // protobuf 反序列化
    switch (message.message().message_type()) {
        case STRING:        _es_message->appendData(...); // 文本 → 存 ES（供搜索）
        case IMAGE/FILE:    _PutFile(...);                // 图片/文件 → 存文件服务
    }
}
```

### ★ consume 内部：收到消息后手动 ack

```cpp
_channel->consume(queue, "consume-tag")
    .onReceived([this, cb](const AMQP::Message &message, uint64_t deliveryTag, bool redelivered) {
        cb(message.body(), message.bodySize());   // 交给业务回调处理
        _channel->ack(deliveryTag);               // ★ 处理完手动确认，MQ 才从队列删除
    });
```

### 面试话术：

▎ "用户发消息，`transmite` 通过 brpc 收到请求，组织成 `MessageInfo`（protobuf），一边实时转发给在线好友，一边把**序列化后的消息 publish 到 RabbitMQ**，然后立刻响应用户。`message` 存储服务作为消费者 consume 到消息，`ParseFromArray` 反序列化，按类型分别存进 **ES（文本，供全文搜索）** 和**文件服务（图片/文件）**。转发的实时性和存储的可靠性被 MQ 解耦。传的是 protobuf 字节流，消费后落 ES —— 这样 **gflags→logger→etcd→brpc→MQ→ES 整条链路就打通了**。"

---
## 四、面试可能问到的（延伸）

### 概念层
- **Q：MQ 的作用？** → 解耦、异步、削峰。结合项目：转发与存储解耦。
- **Q：交换机四种类型？项目用哪种、为什么？** → direct/fanout/topic/headers；项目用 direct，精确一对一投递。
- **Q：生产者为什么不直接发队列？** → 经交换机路由更灵活，一条消息可投多队列，生产者与队列解耦。
- **Q：Connection 和 Channel 区别？为什么要 Channel？** → Channel 是 Connection 上的虚拟连接，复用 TCP、降低开销。

### ★ 可靠性层（重点，几乎必问）
- **Q：消息怎么保证不丢？** → **三道防线**：① 生产者用 **publish confirm（发布确认）**；② 交换机/队列/消息设 **`durable` 持久化**（重启不丢）；③ 消费者**手动 ack**。
- **Q：项目里 ack 怎么做的？** → `consume` 回调里业务处理完调 `_channel->ack(deliveryTag)`，确认后 MQ 才删除。**不 ack 且消费者挂了，消息会重投，保证不丢。**
- **Q：重复消费 / 幂等？** → 手动 ack 可能"处理成功但 ack 前崩溃 → 重投 → 重复消费"；靠**业务幂等**解决（如用 `message_id` 去重）。
- **Q：消息堆积怎么办？** → 加消费者、扩容、限流（prefetch/QoS 控制未确认消息数）。

### ★ 底层层（因为用了 AMQP-CPP + libev）
- **Q：AMQP-CPP 为什么要配事件循环？** → 库本身不做网络 IO，只做协议编解码，IO 交给 libev 驱动。
- **Q：为什么单开线程跑 `ev_run`？退出时怎么安全停？** → `ev_run` 阻塞，放后台线程；退出用 `ev_async` 跨线程唤醒 + `ev_break` 打断 + `join`（即语法点 5，**体现真懂而非只会调 API**）。
- **Q：异步接口返回的 Deferred 干嘛的？回调捕获要注意啥？** → 挂 onSuccess/onError；lambda 必须**按值捕获**避免悬空引用。

### ⚠️ 本项目实现的可优化点（诚实作答加分项）
1. **可靠性没拉满**：封装里声明队列/交换机时**没显式设 `durable` 持久化**，也**没开生产者 publish confirm** —— broker 重启或发布失败时消息可能丢。生产级应补上"持久化 + 发布确认 + 手动 ack"三件套。
2. **错误处理粗暴**：`onError` 回调里直接 `exit(0)` 结束进程。声明失败就杀服务，健壮性不足，正式环境应做重试/告警。
3. **消费无幂等去重**：`onMessage` 没有基于 `message_id` 的去重，消息重投时会重复落库。

---
## 小结 / 自测

1. 项目里 MQ 横在哪两个服务之间？→ `transmite`（生产者）↔ `message`（消费者），解耦转发与存储。
2. 四个核心角色？→ Producer → Exchange → Queue → Consumer，靠 routing_key 绑定。
3. 项目用哪种交换机、为什么？→ direct，精确一对一投递。
4. Connection 和 Channel 区别？→ Channel 是虚拟连接，复用一条 TCP。
5. AMQP-CPP 两个反直觉点？→ 不做网络 IO（靠 libev）、全异步（返回 Deferred 挂回调）。
6. lambda 捕获为什么必须按值？→ 回调延后执行，按引用会悬空。
7. 后台事件循环线程怎么优雅退出？→ ev_async 跨线程唤醒 + ev_break 打断 + join。
8. 消息不丢的三道防线？→ publish confirm + durable 持久化 + 手动 ack。
9. 消费者 ack 在哪调、不 ack 会怎样？→ onReceived 回调里处理完调 ack；不 ack 消费者挂了会重投。
10. 本项目可靠性缺什么？→ 没显式 durable、没 publish confirm、无幂等去重。

---
---

# 📌 本次 Session 我问过的问题（复习用，只列要点）

> 这场深聊主线：**通信链路(WS/HTTP) → MQ 模型与解耦 → AMQP-CPP/事件循环/线程 → 二次封装/数据流/存储 → 可靠性**。

## A. 前端通信链路（WebSocket vs HTTP）

### Q1. 客户端发消息为什么走 HTTP 不用 WS？
上行(发消息/登录/加好友)走 **HTTP**(请求-响应，复用框架、架构统一)；下行(推送)走 **WS**(服务器主动推)。这项目 WS 的 `onMessage` 只做**身份登记**，不发业务。这是 Discord 同款「HTTP 发 + WS 收」。

### Q2. 为什么推送不能用 HTTP？为什么服务器不能"HTTP 找回"客户端？
HTTP 只能「客户端问、服务器答」。客户端在 **NAT 后、无公网 IP、不监听端口、IP 还会变** → 服务器**寻址不到它**。只能客户端**先拨一条长连接**、服务器顺着这条常开的管子推(心跳保活防 NAT 回收)。

### Q3. 实时转发是同步的吗？谁做的？
**同步**，且是 **gateway 做**(不是 transmite)。transmite 查出会话成员 `target_id_list` 返回；gateway 遍历，对**本机在线**的用户 `conn->send`，推完才回响应给发送者。

### Q4. 只发消息改走 WS 的 trade-off？
网关侧**路由基本免了**(第一帧认证、之后全是发消息)；但**跑不掉**：① 自己造「一问一答」(request_id 配对表 + 超时)；② 错误隔离(别因一条坏消息 `close` 掉整条推送连接)。收益：省掉每条 HTTP 重新查 redis 鉴权。

### Q5. 有没有现成库解决"WS 一问一答"？
有：JSON-RPC `id`、RSocket、WAMP、Socket.IO ack、MQTT5。但都要接管序列化/传输，和本项目 protobuf+QWebSocket+brpc 冲突 → 不划算。最佳：复用 proto 里的 `request_id` + Qt `QHash`+`QTimer`，~30 行手写。

### Q6. 群聊 200 人转发会阻塞吗？
`conn->send` 是**异步入队**、不阻塞网络；200 人无感，大头是那次阻塞 RPC。但它是 **O(N) 同步扇出 + 抢全局单锁 + 占工作线程**，**大群/大文件/高并发**才是瓶颈。正解：扇出丢给 MQ / 后台异步，发送方只拿"快速 ack"。

## B. MQ 模型与解耦

### Q7. "解耦"具体指什么(transmite 不认识 message)？
四重：**地址 / 时间(队列替你等) / 数量 / 实现**。铁证：transmite 只对 **user 服务**做服务发现，全代码从没提过 message。

### Q8. 为什么分两层 exchange+queue？路由和存储怎么拆？
把「这条消息该给谁」的**名单从生产者代码搬进交换机的绑定表**，且**由消费者自己填**(`bindQueue`)。生产者只「贴标签发一次」。加一层**稳定中立的交换机** → 两端都指向它、不再互指 = 解耦。

### Q9. 生产者消费者还要用同一个 routing key 吗？
要，但**只共享一个"标签(消息类型)"，不是共享队列**。耦合梯度：**队列名(重) > 精确 key(轻) > 模式/fanout(最轻)**。key 描述「消息是什么」不是「发给谁」。

### Q10. direct 是什么意思？key 什么时候用？
**信箱贴名字，名字一字不差才塞**。key 用在 **bind 和 publish**；**consume 只认队列名**(路由早发生完了，不用 key)。

## C. AMQP-CPP / 事件循环 / 线程（最深）

### Q11. AMQP 是什么？和 RabbitMQ、AMQP-CPP 的关系？
**AMQP = 协议(规矩，不是软件)**。类比 HTTP：**AMQP=协议、RabbitMQ=会说它的服务器(邮局)、AMQP-CPP=会说它的 C++ 客户端库**。交换机/队列模型是 AMQP 0-9-1 定义的。

### Q12. AMQP-CPP 为什么配事件循环？全异步？
库**只做协议编解码、不碰网络 IO**，收发交给 **libev**(`ev`=event)。操作返回 **`Deferred`** 挂回调，稍后由 ev 线程执行。翻译官(AMQP-CPP)+ 邮差(libev)，`ev_run` 点火。

### Q13. 异步有什么好处？
不阻塞→高吞吐；**极少线程扛高并发**(C10K)；消费天生事件驱动。代价：回调地狱 + 多线程隐患。

### Q14. Connection vs Channel，什么时候用哪个？
**Connection = 真 TCP**(贵、每进程一条、常驻)；**Channel = 虚拟子通道**复用 TCP，**所有指令走 channel**、**每线程一个**(channel 非线程安全)。

### Q15. 为什么不能粗鲁关 ev_run，要发信号让它自己关？
① 没法安全强杀线程(留锁/坏内存 + joinable 销毁触发 `terminate`)；② 它**睡在 `epoll_wait` 里**，设标志不看；③ **libev 非线程安全**，只有它那个线程能碰。唯一能跨线程调的是 `ev_async_send`(叫醒)，`ev_break` 由循环线程自己执行。

### Q16. 那些"半截操作"为什么不能中途打断？
多步骤、非原子，强杀不跑清理：锁没解→**死锁**、malloc 半截→**堆损坏**、socket 写一半→**残帧**、AMQP 状态半截→和 broker **对不上账**。`ev_break` 在循环顶部**安全点**检查。

### Q17. 为什么要加锁？是因为多 channel 共用 connection 吗？
锁 = 保护**多线程**访问**共享数据**。多 channel 共用 connection 只是**多路复用**，**单线程用不需要锁**——事件循环就是用「单线程」避免锁。分层：`channel → connection → LibEvHandler → ev_loop`。

### Q18. ★ 本项目有并发隐患吗？为什么？
**有。** `ev_run` 在后台线程、`publish` 在 brpc 工作线程 → 两线程碰同一个 `_channel`。根因：**AMQP-CPP 单线程假设 vs brpc 多线程模型撞了，中间没同步**；AMQP-CPP 又不自加锁 → 数据竞争。低负载不炸、高并发暴露。**正解：用 `ev_async` 把 publish 投递到 ev 线程执行**(单线程无锁)。

### Q19. RAII / unique_ptr / "对外共享对内独占"？
`unique_ptr` 独占+自动析构；**声明序构造、逆序析构** → `_connection` 声明在 `_channel` 前。**MQClient 对外 `shared_ptr`**(builder + service impl 共有)，**内部 connection/channel `unique_ptr`**(唯一所有者=MQClient)。核心：`shared/unique` 管**所有权(谁销毁)**，不是**使用权(谁能用)**。

### Q20. Deferred 干嘛？lambda 为什么必须按值捕获？
Deferred = 回执句柄挂回调、稍后跑。**lambda 是对象，按值捕获 `[exchange]` = 成员副本，在「代码执行到那一行(t1)」就拷贝快照**，故函数返回原件销毁无所谓；`[&]` 会**悬空**。捕获 `this`/指针只复制指针，**指向的对象仍须活得比回调久**。

## D. 二次封装 / 数据流 / 存储

### Q21. 为什么二次封装？没封装有什么麻烦？
`MQClient` 只暴露 `declareComponents/publish/consume`。不封装：~50 行样板到处抄、易错、淹没业务、换库改一片。**门面模式 + 防腐层**，全项目一贯套路。

### Q22. 三个接口怎么用？生产者/消费者各怎么用？
`declareComponents` **两端启动各调一次**搭管道(顺序无关、幂等)；`publish` **只生产者**(发序列化字节到交换机)；`consume` **只消费者**(订阅+回调+ack，`std::bind` 绑成员函数)。序列化↔反序列化首尾对称。

### Q23. 消费者没 declare 且队列不存在会怎样？
`consume` → **404** → `onError` `exit(0)` **服务崩**；消息路由不到队列被**静默丢弃**(publish 还返回 true)。所以两端都 declare 兜「顺序无关 + 不丢」。

### Q24. 为什么从 user 服务拿发送者信息？额外信息是啥？
gateway 只给 `user_id`，`MessageInfo.sender` 要**完整 UserInfo**(昵称/头像)给接收方显示。不让客户端自带：**防伪造 / 取最新 / 微服务各管数据**。是「ID → 详情」补全。

### Q25. transmite 返回 gateway 吗？ws 推的是完整 MessageInfo 吗？
是(含 sender)。ws 推的是 **`NotifyMessage` 信封**(带 `notify_type=CHAT_MESSAGE_NOTIFY`)，里面装完整 MessageInfo。信封给客户端区分通知类型用。

### Q26. ★ 同一条消息在 MQ / MySQL / 发 fileserver，各长啥样？
- **MQ**：最全"原料"——完整 sender(含头像) + **原始文件字节**(还没 file_id)。
- **MySQL**：最瘦——**只 user_id**(非完整用户) + **file_id**(非字节) + 文本 content。
- **发 fileserver**：只**裸文件**(name/size/字节)，换回 `uuid` file_id。
按数据性质分家：大文件→文件服务、可搜文本→ES、元信息+引用→MySQL。

### Q27. file_server 没额外存储，取文件直接用 file_id 找？
**对。** `file_id` 就是磁盘文件名(`_storage_path+fid`)：存=写盘、取=按名读，**无索引/DB**。

### Q28. 单机平铺裸文件的问题？查找会慢吗？trade-off？
按名精确打开**不慢**(现代 FS 哈希/B树目录)；但**全平铺一个目录** → 枚举/备份 O(N) 慢 + FS 上限，该**分级子目录**(Git 式)。更大 trade-off：**单机不扩展 / 无冗余 / 无去重 / 写不原子 / 无鉴权 / 大文件撑爆 RPC**。

### Q29. 切换成 S3 要做什么？解决所有问题吗？新问题？
**只改文件服务内部**(readFile/writeFile → S3 Get/PutObject) + SDK + 配置，**调用方不动**(防腐层回报)。解决**基础设施级**(扩展/冗余/持久/原子/目录)；但去重/孤儿/业务鉴权/整文件走 RPC 仍要自己做。新引入：**延迟、按量+出站流量费、外部依赖/锁定、密钥管理、SDK 重**。彻底卸载带宽用**预签名 URL**。

## E. 可靠性

### Q30. ack 怎么做？不 ack 会怎样？
`consume` 回调处理完调 `_channel->ack(deliveryTag)`(=回执单号)，确认后 MQ 才删。投递后标 **unacked** 留着；没 ack 就挂了 → **broker 重投**，不丢。

### Q31. ★ 重复消费 / 幂等？项目里哪些幂等、哪些不幂等？
手动 ack = **至少一次**，可能重复(ack 前崩→重投)。靠 **message_id 幂等**。**ES**(message_id 当文档 `_id`→覆盖)、**MySQL**(message_id 唯一索引→拒绝)**天然幂等**；**文件不幂等**(`uuid()` 每次新 file_id→重复文件+孤儿)。message_id 由 transmite 生成一次、全程不变，是幂等的根。

### Q32. 消息堆积怎么办？
先分**突发削峰**(会自己退) vs **持续堆积**(要治)。三招：**加消费者**、**加机器**(一队列多消费者、生产者不改)、**限流 prefetch/QoS**(不是加速，是**公平分发让扩容生效 + 保护消费者不被灌爆**)。本项目没设 prefetch。

---
> ⚡ **全链路**：用户发消息 → gateway(HTTP 收/鉴权/调 transmite/对在线好友 ws 推) → transmite 生产者(补全 sender、生成 message_id、查会话成员、publish 到 MQ) → RabbitMQ(解耦) → message 消费者(反序列化，文本→ES / 图片文件→文件服务 / 元信息→MySQL，手动 ack)。
