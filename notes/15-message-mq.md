# 15. Message / Transmit + 消息队列（发消息全链路）

> **发消息是整个系统最核心、也最能考架构的一条链。** 它不是「一个服务」，而是 **两个服务（转发 + 存储）+ 一条消息队列** 协作。
> 本篇主线只有一句话：**「同步段」和「异步段」是两回事**——同步段的失败客户端能感知，异步段的失败客户端感知不到（还可能丢消息）。
> 骨架仍是 12-fileserver 那套五角度，变的是 ②契约 和 ③数据；新东西是 **消息队列（RabbitMQ）的可靠性语义**。

---

## 零、一句话定位 + 心智图

| 角度 | 答案 | 一句话记忆 |
|---|---|---|
| ① 职责与边界 | 转发服务=同步定接收人+组装+入队；存储服务=异步落盘+查历史 | 投递归转发，落盘归存储，MQ 是管道 |
| ② 接口契约 | `NewMessageReq` 三跳复用；两个响应按消费者定形 | 给客户端精简、给网关丰富 |
| ③ 数据模型 | message 表(MySQL) + ES(搜索) + 文件服务(本体) + MQ(管道) | `message_id` 落盘前就生成(UUID) |
| ④ 组装与启动 | 同一 Builder 骨架 + 多一个 MQ(声明+消费) | 转发是 publish 端，存储是 consume 端 |
| ⑤ 请求调用链 | 5 种错误、两级检查、同步/异步分野 | 同步失败回客户端，异步失败只记日志 |
| ★ 专栏 A | MQ 可靠性：ack 语义 + **无条件 ack 丢消息** | 存储失败消息照样被删 |

---

## 一、职责与边界（定位）

发消息涉及 **两个独立微服务 + 一条队列**：

- **转发服务 `MsgTransmitService`（同步）**：`GetTransmitTarget` 一个 RPC。职责：查发送者信息 → **组装完整消息** → 算出接收人列表 → **把消息发进 MQ** → 返回。**它不落盘**。
- **存储服务 `MessageService`（同步查询 + 异步落盘）**：
  - 同步查询：`GetHistoryMsg` / `GetRecentMsg` / `MsgSearch`（从 ES 查元信息，再凭 file_id 去文件服务补本体）。
  - **异步消费：`onMessage`**（MQ 消费者回调）——从队列拿消息，落盘：文本→ES、图片/文件/语音→文件服务、元信息→MySQL。
- **消息队列（RabbitMQ）**：**不是存储，是「管道」**。它把「投递（要快）」和「落盘（可以慢）」**解耦**——发消息只要同步段跑完就返回，落盘在后台慢慢做。

**拓扑（★本篇最重要的一张图）：**
```
发送方 ──HTTP POST /new_message──► 网关 NewMessage
   │  ① 反序列化  ② 鉴权(session→uid)  ③ 服务发现
   └──RPC──► 转发服务 GetTransmitTarget（同步）
                ├─ 查用户服务：拿发送者完整信息
                ├─ 组装 MessageInfo（message_id=uuid、timestamp、sender、content）
                ├─ 查 chat_session_member 表：拿接收人列表
                ├─ publish 到 MQ ─────────────────────────┐（异步落盘用）
                └─ 返回 success + message + target_id_list  │
   ┌── HTTP 响应 ──► 发送方（同步：告诉他「发送成功/失败」）  │  ← 发送方 ack 走这
   └── 网关遍历接收人，WS 推 NotifyMessage ──► 在线接收方们   │  ← 别人收消息走这
                                                            ▼
                          MQ ──► 存储服务 onMessage（异步消费）
                                    ├─ 文本    → ES
                                    ├─ 图/文/音 → 文件服务(_PutFile)
                                    └─ 元信息   → MySQL(message 表)
```
> ⚠️ 注意：**WS 推送是「网关」做的**（`NewMessage` 里遍历 `target_id_list`、找 WS 连接 `conn->send`），不是转发服务。转发服务只负责**算出**接收人列表并返回。（HTTP+WS 分工详见 12-fileserver **专栏 C**。）

▎面试话术：「发消息我拆成同步的转发服务和异步的存储服务，中间用消息队列解耦。转发服务同步算出接收人、组装消息、入队后立刻返回，保证发消息快；真正落盘由存储服务从队列异步消费。这样投递延迟和落盘压力互不影响。」

---

## 二、接口契约（proto）

`transmite.proto` 里一个 RPC、一个复用请求、两个响应：

```proto
message NewMessageReq {          // 客户端→网关→转发，三跳复用
    string request_id = 1;
    optional string user_id = 2;     // 客户端不知道，网关鉴权后填
    optional string session_id = 3;  // 客户端填（登录会话）
    string chat_session_id = 4;      // 哪个会话 → 决定转发给谁
    MessageContent message = 5;      // 裸内容（类型+内容）
}
message NewMessageRsp {          // 给「客户端」——精简
    string request_id = 1; bool success = 2; string errmsg = 3;
}
message GetTransmitTargetRsp {   // 给「网关内部」——丰富
    string request_id = 1; bool success = 2; string errmsg = 3;
    MessageInfo message = 4;         // 组装好的完整消息
    repeated string target_id_list = 5;  // 接收人列表
}
service MsgTransmitService { rpc GetTransmitTarget(NewMessageReq) returns (GetTransmitTargetRsp); }
```

**两个设计点（详见 16-proto 设计笔记，这里点到）：**
1. **响应按消费者定形**：同一个「发消息」，给客户端的 `NewMessageRsp` 只有 `success/errmsg`（它只关心发没发成）；给网关的 `GetTransmitTargetRsp` 多带 `message` + `target_id_list`（网关要拿它去 WS 推送）。**别用一个大响应喂所有人。**
2. **渐进增强**：`session_id`→（网关鉴权）→`user_id`；`MessageContent`（裸内容）→（转发服务）→`MessageInfo`（补 `message_id`/`timestamp`/`sender`）。请求一路往里走、一路被充实，这解释了大量 `optional`。

---

## 三、数据模型设计

发消息一条链上碰了**四种存储**，各司其职：

| 存储 | 存什么 | 为什么 |
|---|---|---|
| MySQL `message` 表 | 消息元信息（见 17-db 笔记） | 结构化、要按会话+时间查 |
| Elasticsearch | 文本内容 + 元信息 | 全文搜索（`MsgSearch`） |
| 文件服务 | 图片/文件/语音**本体** | 大二进制（见 12-fileserver） |
| RabbitMQ | 流转中的消息（**临时**） | **管道**，不是存储 |

★ **关键：`message_id` 在转发服务用 `uuid()` 生成（`transmite_server.hpp` 里 `message.set_message_id(uuid())`），落盘之前就有了**。它同时用于：①WS 通知推送、②流经 MQ 落盘。**这正是「file_id/message_id 用 UUID 不用自增」的实战理由**——落盘前（还没进 MySQL）就得先用这个 id，自增主键做不到（自增要插入后才知道）。（呼应 12-fileserver §3、17-db 双主键。）

---

## 四、组装与启动

仍是 `gflags → 日志 → Builder → etcd → start()` 骨架，**多的是一个消息队列**：

- **转发服务（publish 端）**：Builder 里 `_mq_client = MQClient(...)` + `declareComponents(exchange, queue, binding_key)`（声明交换机/队列/绑定）；`GetTransmitTarget` 里 `_mq_client->publish(...)`。还注入了：用户服务 channel、`chat_session_member` 表句柄。
- **存储服务（consume 端）**：Builder 里同样建 MQClient，并 `consume(queue, onMessage回调)` 把 `onMessage` 注册成消费回调；还注入 ES、MySQL、文件服务 channel。

```
转发服务 = 骨架 + MQClient(publish) + user-channel + session_member 表
存储服务 = 骨架 + MQClient(consume→onMessage) + ES + MySQL + file-channel
```

---

## 五、一次请求的完整调用链（含失败路径）——本篇主线

### 5.1 同步段：网关 `NewMessage` 能返回给客户端的 5 种错误

| # | 客户端收到的 errmsg | 哪一步 | 类型 |
|---|---|---|---|
| 1 | 新消息请求正文反序列化失败 | 网关 `ParseFromString` | 请求格式错 |
| 2 | 获取登录会话关联用户信息失败 | 网关查 session(`_redis_session->uid`) | **鉴权失败** |
| 3 | 未找到可提供业务处理的用户子服务节点 | 网关服务发现 | 服务不可用 |
| 4 | 消息转发子服务调用失败 | `cntl.Failed()` | **传输层**失败 |
| 5 | (转发服务返回的 errmsg) | 网关**透传** `target_rsp` | **业务层**失败 |

全部走一个 `err_response` lambda：`set_success(false)+set_errmsg(...)` → 序列化进 HTTP body → 客户端读 `success` 弹 `errmsg`。业务失败(第 5 种)则是 `rsp.set_success(target_rsp.success()); rsp.set_errmsg(target_rsp.errmsg())` 透传。

### 5.2 转发服务 `GetTransmitTarget` 内部（第 5 种「业务失败」的来源）

```cpp
brpc::ClosureGuard rpc_guard(done);            // 同 FileServer：RAII 兜底回包
// ① 查用户服务，拿发送者完整信息
auto channel = _mm_channels->choose(_user_service_name);
if (!channel) return err_response(rid, "没有可供访问的用户子服务节点！");
stub.GetUserInfo(&cntl, &req, &rsp, nullptr);
if (cntl.Failed() || rsp.success()==false)     // 两级检查
    return err_response(rid, "用户子服务调用失败!");
// ② 组装完整消息（渐进增强：MessageContent → MessageInfo）
MessageInfo message;
message.set_message_id(uuid());  message.set_timestamp(time(nullptr));
message.mutable_sender()->CopyFrom(rsp.user_info());
message.mutable_message()->CopyFrom(content);
// ③ 查接收人（chat_session_member 表）
auto target_list = _mysql_session_member_table->members(chat_ssid);
// ④ 发进 MQ（给存储服务异步落盘）
bool ret = _mq_client->publish(_exchange_name, message.SerializeAsString(), _routing_key);
if (ret == false) return err_response(rid, "持久化消息发布失败！");
// ⑤ 返回 完整消息 + 接收人列表
```
转发服务的三种业务失败：**没有用户服务节点 / 查发送者失败 / MQ 发布失败**。

### 5.3 网关「透传」vs 中间消费者「严查中止」（两种角色）

- **网关（边缘/透传）**：只查 `cntl.Failed()`（传输）。业务失败(`target_rsp.success()==false`)**原样透传**给客户端，自己不拦。
- **中间消费者（转发服务调用户服务、存储服务里 `_PutFile`/`_GetFile`）**：查 `cntl.Failed() || rsp.success()==false`，**任一失败就 `return false` / `err_response` 中止自己**——因为它**要拿结果继续干活**，结果不可靠没法往下走。

### 5.4 ★ 同步 vs 异步：谁的失败客户端看得到

这是本篇（也是 12-fileserver §5 那条）的核心：

```
【同步段】客户端 → 网关 → 转发服务         失败 → 一路返回 → ✅ 客户端能看到
【异步段】MQ → 存储服务 onMessage 落盘      失败 → 只 LOG_ERROR → ❌ 客户端看不到
```

`onMessage`（`message_server.hpp`）里每一步失败都是 **`LOG_ERROR + return`**：
```cpp
if (message.ParseFromArray(...)==false) { LOG_ERROR(...); return; }   // 反序列化
case IMAGE: if(_PutFile(...)==false){ LOG_ERROR("上传图片失败"); return; }  // 文件存储失败
...
if (_mysql_message->insert(msg)==false){ LOG_ERROR(...); return; }    // 落库失败
```
此时客户端**早已收到「发送成功」**（转发服务同步返回的），这些异步失败**通知不了它**，只能靠 `request_id` 事后 grep 日志排查。**每一层都带 `request_id`** 是这套错误处理能追踪的前提（呼应 12-fileserver 专栏 A）。

---

# ── 深挖专栏 ──

## 专栏 A：消息队列可靠性（★本篇最有含金量）

### A.1 publish → consume → ack 的语义

- **publish**：转发服务把组装好的 `MessageInfo` 发进 exchange（`_channel->publish`）。
- **consume**：存储服务 `consume(queue, cb)` 订阅队列，每来一条消息触发 `cb`（=`onMessage`）。
- **ack**：RabbitMQ 的规则——一条消息投给消费者后是「未确认(unacked)」状态，**只有收到 `ack`，broker 才把它从队列删除**；消费者没 ack 就断线 → 消息**重新投递**给别人。

### A.2 消息什么时候被删？

看消费代码（`rabbitmq.hpp`）：
```cpp
.onReceived([this, cb](const AMQP::Message &msg, uint64_t deliveryTag, bool redelivered){
    cb(msg.body(), msg.bodySize());   // 调 onMessage 做落盘
    _channel->ack(deliveryTag);       // ← 紧接着就 ack
})
```
**消息在 `onMessage` 一返回就被 ack、从队列删除**——时机是「处理函数返回的那一刻」。

### A.3 ★★ 缺陷：无条件 ack → 存储失败静默丢消息

**关键**：上面 `cb(...)` 之后是**无条件 ack**，而 `onMessage` 返回类型是 **`void`**——存储成没成功对 ack **完全不可见**。于是：

```
_PutFile 失败（文件服务存不下）
  → onMessage: LOG_ERROR + return;（void，失败信息传不出去）
  → onReceived: cb() 返回了 → _channel->ack();（照样 ack）
  → RabbitMQ 删除该消息
  ⇒ 文件没存进去，消息也从队列没了 → 静默丢失、不重试
```

这也**正是 12-fileserver §5 说的「异步存储路径的失败客户端看不到」的底层原因**：不仅看不到，消息本身还丢了。

### A.4 正确做法（修复方向）

- **让回调返回 `bool`**；消费框架据此：**成功才 `ack`**；**失败 `nack(deliveryTag, requeue=true)` 重回队列重试**，或送 **死信队列(DLQ)** 留待排查。
- 配套：**重试次数上限**（防「毒消息」无限循环）、**幂等**（⚠️ `_PutFile` 每次 `uuid()`，重试会产生**新的孤儿文件**，要处理）、多步落盘（文件+MySQL）的**原子性/补偿**。

```cpp
// 修复示意
.onReceived([this, cb](const AMQP::Message &msg, uint64_t tag, bool redelivered){
    if (cb(msg.body(), msg.bodySize()))  _channel->ack(tag);          // 成功才确认
    else                                 _channel->reject(tag, true); // 失败重回队列/或转 DLQ
})
```

### A.5 顺带：publish 也没有确认（no publisher confirms）

`publish` 返回 `true` 只表示「**交给了本地客户端库**」，**不代表 broker 真的收到并落盘**。生产环境要开 **publisher confirms**（发布确认），否则 broker 崩溃瞬间的消息也可能丢。

▎面试话术：「我的消费者目前是**无条件 ack**，属于 at-most-once，存储失败会丢消息。生产化我会改成**处理成功才 ack、失败 nack 重回队列或进死信队列**，做成 at-least-once；再配合重试上限、幂等、以及发布端的 publisher confirms，把两端的可靠性都补上。」

---

## 专栏 B：三种失败的精确定义

| 失败 | 判定 | 含义 | 例子 |
|---|---|---|---|
| **反序列化失败** | `ParseFromString/ParseFromArray` 返回 false | 字节解析不成期望的消息结构 | 客户端发的数据坏了/协议不匹配/发错接口 |
| **RPC 传输失败** | `cntl.Failed()` | **传输层**没通（电话没打通） | 服务没启动/连不上/超时/调用中崩了 |
| **转发业务失败** | 传输 OK 但 `rsp.success()==false` | **业务层**判定办不了（电话通了但对方说办不了） | 没用户节点/查发送者失败/MQ 发布失败 |

★ 每个 RPC 调用都要 **两级都查**：先 `cntl.Failed()`（通没通）、再 `rsp.success()`（办没办成）。

---

## 六、面试高频题

- **Q：发消息为什么要拆「转发」和「存储」两个服务，中间加 MQ？** 投递要快、落盘可以慢；MQ 解耦二者，同步段跑完就返回，落盘异步做，互不拖累。
- **Q：客户端发消息能收到哪些错误？** 5 种：反序列化、鉴权、服务发现、RPC 传输、转发业务（透传）。都被包成 `success=false+errmsg` 回客户端。
- **Q：`cntl.Failed()` 和 `rsp.success()==false` 有何区别？** 前者传输层（没打通），后者业务层（打通了但办不成）；每次 RPC 两级都查。
- **Q：文件/落盘失败会传到客户端吗？** 同步路径会；发消息里的落盘是**异步**的，失败只记日志，客户端早已收到成功、看不到。
- **Q：★ 消息队列里的消息什么时候被删？存储失败会丢消息吗？** `onMessage` 一返回就无条件 `ack` 删除；**存储失败也照删 → 会丢消息、不重试**。应改成成功才 ack、失败 nack/DLQ。
- **Q：`message_id` 为什么在转发服务就生成？** 落盘前（WS 通知 + 入队）就要用它，UUID 能本地即时生成，自增主键做不到。

---

## 七、未实现 / 改进方向（★ 与「已实现」严格分开）

| 缺口 | 问题 | 改进方向 |
|---|---|---|
| **消息丢失（无条件 ack）** | 存储失败消息照样被 ack 删除、不重试 | 回调返 bool；成功才 ack；失败 nack 重回/死信队列 + 重试上限 |
| **发布无确认** | `publish` 返回 true≠broker 收到 | 开 publisher confirms |
| **落盘无原子性** | `_PutFile` 成功但 MySQL 失败 → 孤儿文件 + 消息丢 | 补偿/清理孤儿；或先落库再传文件；或事务化 |
| **幂等/重试** | 重试会重复 `uuid()` 存文件 → 新孤儿 | 用 `message_id` 当幂等键去重 |
| **接收人为空未校验** | `members(chat_ssid)` 若空/查失败，消息照发照存但无人收到 | 校验会话有效性与成员列表 |

---

## 八、小结自测

- [ ] 发消息涉及哪两个服务 + 一条什么？各自职责边界？
- [ ] 「同步段」和「异步段」分别是哪段？失败分别是否能到客户端？
- [ ] 网关 `NewMessage` 能返回客户端的 5 种错误是什么？
- [ ] `NewMessageRsp` 和 `GetTransmitTargetRsp` 为什么是两个响应？
- [ ] `message_id` 在哪一步、用什么生成？为什么不能用自增？
- [ ] `cntl.Failed()` vs `rsp.success()==false` 的区别？为什么两级都查？
- [ ] 网关「透传」和中间消费者「严查中止」有什么不同？为什么？
- [ ] MQ 消息什么时候被删？无条件 ack 会导致什么问题？怎么修？
- [ ] 反序列化失败 / RPC 传输失败 / 转发业务失败 各是什么？
- [ ] 说 3 个本篇未实现、可改进的点。
