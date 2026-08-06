# TransmitServer:我的实现 vs 原版

> **对比对象**:我的 `myim/transmit`(命名空间 `chat_im`)↔ 老师的 `server/transmite`(命名空间 `bite_im`)
> **完成日期**:2026-08-04 &nbsp;|&nbsp; **测试**:18 单元 + 11 直连集成 + 8 端到端 = **37 项全绿**
>
> 这篇只记**差异**。服务本身的设计逻辑(五角度 + A1 深挖)见 [`../16-transmite.md`](../16-transmite.md)。

---

## 零、一句话总结

原版 `TransmiteServiceImpl::GetTransmitTarget` 一共 **51 行**,我重写后连注释约 160 行、去掉注释约 60 行。功能骨架一致(查成员 → 组装 → 入队 → 返回),但我**修掉了 8 处重大缺陷**(1 个安全漏洞、2 个静默丢消息、1 个重复消息、1 个错误的降级判断、1 个确定性乱序,外加 2 个在我自己的 `common/mq.hpp` 里查出来的线程模型缺陷),**补了 8 项原版完全没有的设施**,并把测试从「4 个手工打印函数、`main` 里注释掉三行只留一行」重写成「37 项、三层分层、覆盖失败路径」。

★ **最值钱的一条**:原版这个 RPC 叫 `GetTransmitTarget`(一个 Get),实际上它铸新 id + 写队列。而 brpc 信道默认 `max_retry=3`,**框架把一个非幂等接口当幂等接口在重试**。我把 `message_id` 从随机改成确定性派生,让存储服务**早已存在**的唯一键第一次真正生效 —— 存储服务一行没改。

⚠️ **两个必须说清的范围差异:**

1. **我不调用户服务。** 原版第 2 步是「从用户子服务获取发送者用户信息」,我**明确没做**,理由见 §一.4。这是本服务偏离课件最大的一处。
2. **`myim/transmit` vs `server/transmite`**:老师的目录名是 `transmite`(英文里没有这个词)。作品集里我用正确拼写 `transmit`;笔记文件名保留 `16-transmite.md`,因为它讲的是课件里那个服务。

---

## 一、★ 我修掉的原版缺陷

### 1. 非幂等的 RPC + 框架自动重试 = 重复消息

**原版**:

```cpp
// server/transmite/source/transmite_server.hpp
MessageInfo message;
message.set_message_id(uuid());                                  // ① 铸新 id
...
bool ret = _mq_client->publish(_exchange_name,
                               message.SerializeAsString(), _routing_key);  // ② 写队列
```

```cpp
// server/common/channel.hpp:23
options.max_retry = 3;
```

**后果**:

```
实例 A: message_id = uuid() = "3f2a-..."  → publish 成功
实例 A 被滚动更新掉 / 连接被重置 → 响应没送回去
brpc 看到 ECONNRESET(在重试白名单里)→ 自动重发到实例 B
实例 B: message_id = uuid() = "8c11-..."  ← 新的
⇒ 存储服务收到两条不同 id 的消息,UNIQUE(message_id) 一次都没撞上,两行都入库
```

★ **最要命的地方不是"会重复",是"我在存储服务做的幂等一次都不会被触发"** —— 那个键是**在被重试的操作内部生成的**,重试就换一个值。机制不是没做对,是**根本没机会生效**。

> 精确一点(查 `brpc/retry_policy.cpp:25-43` 确认):白名单里**没有** `ERPCTIMEDOUT`(源码注释 `// This is not timeout of RPC.` 就是在澄清这个),但**有** `ECONNRESET / EEOF / EFAILEDSOCKET / ELOGOFF / ELIMIT` —— 恰好是「服务端很可能已经干完了,只是响应没回来」的那些场景。

**我的修法**:契约加 `client_msg_id`(客户端生成、重发保持不变),`message_id` 改成**确定性派生**:

```cpp
// myim/transmit/source/transmit_policy.hpp
message_id = hex(sha256(chat_session_id ‖ '\0' ‖ sender_id ‖ '\0' ‖ client_msg_id))[0..32]
```

**存储服务一行没改** —— 它的 `message_id` UNIQUE 约束、`classifyMysqlError` 把 1062 归成 `Duplicate`、`insertWithRetry` 把 `Duplicate` 折叠成 `Ok`,三块早就都在,只是从来没被触发过。

四个设计细节:

| 细节 | 理由 |
|---|---|
| 派生输入含 **`sender_id`** | ⚠️ **为安全,不为唯一**。`client_msg_id` 是客户端可控输入;直接当主键,客户端就能**占坑**让真实消息永远插不进去(覆盖不了 —— 唯一键冲突是插入失败不是替换 —— 但拒绝服务够了)。**不可信输入不能直接成为主键** |
| 派生输入含 `chat_session_id` | 转发同一个 `client_msg_id` 到别的会话必须是新消息,不能被当重复吞掉 |
| 分隔符 `'\0'` | 裸拼接会让 `("ab","c")` 和 `("a","bc")` 撞在一起 —— 人为造的碰撞 |
| 截到 **32** hex | `kMaxIdLen = 64`,超长会被 `validateEnvelope` 判毒消息进死信。SHA-256 的 hex 正好 64,**顶着上限不留余地** |

**调用方配套 `cntl.set_max_retry(0)`** —— 和派生 id **互补不重复**:派生 id 让重试**无害**,`max_retry(0)` 让框架层的重试**不发生**;而用户手点重发是任何信道设置都拦不住的,只能靠前者。

**守着它的测试**:
- `DeriveId.IsStableForTheSameInputs` / `ChangesWithTheSender` / `ChangesWithTheSession` / `SeparatesFieldsSoConcatenationCannotCollide`(★ 后三条是在证明**某个输入真的参与了哈希** —— 漏一个是静默的,id 照样长得很正常)
- `TransmitTest.ResendingWithTheSameClientKeyYieldsTheSameMessageId`
- ★ `E2ETest.ResendingWithTheSameClientKeyStoresExactlyOneMessage` —— **跨两个进程**:发两次,存储侧只有 1 条

---

### 2. 成员列表的双重身份:写路径没有任何授权(安全)

**原版**:

```cpp
// 查出了会话所有成员
auto target_list = _mysql_session_member_table->members(chat_ssid);
// ...然后只把它当投递目标用,从没问过「uid 是不是成员」
```

**后果**:任何**已登录**用户,只要拿到一个 `chat_session_id`,就能以自己的身份往一个自己根本不在的群里发消息 —— 而且这条消息会被**正常持久化、正常推送给全体成员**。

★ 和 15 号笔记里那个读洞对照着讲最有力:读洞是「能**读**任意会话」,这个是「能**往任意会话写**」。而且**数据就在手上** —— 同一次 SQL 既回答「发给谁」也回答「你是不是成员」,原版只用了一半。

**我的修法**:`listMembers()` 一次查询,两个问题都在它上面回答。

```cpp
// myim/transmit/source/transmit_service.hpp
const MemberList members = _members->listMembers(ssid);
if (members.ok() == false)          return fail("chat session membership is temporarily unavailable");
if (members.contains(uid) == false) return fail("not authorized for this chat session");
```

拒绝信息**故意含糊且统一**,不回显会话 id —— 能区分「会话不存在」和「你不是成员」的调用方就能枚举出哪些会话 id 真实存在。

**守着它的测试**:`TransmitTest.ANonMemberCannotPostAndNothingIsPublished`(还断言 errmsg 里不出现会话 id,以及**队列里一条都没有**)、`E2ETest.ANonMemberIsDeniedByTheServerAndStoresNothing`。

---

### 3. 「成功但零投递」—— 查询失败和空会话长得一模一样

**原版**:

```cpp
// server/common/mysql_chat_session_member.hpp
std::vector<std::string> members(const std::string &ssid) {
    std::vector<std::string> res;
    try { ... } catch (std::exception &e) {
        LOG_ERROR("获取会话成员失败:{}-{}！", ssid, e.what());   // ← 只 log
    }
    return res;   // ← 异常时返回空 vector
}
```

调用处**没有任何检查**,照样 publish、照样 `set_success(true)`。

**后果**:

```
MySQL 抖一下
  → 客户端看到「发送成功」✅   消息正常入库 ✅   target_id_list 为空 → 一个人都收不到推送 ❌
  ⇒ 成功率 100%、零错误日志,唯一症状是用户抱怨「我发了他没回」
```

★ 这个失败模式的名字叫 **「成功但零投递」**。它比直接报错坏得多,**因为监控上一切正常**。

**我的修法**:三态,而且「查不了」和「不是成员」**用不同措辞传到客户端** —— 因为客户端的正确反应是相反的:

| 结果 | 返回 | 客户端该怎么做 |
|---|---|---|
| 是成员 | 正常发送 | — |
| 不是成员 | `not authorized for this chat session` | **不该重试** |
| 查不了 | `chat session membership is temporarily unavailable` | **应该重试** |

`MemberList::status` 的默认值是 `Unavailable` 而不是 `Ok` —— **fail closed 必须是「你忘了写会得到的那个」,不能是「你要记得去要的那个」**。

**守着它的测试**:`TransmitTest.AnUnreachableDatabaseIsReportedAsUnavailableNotAsDenial`(把成员表指向一个坏端口,断言 errmsg 里有 `temporarily unavailable`)。

---

### 4. 装饰性依赖有否决权 —— 而我的结论是这次调用压根不该存在

**原版**:

```cpp
stub.GetUserInfo(&cntl, &req, &rsp, nullptr);
if (cntl.Failed() == true || rsp.success() == false) {
    LOG_ERROR("{} - 用户子服务调用失败：{}！", request->request_id(), cntl.ErrorText());
    return err_response(request->request_id(), "用户子服务调用失败!");   // ← 整条消息发不出去
}
```

**后果**:用户服务挂了 → **所有人都发不出消息**。而它返回的只是渲染用的昵称头像。原版把一个**装饰性依赖**接成了**关键路径依赖**。

**我的修法比"降级"更进一步:不调。** 决定性的事实(核实过):

```
存储服务落库时,Message row 只存 user_id —— 昵称头像一个字都不存
读历史时,sender 是用 GetMultiUserInfo 现场批量补的
```

**所以这次跨服务调用查回来的昵称,只用于「那一次 WS 推送」,落库时被丢掉,之后永远不会再被用到。**

而且它引入一个**正确性**问题:用户改了昵称 → 实时收到的那条显示旧昵称(写时冻进消息里),刷新拉历史显示新昵称。**同一条消息两个昵称,根因是两条路径用了不同的补全时机。**

连带效果:

| | 结果 |
|---|---|
| 零件 | **不需要服务发现、不需要 ServiceManager、不需要熔断** |
| 热路径 | 全系统 QPS 最高的路径上**没有任何跨服务调用** |
| 一致性 | 补全只有一处,不可能不一致 |
| 顺带 | 去掉了缺陷 5 里那段不确定延迟 |
| 代价 | **明确偏离课件第 2 步**;WS 推送不带昵称,客户端首次见到陌生群成员要自己取(而它本来就需要一份用户资料缓存) |

---

### 5. 时间戳打在一次跨服务 RPC **之后** —— 确定性倒挂

**原版**:

```cpp
stub.GetUserInfo(&cntl, &req, &rsp, nullptr);   // line 61:一次完整网络往返
...
message.set_timestamp(time(nullptr));            // line 69:到这儿才读时钟
```

**「消息到达」和「读时钟」之间夹着一次不确定延迟的网络调用。** 这次调用对消息 1 花 80ms、对消息 2 花 5ms,**先到 50ms 的消息 1 会拿到更晚的时间戳** —— 确定地倒挂,和时钟精度、时钟同步都无关。

**我的修法**:handler **第一行**读时钟,任何 I/O 之前;而且是**毫秒**(`nowMs()`,单位由 `common/utils.hpp` 一处决定)。

★ 但**不能说这样就修好了顺序**。能否正确排序取决于「真实间隔 vs `max(时间戳精度, 时钟偏差)`」,毫秒只是**把瓶颈从精度换成了时钟偏差**,换不掉。保证边界我写进了 `message.proto` 的 ordering 章节,而不是留给人猜。

**守着它的测试**:`TransmitTest.PublishesAWellFormedEnvelopeAndReturnsEveryMember` 断言 `before ≤ timestamp ≤ nowMs()`(毫秒量级 —— 秒级的值会小 1000 倍,而且**照样"能用"**,只是和所有别的东西排序时永远是错的)。

---

### 6. 没有任何输入校验 —— 两条静默丢消息的路径

原版对请求内容**一个字节的检查都没有**。两条后果都是同一个形状:

```
超长文本(TEXT 列 65,535 字节上限) → 入队 → MySQL 1406 → 归类 Reject → 进死信
超长 file_id(VARCHAR(64))        → 入队 → MySQL 1406 → 归类 Reject → 进死信
⇒ 客户端早已收到「发送成功」,消息永远不出现
```

**我的修法**:同步段拦住(文本 8 KiB、`file_id` 非空且 ≤64 字节、`file_size` 非负、oneof 必须有分支)。**故障从看不见的异步段挪到看得见的同步段** —— 发送者当场看到、能改。

★ 上限值放在 `common/message_limits.hpp` **共享**,因为生产者和消费者**必须用同一个数字**:生产者宽于消费者 = 消息通过同步检查、报告成功、然后死在 DLQ。

⚠️ **不校验 `file_id` 的格式** —— 那是文件服务的知识。写进这里等于它改一次命名规则,这个进程就在运行时开始拒绝合法 id,而报错信息指向错的服务。**能校验「我装不装得下」,不能校验「你长什么样」。** `Validate.AcceptsAFileIdThisProjectWouldNotHaveGenerated` 就是守这一条的(断言一个 `S3://bucket/Object_Key.v2` 这样的 id **被接受**)。

---

### 7. ★★ 这一条最值钱:`publish` 从多线程调用会让信道**永久失效**

**原版和我最初的实现都是直接在 RPC handler 里调 `_channel->publish(...)`。**

而 **brpc 把请求分发到多个 worker 线程**,所以 handler ——因而 publish —— 是**并发**调用的。**AMQP-CPP 是单线程设计**:publish 往一个共享的输出缓冲写 AMQP 帧,而**事件循环线程同时在同一条连接上解析入站帧**。

```
4 个线程并发 publish
  → 交错写出的 AMQP 帧流是畸形的
  → broker 关掉信道
  → _state 离开 state_ready
  → 之后【每一次】publish 都返回 false(channelimpl.h:268 的 usable())
```

★ **注意这个故障的形状:不是崩溃,不是消息损坏,而是「服务在第一波并发之后悄悄不再产出了」。** 而且它是**永久的** —— 信道不会自己恢复。

**这是我实测出来的**,不是分析出来的:并发用例第一次跑,60 条消息只成功 4 条,日志里几十行 `failed to publish to exchange`。

```
/home/joey/.../transmit/test/direct_test.cc:377: Failure
Expected equality of these values:
    Which is: 4
    Which is: 60
```

**我的修法**:把 publish 交给事件循环线程执行 —— `publish()` 只把消息推进一个加锁的队列然后 `ev_async_send` 唤醒循环(**`ev_async_send` 是 libev 里唯一被文档保证线程安全的调用**,它就是干这个用的);真正的 `_channel->publish` 在循环线程的回调 `drainPending()` 里做,那是**唯一**碰信道的地方。

三个配套决定:

| 决定 | 为什么 |
|---|---|
| 队列**有上限**(10000) | broker 挂了循环线程就不再排空,无上限队列会把「broker 故障」变成「OOM 被杀」—— **拿一个看得见的故障换一个看不见的** |
| 失败**锁存**成 `_publish_broken` | 信道离开 `state_ready` 后不会自愈,后续每次都会失败。锁存后**下一次调用**就能立刻告诉调用方,而不是让它在日志里发现 |
| `stop()` 先 flush 再断循环 | `publish()` 已经对这些消息返回过 `true` 了,关停时丢掉就是**这个类存在的意义所要防的那种静默丢失** |

⚠️ **语义上的诚实变化**:`publish` 返回 `true` 现在表示「已接受待发布」,比之前的「已交给本地 AMQP 库」还早一步。但**之前那个 `true` 本来也不代表 broker 收到了**,所以保证强度只是往前挪了一格,而不是从"有"变成"没有"。真要确认 broker 收到仍然需要 publisher confirms(未实现)。

**守着它的测试**:`TransmitTest.ConcurrentSendsAllArriveWithDistinctIds`(4 线程 × 15 条,断言 60 条**全部**成功且 id 不重复)。测试里写清了「如果有人把 channel 调用挪回 handler,这个断言会从 60 掉到 4 左右」。

★ **为什么存储服务没踩到**:它只**消费**,而消费回调**本来就是事件循环线程调起来的** —— 所有信道操作天然在同一个线程上。**「同一个封装,消费端安全、生产端不安全」** —— 换一端用,线程模型的假设就变了。

---

### 8. ⚠️ 同样在 `common/mq.hpp`:`MQClient` 无法实例化两次

原版和我照抄的版本都是:

```cpp
_loop = EV_DEFAULT;    // server/common/rabbitmq.hpp:19,以及我的 mq.hpp
```

`EV_DEFAULT` 是**进程级全局单例**,而每个 `MQClient` 都会起一个线程在它上面跑 `ev_run`。**两个 MQClient 同时存在 = 两个线程在同一个 loop 上跑 `ev_run`** → libev 直接断言退出:

```
ev.c:4027: ev_run: Assertion `("libev: ev_loop recursion during release detected", ...)' failed.
```

★ **为什么一直没暴露:之前没有任何代码需要同时开两个。** 存储服务只做消费者,一个就够。转发服务的测试需要 —— **每个用例都要起一个私有队列的消费者去读回它到底发了什么**,于是第一次跑就炸了。

**我的修法**:`ev_loop_new(EVFLAG_AUTO)` 给每个客户端一个私有 loop,析构时先 reset AMQP 对象再 `ev_loop_destroy`(隐式成员析构发生在析构函数体**之后**,会在 loop 已经销毁后才拆连接)。

**教训**:**一个自己起事件循环的类型,必须自己拥有那个循环。** 用进程级单例当私有资源,是「现在只有一个实例」这个偶然事实在替代码撑着。

---

### 其他(较小,但都是真的)

| # | 原版 | 后果 | 我的做法 |
|---|---|---|---|
| 9 | `publish` 失败时打的是 `cntl.ErrorText()` | 那是**用户服务调用**的 controller,那次是成功的 → 日志里是空字符串,完全不指向真正的原因 | 打 `message_id` 和明确的失败原因 |
| 10 | `DEFINE_int32(rpc_timeout, -1, "Rpc调用超时时间")` | 名字叫「调用超时」,实际被赋给 `options.idle_timeout_sec`(**连接空闲超时**),和调用超时毫无关系 | 改名 `idle_timeout`,注释写清 brpc **没有**服务端调用超时 —— 只有调用方知道自己愿意等多久 |
| 11 | `TransmiteServer::start()` 只有 `RunUntilAskedToQuit()` | 无有序关停:etcd key 不摘、在途请求被截断 | 见 §二 |
| 12 | 无任何启动门禁 | MySQL / MQ 连不上照样启动,然后每条消息都失败 | 见 §二 |
| 13 | `DEFINE_string(mysql_pswd, "123456", ...)` 写在源码里 | 密码进版本历史,删掉也删不掉;改用命令行传也不行 —— `ps` 能读任何进程的 argv | gitignored flagfile,只提交 `.example` |
| 14 | `mysql_cset = "utf8"` | MySQL 的 `utf8` 是 `utf8mb3`,**存不了 emoji**,连接字符集这一步就会失败(errno 1366) | `utf8mb4` |

---

## 二、我补的健壮性增强(原版没有,不算"缺陷")

| 项 | 原版 | 我的做法 | 为什么 |
|---|---|---|---|
| **启动门禁** | 无 | MySQL 探不通 → **拒绝启动**;MQ 连不上 → **拒绝启动** | ★ **生产者的门禁和消费者相反**:消费者连不上 broker 只是没活干;**生产者连不上 broker = 消息全部接收、全部推送、一条都不存**,而且外面看着健康 |
| **有序关停** | 无 | 摘 etcd → grace → **停 RPC 并 drain** → **最后**关 MQ | ★ **顺序和存储服务相反**:消费者先停消费(它是工作的来源);生产者的每个在途请求**后面还有一个 publish**,先关 AMQP 通道会让已经受理的请求失败 |
| **接管 SIGTERM** | 无 | `SetCommandLineOptionWithMode("graceful_quit_on_sigterm", "true", SET_FLAG_IF_DEFAULT)` | brpc **默认只接管 SIGINT**;`docker stop`/`kubectl delete`/`systemctl stop` 发的全是 SIGTERM → 上面那套顺序**在真实部署里一次都不会执行** |
| **主动摘除注册** | 只有租约 | `Registry::unregister()` + grace 间隔 | TTL 是**检测延迟**。实测 **123ms**,对比租约 TTL **3s** |
| **消息持久化** | 无 | 交换机/队列 `AMQP::durable` + `Envelope::setPersistent()` | 两个必须一起做,只做一个等于没做 |
| **共享尺寸上限** | 无 | `common/message_limits.hpp` | 生产者宽于消费者 = 消息通过同步检查、报成功、死在 DLQ |
| **成员表下沉 common/** | 在 message 服务里 | `common/session_member_table.hpp` | 两个服务读同一张**借来的**表,它不属于其中任何一个 |
| **纯函数策略层** | 无 | `transmit_policy.hpp`:派生 + 校验,零 I/O | 最值得穷举的部分**不需要架起 MySQL 和 broker 就能测**(37 项里 18 项属于这类,全部毫秒级) |

---

## 三、测试的重写

| | 原版 `transmite_client.cc` | 我的 |
|---|---|---|
| 形态 | 4 个打印函数 | 三层:`transmit_unit_test` / `transmit_direct_test` / `transmit_client` |
| 数量 | 4 个函数,**`main` 里 4 行注释掉 3 行,只跑 1 行** | **37 项断言用例** |
| 是否真在跑测试 | include 了 gtest 并用了 `ASSERT_*`,**但 `main` 里没有 `RUN_ALL_TESTS()`** —— 断言在非测试函数里,失败时行为未定义 | gtest 正常注册与运行 |
| 数据 | 硬编码 `"731f-50086884-0000"`、`"猪爸爸的文件名称"` | 每个 case 自己 mint 会话 id 和成员 |
| 顺序依赖 | 有(依赖库里已存在的会话和用户) | 无,任何 case 可单跑 |
| **是否验证了真正的产出** | ❌ **只断言 RPC 返回 success** | ★ **每个 case 自己起一个消费者**,把发出去的字节读回来断言 |
| 失败路径 | 完全没测 | 非成员 / 未认证 / DB 挂 / 超长正文 / 空 oneof —— 且都断言**队列里一条都没有** |
| 幂等 | 无 | 单测 6 项 + 直连 3 项 + **端到端跨进程 1 项** |
| 并发 | 无 | 4 线程 × 15 条,断言 id 全不重复 |
| 关停 | 无 | fork 一个备用实例,SIGTERM 后测摘除耗时 < 1500ms(实测 123ms) |

★ **这个服务的测试有一个前两个服务没有的形状:它是生产者,产出不落在任何数据库里。** 只断言「RPC 返回了 success」等于什么都没测 —— 而「它返回了 success」恰好就是原版里错得最离谱的那句话。所以 `Collector` 每个用例起一对私有交换机/队列,把消息读回来。**libev 那个 bug 就是这么撞出来的。**

★ **端到端那一层测的是「缝」**:转发服务自己的测试证明它往一个别人告诉它的队列里发了正确的字节;存储服务自己的测试证明它能存下从自己声明的队列里来的东西。**两者都不能证明两边对得上** —— 而它们必须在交换机名、路由键、durable 标志、死信参数、envelope schema 上全部一致,其中几项还是声明时固化、不一致就 `PRECONDITION_FAILED`。所以 `transmit_client` 走的是真实链路:transmit RPC → RabbitMQ → 存储服务 → `GetRecentMsg` 读出来。

---

## 四、有意保持一致的地方(以及为什么不改)

| 保留 | 为什么不改 |
|---|---|
| **三层类结构**(Impl / Server / Builder) | 职责切得干净,整个项目统一,新服务照抄骨架 |
| **注册放在最后一步** | ★ 原版这点是对的:注册的含义是「我现在能接流量了」,早注册一秒就多一秒的窗口让调用方发现一个还没 listen 的节点 |
| **`brpc::ClosureGuard`** | RAII 兜底回包,任何提前 return 都不会漏掉 `done->Run()` |
| ★ **`target_id_list` 里包含发送者本人** | 原版也是这样,我保留了。**发送者可能在别的设备上在线,那些设备确实需要这条消息**;而「哪一条连接是本次请求来的」只有网关知道,所以过滤只能在网关做。原版网关里那句 `if (notify_uid == *uid) continue;` 是对的 |
| ★ **生产者也声明队列拓扑** | 原版两个服务都 `declareComponents`。看起来是重复,但它**消除了两个服务之间的启动顺序依赖** —— 谁先起谁建。代价是两边参数必须逐字一致,我用同名 flag + 同样的默认值来保证,并在两边的注释里互相指认 |
| **`request_id` 贯穿** | 原版有,是对的。我把它放进 `MessageEnvelope` 而不只是日志里 —— 否则消息一进队列,同步段的关联 id 就断了 |
| **端口 10004** | 和原版一致,没理由改 |

---

## 五、工程约定上的替换(无优劣)

| 项 | 原版 | 我的 | 说明 |
|---|---|---|---|
| 目录 / 拼写 | `transmite` | **`transmit`** | 英文里没有 transmite 这个词。作品集给北美雇主看,拼写要对 |
| 命名空间 | `bite_im` | `chat_im` | — |
| 注释 / 日志 / 错误串 | 中文 | **全英文** | 同上 |
| 配置 | 源码里的 `DEFINE_*` 默认值 | flagfile + `.example` 模板 | 见 §一.12 |
| 构建 | 手写 makefile | CMake,生成物不进源码树 | — |
| 时间戳单位 | 秒 | **毫秒** | 见 §一.5 |

---

## 六、面试怎么讲这些差异

▎**如果只讲一个,讲幂等(A 档,主动抛)**

> 「我在发送链上发现一个反直觉的问题:转发服务那个 RPC 叫 `GetTransmitTarget`,名字是 Get,但它每次调用都铸一个新的 message_id 并往队列里写一条 —— **一个看起来是查询的接口,底下有副作用**。而 brpc 的信道默认 `max_retry=3`,在连接重置、对端进程退出这类错误上会自动重发,等于**框架把一个非幂等接口当幂等接口在重试**。
>
> 更要命的是我在存储侧本来做了幂等 —— message_id 上有唯一键、1062 当成功。但那个 id 是**在被重试的操作内部生成的**,重试换一个新值,**唯一键一次都不会被触发**。它不是没做对,是根本没机会生效。
>
> 结论:**幂等键必须来自重试边界之外**。我让客户端带一个 client_msg_id,把 message_id 从随机改成 `sha256(session, sender, client_msg_id)` 确定性派生 —— 重试算出同一个 id,现成的唯一键就开始工作了,**存储服务一行没改、表结构没动**。派生输入里必须含 sender_id,否则客户端就能指定任意主键去占坑;分隔符用 `\0`,不然 `("ab","c")` 和 `("a","bc")` 是人为造的碰撞。最后有个跨进程的测试守着它:同一个 client_msg_id 发两次,存储侧只有一条。」

▎**如果被问「你写测试踩过什么坑」**

> 「转发服务是个生产者,它的产出不落在任何数据库里,只是交给 broker 的一条消息。所以每个测试用例都要**自己起一个私有队列的消费者**把字节读回来 —— 只断言『RPC 返回 success』等于什么都没测,而『它返回了 success』恰好就是原版里错得最离谱的那句话。
>
> 结果第一次跑就 libev 断言崩了。查下来是我自己的 AMQP 封装用了 `EV_DEFAULT` —— **进程级全局单例** —— 而每个客户端都会起一个线程在它上面跑 `ev_run`。**之前从来没有代码需要同时开两个客户端**,所以这个 bug 一直躺在那儿。教训是:**一个自己起事件循环的类型必须自己拥有那个循环**,拿进程级单例当私有资源,是『现在只有一个实例』这个偶然事实在替代码撑着。」

▎**如果被问「你为什么删掉了一次跨服务调用」**

> 「原版在这里调用户服务拿发送者昵称,而且调用失败就**整条消息发不出去** —— 一个装饰性依赖被给了否决权。但我最后做得更彻底:那次调用我压根没做。因为**存储侧落库只存 user_id,读路径本来就要批量补昵称**,写时补的那一份只用于一次推送就被丢掉了。而且写时补还会引入不一致:改了昵称之后,实时推送显示旧的、拉历史显示新的。**补全时机只能有一个**,而读路径那次是省不掉的。结果是这个服务没有任何被调方,全系统 QPS 最高的路径上一次跨服务调用都没有。」

---

## 七、自测

- [ ] 为什么存储服务的 `message_id` 唯一键在原版里**一次都不会被触发**?
- [ ] 派生 id 为什么必须含 `sender_id`?不含会怎样(具体的攻击是什么)?
- [ ] `set_max_retry(0)` 和派生 id 各解决什么?为什么两个都要?
- [ ] 「成员列表的双重身份」是什么?原版用了哪一半?
- [ ] 「成功但零投递」是怎么产生的?为什么它比报错更坏?
- [ ] 成员查询的三态,哪两个必须分开、为什么?`MemberList::status` 的默认值为什么是 `Unavailable`?
- [ ] 为什么我不调用户服务?(两个理由,一个关于成本一个关于正确性)
- [ ] 时间戳为什么要在 handler 第一行读?原版打在哪儿、后果是什么?
- [ ] 毫秒解决了什么、**没**解决什么?
- [ ] 生产者的启动门禁和消费者哪里不一样?关停顺序为什么反过来?
- [ ] 为什么不校验 `file_id` 的格式?那校验什么?
- [ ] `EV_DEFAULT` 那个 bug 为什么以前没暴露?一般规律是什么?
- [ ] 端到端那一层测的是什么「缝」?为什么另外两层测不到?
