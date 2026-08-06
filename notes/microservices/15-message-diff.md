# MessageStoreServer:我的实现 vs 原版

> **对比对象**:我的 `myim/`(命名空间 `chat_im`)↔ 老师的 `server/`(命名空间 `bite_im`)
> **完成日期**:2026-08-01,**2026-08-04 复审补了 3 处**(见 §一.7 与 §一末尾)
> **测试**:41 单元 + 33 直连集成 + 8 服务发现集成 = **82 项全绿**,另有 ASan 关停验证
>
> 这篇只记**差异**。服务本身的设计逻辑(五角度 + 两个深挖专栏)见 [`../15-message-mq.md`](../15-message-mq.md)。

---

## 零、一句话总结

功能与架构骨架一致(读 RPC + MQ 消费、三层类、Builder + DI、etcd 注册与发现),但我**修掉了原版 7 处重大缺陷**(含 2 个安全漏洞、**2 个静默丢数据**、1 个性能三数量级问题)、**另修了 10 处较小缺陷**、**补了 13 项原版完全没有的健壮性设施**,并把测试从「3 个打印函数、没有 `RUN_ALL_TESTS()` 的手工冒烟脚本」重写成「82 项、无共享状态、覆盖失败路径的三层矩阵」。

⚠️ **一个必须说清的范围差异**:原版的写路径里,附件**本体**是流经 MQ 的,存储服务收到后再调文件服务上传。我把这条改成了**客户端直传文件服务、消息里只带 `file_id`**(见 §一.4)。这不只是"优化",它**改变了服务边界** —— 我的消息服务在写路径上**完全不依赖文件服务**。

---

## 一、★ 我修掉的原版缺陷(面试最值得讲的部分)

### 1. 无条件 ack —— 存储失败,消息静默丢失(最严重)

**原版**:消费回调返回 `void`,框架收到回调返回后**无条件 ack**。

```cpp
// server/common/rabbitmq.hpp
.onReceived([this, cb](const AMQP::Message &message,
    uint64_t deliveryTag,
    bool redelivered) {          // ← 收了这个参数,一次都没用过
    cb(message.body(), message.bodySize());   // onMessage 返回 void
    _channel->ack(deliveryTag);               // ← 无条件确认
})
```
```cpp
// server/message/source/message_server.hpp — onMessage
void onMessage(const char *body, size_t sz) {          // ← void
    ...
    if (ret == false) { LOG_ERROR("上传图片到文件子服务失败！"); return ; }
    ...
    if (ret == false) { LOG_ERROR("向数据库插入新消息失败！");   return; }
}
```

**后果**:文件服务没起来、MySQL 抖一下、ES 连不上——任何一种,`onMessage` 都是 `LOG_ERROR + return`,而**返回类型是 void,失败根本传不出去**,框架照样 ack,broker 照样删除。**RabbitMQ 提供的是 at-least-once,消费端把它用成了 at-most-once**,而且是最坏的那种:客户端早已收到"发送成功"。

**我的做法**:三态返回 + 死信队列 + 用 `redelivered` 当重试预算。

```cpp
// myim/common/mq.hpp
switch (r) {
    case ConsumeResult::Ok:
        _channel->ack(tag);
        break;
    case ConsumeResult::Retry:
        if (redelivered) {                      // 预算已用完
            LOG_ERROR("retry budget exhausted, routing to DLQ");
            _channel->reject(tag);
        } else {
            _channel->reject(tag, AMQP::requeue);
        }
        break;
    case ConsumeResult::Reject:
        _channel->reject(tag);                  // 不 requeue → 死信
        break;
}
```

三个而不是两个,是因为失败**有两种**且处理方式相反:环境的错(DB 抖动)要重投,**消息本身的错**(字节坏了、字段缺了)重投多少次都一样,必须进死信——否则**单线程消费者会被这一条毒消息彻底卡死,后面所有正常消息都进不来**。

⚠️ 写这段时踩了一个编译器不报警的坑:`Channel::reject(uint64_t, int flags)` 第二个参数是 **flags 不是 bool**。我实测 `AMQP::multiple=16384 / AMQP::requeue=32768`,所以写 `reject(tag, true)` 会隐式转成 `1`,**不是任何一个 flag**,等价于 `requeue=false` —— **行为和"重回队列"完全相反**。(我早先在 15 号笔记里写的修复示意代码就是错的,已订正。)

**验证**:
- `MalformedBytesAreRejectedNotRetried`、`ParsableButInvalidMessagesAreAlsoPoison` —— 断言返回 `Reject`
- `OnePoisonMessageDoesNotBlockTheOnesBehindIt` —— 毒消息之后的正常消息照样入库
- `QueueRoundTripDeadLettersPoisonAndKeepsGoing` —— **走真实 RabbitMQ**:1 条毒消息进死信,后面 2 条全部落库
- `PoisonInTheQueueDoesNotStopTheMessagesBehindIt` —— 端到端,消息经真实 broker 进入独立进程的服务

---

### 2. 认证做了,授权没做(安全)

**原版**:契约里**有** `user_id`,网关**也确实填了**——但存储服务的三个读 RPC**从来没读过它**。

```proto
// server/proto/message.proto
message GetRecentMsgReq {
    string request_id = 1;
    string chat_session_id = 2;
    int64  msg_count = 3;
    optional string user_id = 5;      // ← 字段在
}
```
```cpp
// server/gateway/source/gateway_server.hpp — 网关鉴权后
req.set_user_id(*uid);                // ← 网关填了
```
```cpp
// server/message/source/message_server.hpp — GetRecentMsg
std::string rid = request->request_id();
std::string chat_ssid = request->chat_session_id();
int msg_count = request->msg_count();
auto msg_lists = _mysql_message->recent(chat_ssid, msg_count);   // ← 直接查,没有任何成员校验
```

**后果**:任何**已登录的合法用户**,只要知道一个 `chat_session_id`,就能读走整个会话的全部聊天记录——包括他根本不在里面的会话。认证挡住了陌生人,挡不住"登录了的陌生人"。

**我的做法**:每个读 RPC 先校验会话成员,**fail closed**。

```cpp
// myim/message/source/message_service.hpp
template <typename FailFn>
bool authorize(const std::string &rid, const std::string &ssid,
               const std::string &uid, FailFn &&on_fail) {
    if (uid.empty()) {
        LOG_ERROR("{} request carries no user_id", rid);
        on_fail("request is not authenticated");
        return false;
    }
    if (_members->isMember(ssid, uid) == false) {
        LOG_WARN("{} user {} denied access to session {}", rid, uid, ssid);
        // 故意含糊:区分「会话不存在」和「你不是成员」会让调用方能枚举出哪些会话 id 真实存在
        on_fail("not authorized for this chat session");
        return false;
    }
    return true;
}
```
```cpp
// isMember:查询本身失败也返回 false —— 授权检查里「出错」绝不能等于「放行」
} catch (const std::exception &e) {
    LOG_ERROR("membership check failed for {}/{}: {}", ssid, uid, e.what());
    return false;
}
```

★ **为什么这个洞只能在存储服务补**:网关知道"你是谁"(Redis 里有 session→uid),但它**不知道谁属于哪个会话**——那份数据在这一层。**认证可以在边缘一次性解决,授权不行。**

**验证**:`NonMembersAreDeniedAndLearnNothing`(还断言 errmsg 里不出现会话 id)、`RequestsWithoutAnAuthenticatedUserAreRejected`、端到端的 `ANonMemberIsDeniedByTheServer`。

---

### 3. SQL 注入(安全)

**原版**:同一个类里两种写法,一种是参数化的,另一种是字符串拼接——而且拼进去的是**客户端传来的会话 id**。

```cpp
// server/common/mysql_message.hpp — recent()
std::stringstream cond;
cond << "session_id='" << ssid << "' ";              // ← ssid 来自客户端请求
cond << "order by create_time desc limit " << count;
result r(_db->query<Message>(cond.str()));
```
```cpp
// 同一个类的 range() 却是参数化的:
result r(_db->query<Message>(query::session_id == ssid && ...));
```

**后果**:`ssid` 里带一个 `'` 就能改写 WHERE 子句。⚠️ 特别值得注意的是**它和上面第 2 条叠加**——`chat_session_id` 既没有权限校验,又直接进 SQL 拼接。

**我的做法**:DAO 里**所有**查询一律用 `odb::query` 表达式,一处字符串拼接都不留。

```cpp
// myim/message/source/message_table.hpp
MessagePage recent(const std::string &ssid, int count, const MsgCursor *cursor) {
    typedef odb::query<Message> q;
    q cond(q::session_id == ssid);
    if (cursor != nullptr) {
        cond = cond && (q::create_time <  cursor->create_time() ||
                       (q::create_time == cursor->create_time() &&
                        q::message_id  <  cursor->message_id()));
    }
    return fetchPage(cond, count);
}
```

★ 我另外做的一件**纵深防御**:数据库账号是专用的 `chat_im`,只授予 `chat_im.*` 上的最小权限,不用 root。注入的前提是"能拼进去",但拼进去之后**能干多大坏事取决于账号权限**。

**验证**:参数化本身没法用一条测试"证明",但 `EmojiSurvivesTheWholePath` 和 `SearchDoesNotLeakAcrossSessions` 会在任何一处退回字符串拼接时立刻炸(特殊字节 + 会话隔离)。

---

### 4. 打开一次 App ≈ 150 次 RPC,响应大 9000 倍

这条有两个独立的问题,叠在同一条读路径上。

**(a) 跨服务 N+1**

```cpp
// server/friend/source/friend_server.hpp:334, 343
// 好友服务渲染会话列表时,每个会话单独调一次
GetRecentMsg(chat_session_id = ssid, msg_count = 1);
```
50 个会话 = 50 次 RPC,而每次 `GetRecentMsg` 内部**还各自发起自己的批量调用**(`_GetUser`、`_GetFile`),于是 ≈ **150 次跨进程调用只为渲染一屏**。

★ 反差点:**批量接口是有的**(`GetMultiUserInfo`/`GetMultiFile`),但被放在了**循环里面**,每次只带一个元素。「有批量接口」≠「用对了批量接口」。

**(b) 响应内联附件本体**

```cpp
// server/message/source/message_server.hpp
_GetFile(rid, file_id_lists, file_data_lists);        // 把本体全下载下来
...
message_info->mutable_message()->mutable_image_message()
    ->set_image_content(file_data_lists[msg.file_id()]);   // ← 塞进响应
```

**我的做法**:
1. 新增批量 RPC `GetSessionsLastMsg(repeated chat_session_id)`,150 → **1**;
2. 响应**只带 `file_id`**,客户端按需自取;
3. 组装时**去重 → 一次批量 → map 回填**(单聊无论多少条消息,distinct 发送者永远只有 2 个)。

**实测数字**(`ResponsesCarryIdsRatherThanAttachmentBytes` 直接打印):
```
[ SIZE ] 20 image messages: 4474 bytes with ids, ~40 MB if bytes were inlined (9375x)
```
而且那 40 MB 在内存里**至少两份**(文件服务的响应 + 组装中的响应),**每个并发请求各一份**。

**验证**:`LastMessageOfManySessionsTakesOneCall`(用桩的 `calls()` 计数器断言 5 个会话只发生 1 次上游调用)、`SenderProfilesAreFetchedInOneBatchCall`、`ResponsesCarryIdsRatherThanAttachmentBytes`。

---

### 5. 写顺序反了 + ES 失败没有补偿

**原版**:文本消息**先写 ES**,失败就 `return`——MySQL 那一步根本走不到。

```cpp
// server/message/source/message_server.hpp — onMessage
case MessageType::STRING:
    ret = _es_message->appendData(...);          // ← 先写派生数据
    if (ret == false) {
        LOG_ERROR("文本消息向存储引擎进行存储失败！");
        return;                                   // ← MySQL 那步走不到了
    }
    break;
...
ret = _mysql_message->insert(msg);                // ← 真相反而在后面
```

**后果**:ES 一挂,消息**哪儿都没存**,而且(叠加缺陷 1)还被 ack 删了 —— **一次搜索故障变成彻底的数据丢失**。

**我的做法**:先 MySQL(真相)后 ES(派生),ES 失败**不影响** ack,但要**记进 backlog 表**。

```cpp
// myim/message/source/message_service.hpp — onMessage
const DbResult db = _messages->insertWithRetry(row);   // ① 真相先落
switch (db) { ... }
if (type == MessageType::TEXT) {                       // ② 派生后写
    std::string why;
    if (indexMessage(m, &why) == false) {
        // 故意不返回 Retry:消息已经安全了,requeue 会重跑插入;
        // 而且 ES 若是真挂了而非抖动,每条消息都会无限弹回。
        _backlog->record(mid, why);
        LOG_ERROR("{} stored but not indexed ({}); recorded in backlog", mid, why);
    }
}
```

★ **规则一句话:没有跨存储事务时,顺序是唯一的工具——先写重建不了的,再写重建得了的。**

★ **backlog 表是这条里我最想讲的一点**:只 `LOG_ERROR` 等于没记,**没人会去 grep 一行日志**。写进表里它才变成**可计数的待办**,监控能对它告警、修复任务能消费它。

**验证**:`IndexFailureLeavesTheMessageStoredAndRecordsRepairWork`(ES 指向死端口 → 消息**仍然入库** + backlog 有记录 + 返回 `Ok`)。

---

### 6. 关停时的悬垂指针,以及 SIGTERM 根本不触发关停

**原版**:`start()` 只有一行,没有任何关停逻辑。

```cpp
// server/message/source/message_server.hpp
void start() { _rpc_server->RunUntilAskedToQuit(); }
```

而所有权是错配的:
```cpp
MessageServiceImpl *msg_service = new MessageServiceImpl(...);
_rpc_server->AddService(msg_service, SERVER_OWNS_SERVICE);   // brpc 拥有它,析构时 delete
auto callback = std::bind(&MessageServiceImpl::onMessage, msg_service, ...);
_mq_client->consume(_queue_name, callback);                  // MQ 事件循环线程持有裸指针
```

`MessageServer` 的成员声明顺序是 `_mq_client` 在前、`_rpc_server` 在最后 → **C++ 按声明逆序析构** → `_rpc_server` 先析构 → `~Server()` 把 service `delete` 掉 → 之后才轮到 `_mq_client` 停事件循环。**这中间只要 MQ 再投递一条消息,就是往已释放内存里派发。**

⚠️ 最坏的是:**这个 bug 的存亡取决于两个成员变量的声明顺序**,谁哪天整理一下成员列表行为就变了,而且只在关机+有流量时才炸。

**我的做法**:显式的四步关停,**不用 `RunUntilAskedToQuit()`**(它自己会 Stop+Join,不给你留任何排序的位置)。

```cpp
// myim/message/source/message_server.hpp
void shutdown() {
    if (_stopped.exchange(true)) return;
    if (_reg_client) _reg_client->unregister();   // ① 先别让人往我这儿路由
    if (_shutdown_grace_ms > 0) std::this_thread::sleep_for(...);  // ② 给 watcher 传播时间
    if (_mq_client) _mq_client->stop();           // ③ ★ 停消费并 join 线程
    if (_rpc_server) { _rpc_server->Stop(0); _rpc_server->Join(); }  // ④ drain 在途请求
}
```
`stop()` 会 **join** 事件循环线程,所以这行之后 MQ 侧**再也不可能**调进服务对象。

★ **然后我撞上了真正的坑**:brpc 的 `--graceful_quit_on_sigterm` **默认是 false** —— 它只接管 SIGINT。而 `docker stop` / `kubectl delete` / `systemctl stop` 发的**全是 SIGTERM**,进程被当场终止,上面这套顺序**在真实部署里一次都不会执行**。

```cpp
// myim/message/source/message_server.cc
google::SetCommandLineOptionWithMode("graceful_quit_on_sigterm", "true",
                                     google::SET_FLAG_IF_DEFAULT);
```

**这个 bug 是被测试逼出来的,过程本身比结论值钱**:我写了个集成测试测"主动摘除应该比等租约过期快",跑出 **2275ms**。这个数字**卡在 3s 租约 TTL 底下**——断言写松一点(<2800ms)就直接通过了,**而它当时什么都没测到**。去翻日志发现桩进程**根本没打摘除日志**,才顺出真因:那个"下线事件"其实是租约过期。修完 **48ms**,断言收紧到 1000ms。

**验证**:`AGracefulStopWithdrawsFromEtcdWithoutWaitingForTheLease`;关停顺序另用 **ASan** 验证——带真实流量(24 轮发布 + 读)跑两轮,SIGTERM 打断,**0 报告**。

---

### 7. 队列和消息**都不持久化** —— broker 重启,消息和队列一起消失

★ **这一条是 2026-08-04 设计转发服务时才发现的,而且它同时存在于原版和我自己已经跑绿了 80 项测试的实现里。** 见本节末尾「自己查出来的三条」。

原版(以及我照抄的封装)是这么声明队列的:

```cpp
_channel->declareQueue(queue, args)          // ← 只传了 args
_channel->publish(exchange, routing_key, msg)  // ← 裸字符串
```

AMQP-CPP 的重载(`/usr/include/amqpcpp/channel.h:302`)是:

```cpp
declareQueue(name, const Table &arguments) { return ...declareQueue(name, 0, arguments); }
                                                                        ↑ flags = 0
```

**`flags = 0` 就是 transient。** `AMQP::durable` 这个常量在 `flags.h:23` 摆着,两份代码里**一次都没出现过**;交换机同理。`publish` 不带 `Envelope`,消息也就没有 `delivery_mode=2`。

**后果:RabbitMQ 一重启,队列本身消失,里面所有未消费的消息随它一起消失。** 而客户端早已收到「发送成功」。

⚠️ **两个洞必须一起补,只补一个等于没补**:durable 队列装 transient 消息 → 重启后队列还在、消息没了;persistent 消息放在 transient 队列 → 队列都没了。

**我的修法**:四个实体(交换机、队列、死信交换机、死信队列)全部 `AMQP::durable`,`publish` 改走 `AMQP::Envelope` + `setPersistent()`。

★ **顺带撞出一个只有真去做才知道的坑:得换名字。** 持久化和死信参数一样,是**声明时固化、事后改不了**的属性 —— 重新声明一个已存在实体但属性不同会 `PRECONDITION_FAILED`,而 `declareComponents` 的错误处理是 `abort()`。**所以沿用旧名字不是「升级失败」,是新版本二进制在启动时崩溃循环。** 我把四个实体的默认名加了 `_v2` 后缀,配置文件里写清了原因。

**验证**(不是靠测试通过推断,是直接查 broker):

| 查什么 | 结果 |
|---|---|
| `rabbitmqctl list_queues name durable` | 改动前几次运行留下的 `t_q_1785622692…1785627557` 全是 **false**;改动后那次的 `t_q_1785903163` 是 **true** |
| 服务的正式队列 | `chat_im_msg_queue_v2` / `chat_im_msg_dlq_v2` 都是 **true** |
| 一条真实流经死信路径的消息 | 管理 API 查出 `"delivery_mode": 2`,`x-death` 头显示来自 `chat_im_msg_exchange_v2` |

⚠️ **仍然没修的那一半**:`publish` 返回 `true` 只表示「交给了本地 AMQP 库的发送缓冲」。**persistent 覆盖的是「broker 收下之后重启」,不覆盖「broker 收下之前崩溃」** —— 那一段要 publisher confirms,我没做(见五角度笔记 16 号第八节)。

---

### 其他已修的缺陷(较小,但都是真的)

| # | 原版 | 后果 | 我的做法 |
|---|---|---|---|
| 8 | `int64_t file_size;` **未初始化**(`message_server.hpp:266`),第 328 行对**所有类型**无条件 `msg.file_size(file_size)` | 文本/图片/语音消息的 `file_size` 列写进**不确定值**(还从 int64 窄化到 `unsigned int`) | 列本身可空;只有 FILE 类型才赋值 |
| 9 | `user_lists[msg.user_id()]` / `file_data_lists[msg.file_id()]` 用 `operator[]` | 上游批量只返回部分 id(**批量语义里完全合法**)时,**默认构造一个空 UserInfo** → 消息带着一个没名字没 id 的发送者返回,`success=true`,日志里一个字都没有 | 一律 `find()`;缺了就只填 id 并置 `partial=true` |
| 10 | `ESSearch` **从不设 `size`** | ES 默认只返 **10 条**,不报错不告警 —— **静默截断**,用户搜一个常见词永远不知道还有 400 条 | `size` 做成**构造函数必填参数**,没有默认值;并用 `size+1` 探测 `has_more` |
| 11 | `ESIndex::create()` 调的是 `_client->index(name, type, id, body)` | 那是 **PUT 一个文档**,不是建索引。**mapping 从头到尾没生效过**,索引是被第一条数据动态建出来的,`ik_max_word` 分词器从未起作用,索引里还躺着一个 `_id=default_index_id` 的垃圾文档 | 改用 `performRequest(PUT, name, body)`;`resource_already_exists_exception` 视为成功(重启要可重复) |
| 12 | 承上:mapping 里 keyword 字段也带了 `analyzer`,不可搜字段用 `enabled: false` | **即使把 create 修对了,这份 mapping 也会被 ES 整份拒绝**(`unknown parameter [enabled] on mapper [...] of type [keyword]`)—— 我自己就先踩了一次 | `analyzer` 只给 `text`;不可搜用 **`index: false`** |
| 13 | `range()` **没有 ORDER BY、没有 LIMIT** | 顺序由 InnoDB 决定(讲义里明确要求按时间序);时间范围一宽就把整个会话返回来 | 统一走 `fetchPage`:复合索引序 + `LIMIT count+1` |
| 14 | 上游失败 → 整个请求失败(`_GetUser` 失败就 `err_response`) | 用户服务挂了,**聊天记录一条都读不出来**——而消息是本服务自己的数据,完好无损 | 降级:照常返回消息,置 `partial=true`,只是没有昵称 |
| 15 | `DEFINE_string(mysql_cset, "utf8", ...)` | MySQL 的 `utf8` 是 `utf8mb3` 别名,**存不了 emoji**;即使列是 utf8mb4,连接字符集这一步也会失败(errno 1366)。IM 里这不是边角情况 | `utf8mb4`,并有测试守着 |
| 16 | `DEFINE_string(mysql_pswd, "123456", ...)` **写在源码里** | 密码进了版本历史,**删掉也删不掉历史**;改用命令行传也不行——`ps` 能读到任何进程的 argv | 走 gitignored 的 flagfile,仓库里只提交 `.example` 模板 |
| 17 | 没有 `setQos`(prefetch) | broker 会把整个积压一次性推给消费者,全堆在客户端内存里 —— **停机后恢复直接 OOM** | `setPrefetch(16)` |

---

### ★ 2026-08-04:三条是在**我自己**已经跑绿的代码里查出来的

这三条值得单独标出来,因为它们不是「读原版发现的」,而是**设计转发服务时回头审自己的实现发现的** —— 当时这个服务已经 80 项测试全绿、已经提交:

| 洞 | 为什么测试没抓到 |
|---|---|
| 队列/消息都不持久化(§一.7) | 测试从不重启 broker。**测试覆盖的是逻辑,不是运维事件** |
| `file_id` 没有长度校验 | `validateEnvelope` 给 `message_id`/`chat_session_id`/`user_id` 都查了 `kMaxIdLen`,**`file_id` 漏了一个**。超长 → MySQL 1406 → 归类为 `Reject` → 进死信 → 客户端早已收到「发送成功」 |
| 文本正文没有长度上限 | `_content` 是 `TEXT`(65,535 字节),**同一个静默丢失路径** |

★ **共同点:三条都是「客户端收到成功、消息进死信或随 broker 消失」。** 我原先的注意力全在「消费失败要不要重投」上,却没检查**哪些输入压根到不了那一步**。

▎面试话术:「我修完存储服务、80 项测试全绿之后,在设计下一个服务时回头审了一遍,又找出三个洞,**全是同一个失败模式**:客户端收到『发送成功』,消息却进了死信或者随 broker 消失。其中两个是长度校验漏了一个字段 —— 我给三个 id 都加了长度检查,`file_id` 忘了,`content` 也没有。第三个是队列压根没声明成 durable。**测试没抓到是有原因的:测试覆盖的是逻辑,不覆盖『broker 重启』这类运维事件,也不会去试超长输入。** 这件事让我记住了一条:**做完一个服务不等于审完它,而最好的复审时机是设计它的上游/下游的时候** —— 那时你正好在从外面看它。」

---

## 二、我补的健壮性增强(原版没有,不算"缺陷")

| 项 | 原版 | 我的做法 | 为什么 |
|---|---|---|---|
| **错误分类** | `catch(...) { return false; }` | `DbResult{Ok/Duplicate/Retry/Reject/Systemic}` + `classifyMysqlError()` 纯函数 | 一个 bool 把"DB 忙,50ms 后重试""这行永远写不进去""schema 错了"压成同一位,**而且是在决策代码看到它之前压掉的** |
| **三级重试** | 无 | 本地 0/50/150ms → 队列 requeue → 死信 | **机制要和故障时长匹配**。本地重试睡在事件循环线程上,睡久了心跳会断 |
| **Systemic 熔断进程** | 无 | 连续 5 次 `Systemic` → `abort()` | schema 不匹配对**每条**消息都一样:重试是空转,死信是把一天的生产数据静静倒进 DLQ。**只能停机被发现** |
| **幂等** | 无 | `message_id` UNIQUE;1062 归类为 `Duplicate`,消息表把它当成功 | at-least-once 下**重复投递是设计的一部分**。⚠️ 解读权留给调用方:1062 对别的表可能意味着"用户名被占用" |
| **上游熔断** | 无 | `common/breaker.hpp`,Closed/Open/HalfOpen,**半开只放一个探针** | 降级只解决"不失败",**每次降级仍要付一个完整的 connect+timeout**,占着 RPC 工作线程。熔断把它变成纳秒 |
| **熔断只算传输失败** | — | 业务错误(`success=false`)算**成功** | 往返是通的,没有堆积要防;对业务错误熔断 = 让一个调用方的坏请求把健康依赖对所有人禁用 |
| **启动门禁** | 无(ES 建索引返回值直接丢弃) | MySQL 探测失败→拒绝启动;ES 验不了→启动但**暂停索引**+30s 自愈重试;用户服务→不设门禁 | **依赖性质不同,反应就该不同**。尤其 ES:不能硬写,写一个不存在的索引 ES 会**自动建一个猜出来的 mapping**,而 mapping 事后改不了 |
| **游标分页** | `cur_time` 字段**声明了从没读过** | `(create_time, message_id)` 复合游标 + `has_more` | `create_time` 不唯一,按它排**不是全序**:`<` 跳过同一时刻的全部,`<=` 全部重来一遍。⚠️ 换成毫秒后**这个 tiebreaker 依然必需** —— 精度只让碰撞变稀有,而「稀有」是正确性 bug 最坏的属性:能过掉每一次测试,只在最活跃的群里出现 |
| **时间戳用毫秒**(2026-08-04) | 秒级 | 毫秒;单位由 `common/utils.hpp` 的 `nowMs()` 一处决定 | 秒级会把**唯一一个用户真能察觉的场景**(同一个人间隔几百毫秒连发两条)整个抹平 → 排序键打平 → 顺序由随机的 `message_id` 决定 → 两句话一半概率颠倒。★ 但**不能说这样就"修好了顺序"**:能否正确排序取决于「真实间隔 vs `max(精度, 时钟偏差)`」,毫秒只是**把瓶颈从精度换成了时钟偏差**,换不掉。保证边界写进了 `message.proto` |
| **输入长度上限**(2026-08-04) | 无 | `file_id ≤ 64` 字节、文本正文 `≤ 8 KiB`,超了归 `Reject` 进死信并**打出具体原因** | 见 §一 末尾。⚠️ 只查**自己列宽装不装得下**,**不查 `file_id` 的格式** —— 格式是文件服务的知识,写进这里等于它改一次命名规则、这个进程就在运行时开始拒绝合法 id,而报错还指向错的服务 |
| **复合索引** | 两个单列索引 | `(session_id, create_time, message_id)`,并**删掉冗余的单列 session_id 索引** | 排序白嫖索引序,不用 filesort;多一个索引多一份写放大 |
| **降级可见** | 响应只有 `success` | 每个列表响应都有 `count/cursor/has_more/partial` | 没有 `partial`,"上游挂了所以昵称空"和"这人本来就没昵称"在客户端看来一模一样。**沉默降级比报错更糟** |
| **主动摘除注册** | 只有租约(TTL 3s) | `Registry::unregister()` + grace 间隔 | TTL 是**检测延迟**;计划内停机没理由让别人等一个超时。实测 **48ms vs 3000ms** |

---

## 三、测试的重写

| | 原版 | 我的 |
|---|---|---|
| 形态 | 1 个 `message_client.cc`(166 行)+ 2 个手工 main(`es_test` 33 行 / `mysql_test` 61 行) | 三层:`message_unit_test` / `message_direct_test` / `message_client` |
| 数量 | 3 个打印函数 | **82 项断言用例** |
| ⚠️ 是否真的在跑测试 | **`main` 里没有 `RUN_ALL_TESTS()`** —— 硬编码调 3 个函数,把结果 `cout` 出来人眼看 | gtest 正常注册与运行 |
| 数据 | 硬编码 `"会话ID1"`、`"盖浇"`、2024 年的日期 | 每个 case 自己 mint 会话 id、自己清理 |
| 顺序依赖 | 有(且依赖库里已存在的数据) | 无,任何 case 可单跑 |
| 失败路径 | **完全没测** | 毒消息 / DB 分类 / ES 挂 / 上游挂(传输+业务+部分) / 越权 / 未认证 |
| 上游 | 需要真实的 user、file 服务 | 可脚本化的契约桩(`Normal/Transport/Business/Partial` 四种模式 + `calls()` 计数器) |
| 并发 | 无 | `ConcurrentWritesAllLandExactlyOnce` / `ConcurrentReadsDoNotCrashOrCorrupt` |
| 关停 | 无 | ASan 带流量 SIGTERM,两轮 0 报告 |

★ **一个我觉得值得单独说的测试设计**:我把"是不是毒消息""这一页最多能要多少行""游标在哪一边"这类**判断**抽成了 `message_policy.hpp` 里的**纯函数**——没有 DB、没有时钟、没有网络。于是最值得穷举的东西**不需要架起三个服务器就能测**(41 项单测里 33 项属于这类,全部毫秒级)。熔断器同理:**时钟可注入**,8 项状态机测试里没有一次 sleep。

★ **另一个**:契约桩比"真服务"更有价值的地方在于**它能被杀掉**。`message_client` 里的用户服务桩是**它自己 fork 出来的子进程**——`SIGKILL` 模拟崩溃(不摘除,等租约过期)、`SIGTERM` 模拟计划内停机(摘除)。"上游没了"不是 mock 能演得像的模式。

⚠️ 测试本身也出过两次错,都值得记:
1. `uniqueSession()` 用 gtest 测试名拼 id,长度超了 `VARCHAR(64)` → MySQL 1406 → 被我自己的 `classifyMysqlError` 正确归类为 `Reject`。**分类逻辑按设计工作了**。修法:截断标签,并**顺手给 `validateEnvelope` 加了 id 长度校验**——数据库报"data too long"完全不指向是哪条消息的哪个字段。
2. 上面 §一.6 那个"通过了但什么都没测到"的断言。

---

## 四、有意保持一致的地方(以及为什么不改)

| 保留 | 为什么不改 |
|---|---|
| **三层类结构**(Impl / Server / Builder) | 职责切得干净:业务逻辑、进程生命周期、装配与完整性检查。整个项目统一,新服务照抄骨架就行 |
| **注册放在最后一步** | ★ 原版这点是对的,而且值得学:注册的含义是"我现在能接流量了",早注册一秒就多一秒的窗口让调用方发现一个还没 listen 的节点 |
| **`brpc::ClosureGuard rpc_guard(done)`** | RAII 兜底回包。任何提前 return 都不会漏掉 `done->Run()`,这是 brpc 异步回包的正确用法 |
| **两级检查 `cntl.Failed()` + `rsp.success()`** | 传输层和业务层是两回事,少查一个都会误判 |
| **MQ 单消费者** | 它换来的是**会话内消息有序**,而有序是这个系统最不该丢的性质。要提吞吐应该按 `chat_session_id` 分区,而不是简单多开 |
| **ES 只索引文本** | 附件引用里没有可全文检索的东西 |
| **`message_id` 用 UUID + 双主键(自增 id + UNIQUE message_id)** | 落盘前(WS 推送、入队)就要用这个 id,自增主键做不到;自增 id 留给 InnoDB 做聚簇索引,顺序插入不裂页 |
| **`GetHistoryMsg` 的时间区间闭区间语义** | 讲义就是这么定义的,客户端按这个理解在写。**契约语义的改动成本远高于收益** |
| **etcd 路径与服务名约定**(`/service/xxx_service/instance-N`) | 跨服务约定,单方面改就是把自己从系统里摘出去 |

★ 这一节不是凑数:只列"我改了什么"像在挑刺,把"哪些我判断原版是对的、所以保留"写清楚,才说明这是**有判断的取舍**。

---

## 五、工程约定上的替换(无优劣)

| | 原版 | 我的 | 说明 |
|---|---|---|---|
| 命名空间 | `bite_im` | `chat_im` | — |
| 注释/日志语言 | 中文 | **英文** | 北美求职作品集 |
| 构建 | Makefile | CMake | 统一整仓 |
| 时间表示 | `boost::posix_time::ptime` → `TIMESTAMP` | `long long` 秒 → `BIGINT` | 顺带**去掉了 boost 依赖**,并且和 ES 里的 `long` 类型一致 —— 两边不会因为时区解释不同而分叉 |
| `MessageContent` | **同时**有 `message_type` 枚举**和** oneof | **只有 oneof**,类型从 `body_case()` 派生 | 两份真相就会有分歧的一天。让非法状态无法表示 |
| 消息信封 | 直接发 `MessageInfo` | `MessageEnvelope{request_id, MessageInfo}` | 异步链路上 `request_id` 是唯一的追踪抓手 |
| 测试命名 | `range_test` / `recent_test` | 句子式:`OnePoisonMessageDoesNotBlockTheOnesBehindIt` | 失败时测试名本身就是报告 |
| ES 索引名 | 硬编码 `"message"` | flag `--es_index`,测试用独立索引 | 测试不污染生产索引 |

---

## 六、面试怎么讲这些差异

▎**总起(30 秒)**
「消息存储服务是这个项目里我改动最大的一个。它是唯一一个**同时有两个入口**的服务:对外三个查询 RPC,对内从 RabbitMQ 消费落盘。我在上面修掉了 6 处重大缺陷——两个安全洞、一个静默丢消息、一个三数量级的性能问题、一个写顺序错误、一个只在关机时出现的悬垂指针,另外补了熔断、启动门禁、有序关停这些原版完全没有的东西。测试从 3 个打印函数扩到 82 项。」

▎**如果只讲一个,讲可靠性链(A 档)**
「原版的消费回调返回 `void`,框架收到返回就无条件 ack——**处理成没成功,框架根本看不见**,所以存储失败消息照样被删。broker 给的是 at-least-once,消费端用成了 at-most-once。我改成三态:成功 ack、瞬时失败重回队列、**消息本身有问题的直接进死信**——毒消息如果无脑 requeue 会把单线程消费者彻底卡死,后面所有消息都进不来。配套三件事:重试**按故障时长分三级**、幂等用 `message_id` 唯一键、写顺序**先 MySQL 后 ES**,因为没有跨存储事务时顺序是唯一的工具。」

▎**如果问"最难的 bug"——讲 SIGTERM,因为它的价值在过程**
「我写了个集成测试,测'主动从 etcd 摘除应该比等租约过期快'。跑出来 2275ms,而租约 TTL 是 3 秒——**这个数字卡在 TTL 底下,断言写松一点就通过了**。我觉得不对劲去翻日志,发现桩进程根本没打摘除日志,那个'下线事件'其实是租约过期。真因是 brpc 的 `graceful_quit_on_sigterm` **默认 false**,SIGTERM 走系统默认动作把进程当场杀了,我写的整套有序关停一行都没执行。而所有容器运行时停进程发的都是 SIGTERM——**也就是说这套关停逻辑在真实部署里一次都不会跑**。修完 48ms。
这件事对我的意义是:**一个通过的测试不等于一个有效的测试**。断言的边界要贴着'我期望的机制'来定,而不是贴着'反正能过'。」

▎**如果问"一次技术取舍"——讲客户端直传**
「我把附件本体从 MQ 链路里拿掉了,改成客户端直传文件服务、消息只带 file_id。收益很清楚:MQ 不再搬几 MB 的二进制,消息服务在写路径上**完全不依赖文件服务**。但我得诚实说代价:**故障没有消失,只是从异步段挪到了同步段**——文件服务挂了,用户在上传那一步就会失败。区别在于**这个失败用户当场看得见、可以重试**,而原来是消息静静地丢在后台。」

▎**如果问"一次判断失误"**
「复盘的时候我说这个服务要处理 MySQL 死锁重试,被追问'哪里会死锁',我才意识到**这个服务基本不会死锁**——写路径就是单条 INSERT,读路径是索引查询,没有多行事务。现实里真正常见的瞬时错误是 **errno 2006**:MySQL 会关掉空闲超过 `wait_timeout` 的连接,连接池里的连接在服务端早就死了、客户端还以为活着。**症状是服务跑了一晚上没事,早上第一个请求失败,重试立刻就好。** 我把这个具体错误码放进了分类表,而不是笼统地说'瞬时错误'。」

---

## 七、自测

- [ ] 无条件 ack 为什么等价于 at-most-once?三态分别对应哪个 AMQP 动作?
- [ ] `reject(tag, true)` 为什么是错的?正确写法是什么?
- [ ] 为什么授权只能在存储服务做,网关做不了?`isMember` 出错时为什么必须返回 false?
- [ ] 原版 `recent()` 和 `range()` 的写法差在哪?为什么只有一个能被注入?
- [ ] "打开一次 App"为什么是 150 次 RPC?批量接口明明存在,问题出在哪?
- [ ] 20 条图片消息,只带 id 和内联本体分别是多大?为什么内存里不止一份?
- [ ] 为什么必须先写 MySQL 再写 ES?ES 失败为什么不能返回 Retry?
- [ ] backlog 表比 `LOG_ERROR` 强在哪?
- [ ] 关停时的悬垂指针是怎么形成的?为什么说"取决于成员声明顺序"很危险?
- [ ] `graceful_quit_on_sigterm` 的默认值是什么?不改会怎样?我是怎么发现的?
- [ ] `operator[]` 回填会造成什么后果?为什么日志里看不到?
- [ ] 原版 `ESIndex::create()` 实际发出的是什么请求?造成了什么?
- [ ] 我保留了原版哪些做法?各自的理由是什么?(至少说 3 个)
