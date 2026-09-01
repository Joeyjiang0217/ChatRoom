# 17. GatewayServer —— 我的实现 vs 原版

> 对比对象:`myim/gateway/`(我的,`chat_im`)vs `server/gateway/`(老师的,`bite_im`)。
> 写之前完整读过原版的 [`gateway_server.hpp`](../../server/gateway/source/gateway_server.hpp)(**1420 行单文件**)、[`connection.hpp`](../../server/gateway/source/connection.hpp)、[`gateway.proto`](../../server/proto/gateway.proto)、[`notify.proto`](../../server/proto/notify.proto),以及课件 [`22.GatewayServer设计.pdf`](../../material/22.GatewayServer设计.pdf)。
>
> ⚠️ **五角度笔记 [`../17-gateway.md`](../17-gateway.md) 还没写** —— 这次是「先实现、复习留后」(和 TransmitServer 相反的顺序)。所以本文暂时也承担了「已知缺口」那一节(§七),等五角度笔记写出来后那部分移过去。

---

## 零、一句话总结

**网关是这套系统里唯一对外的进程,也是唯一有状态的进程 —— 而原版把这两件事都当成了「转发」来写。** 我的版本是 30 条 HTTP 路由 + 5 类 WebSocket 推送(原版 28 条),**转发逻辑只写了一遍**(泛型 `call()`),身份注入是**编译期**决定的,凭据走 HTTP 头而不是消息体,HTTP 状态码区分「拒绝」和「没跑成」,长连接有握手期限、有会话复检、有单连接驱逐。**22 单测 + 38 集成 + 13 端到端 = 73 项全绿。**

---

## 一、★ 我修掉的原版缺陷

### 1.1 ★★ A1:三十条路由,二十八份拷贝 —— 缺陷数量随路由数量线性增长

**原版**:每条路由都是手写的同一段。真实的 `GetUserInfo`([`gateway_server.hpp:330-366`](../../server/gateway/source/gateway_server.hpp)):

```cpp
void GetUserInfo(const httplib::Request &request, httplib::Response &response) {
    GetUserInfoReq req;  GetUserInfoRsp rsp;
    auto err_response = [&req, &rsp, &response](const std::string &errmsg) -> void {
        rsp.set_success(false);
        rsp.set_errmsg(errmsg);
        response.set_content(rsp.SerializeAsString(), "application/x-protbuf");
    };
    bool ret = req.ParseFromString(request.body);
    if (ret == false) { return err_response("...反序列化失败！"); }

    std::string ssid = req.session_id();
    auto uid = _redis_session->uid(ssid);        // ⚠️ 网关直接读用户服务的 Redis
    if (!uid) { return err_response("...失败！"); }
    req.set_user_id(*uid);

    auto channel = _mm_channels->choose(_user_service_name);
    if (!channel) { return err_response("...未找到节点！"); }
    bite_im::UserService_Stub stub(channel.get());
    brpc::Controller cntl;                        // ⚠️ 没设超时
    stub.GetUserInfo(&cntl, &req, &rsp, nullptr); // ⚠️ 没设 max_retry
    if (cntl.Failed()) { return err_response("...调用失败！"); }
    response.set_content(rsp.SerializeAsString(), "application/x-protbuf");
}
```

★ **先说清楚一件我核实之后发现自己想错了的事**:这 28 个 handler 里,23 个需要鉴权的**全都**查了会话,一个没漏(另外 5 个是注册/登录/验证码,本来就不需要)。**所以「抄多了会漏掉校验」在这里没有发生。**

**真正的代价是另一个:缺陷的数量随路由数量线性增长。** 我逐条数过:

| 每条路由都该有的 | 28 条里有几条做了 |
|---|---|
| 校验会话(23 条需要) | **23 / 23** ✅ |
| **设 RPC 超时** | **0 / 28** |
| **对有副作用的调用设 `max_retry(0)`** | **0 / 28** |
| Content-Type 拼对 | **0 / 56 处** —— 全都是 `application/x-protbuf`(少个 `o`) |

一个决定错了,就错 28 遍;而且**每一遍在 review 里都长得对**,因为你看到的这一份和旁边那份一模一样。

⚠️ 还有一个反向的证据:**拷贝之间唯一的分歧本身就是 bug。** 课件要求「好友申请处理」和「群聊创建」两条路由都清理响应字段,代码里只有群聊那条做了(见 §1.9)。**一致的时候是一致地错,不一致的时候是分歧。**

**我的修法**:整个转发路径**只有一个** `Upstream::call()`([`gateway_upstream.hpp`](../../myim/gateway/source/gateway_upstream.hpp)),按 stub / 请求 / 响应三个类型参数化;HTTP 侧只有一个 `route()` 模板([`http_gateway.hpp`](../../myim/gateway/source/http_gateway.hpp))。加一条路由时,「这条路由自己的部分」只剩下 stub、请求类型、响应类型、鉴权与否、重试策略 —— **全是编译器会检查的东西。**

▎面试话术:「原版网关是 1420 行,同一段转发代码写了 28 遍。我把它收成一个泛型函数。**但我要先纠正一个直觉**:我原本以为『抄这么多遍肯定漏了校验』,数完发现没有 —— 23 条要鉴权的全都查了。真正的代价不是漏,是**一个错误决定会被复制 28 次**:那 28 份里一份 RPC 超时都没设,Content-Type 那个字符串 56 处全拼错。而且拷贝之间**唯一**的分歧恰好也是个 bug。收成一份之后,每条路由剩下的差异全是类型,编译器帮我检查。」

### 1.2 ★★ A2:发消息会被框架自动重发

**原版**:`NewMessage` 路由建好 `brpc::Controller` 直接调用,**没有 `set_max_retry(0)`**。

**后果**:brpc 信道默认 `max_retry=3` 且**退避为 0**,重试白名单里有 `ECONNRESET` / `EEOF` / `ELIMIT` —— 而这几种恰恰是「服务端很可能已经把活干完了,只是响应没送回来」。转发服务的这个 RPC **会 mint 一个消息 id 并发布到队列**,所以一次连接重置 = 客户端发一条、群里收到两条。

**我的修法**:`Retry` 是 `route()` 的必填参数,只读的路由给 `Retry::Allowed`,任何有副作用的给 `Retry::Never`。

**守着它的测试**:`AReadIsRetriedButASendIsNot` —— 桩用 `cntl->SetFailed(brpc::ELIMIT, ...)`(ELIMIT **在**白名单里),然后**数桩被调用了几次**:读路由 > 1,发消息恰好 = 1。

▎面试话术:「这条我不是猜的,是数出来的。桩返回 ELIMIT,因为 ELIMIT 在 brpc 的重试白名单里;读路由的桩被调了 4 次,发消息的桩被调了 1 次。**把一个框架默认值变成一条可执行的断言**,它才不会在下次重构时悄悄回来。」

### 1.3 ★ 网关直接读用户服务的 Redis

**原版**:网关持有 `_redis_session`,自己 `GET` 会话键。

**三个后果**:

1. **会话存储从实现细节变成了跨服务契约。** 用户服务想换掉 Redis、改键格式、加前缀、改 TTL 语义 —— 都得同时改网关并一起发版。
2. **两个服务对「会话有效」的判断可能不一致。** 用户服务的解析带**滑动续期**(Lua 脚本,过半才续),网关的裸 `GET` 不带;所以「一直在用但只走网关鉴权」的用户,TTL 从来不会被续上。
3. **失败语义丢了。** 裸 `GET` 只有「有 / 没有」两种结果,Redis 连不上和会话过期长得一样 —— 于是一次 Redis 抖动会让所有人被要求重新登录,而登录也要走 Redis。

**我的修法**:网关调 `UserService::AuthenticateSession`,三态返回(`Ok / Invalid / Unavailable`)。`Invalid` → 401,`Unavailable` → 503。⚠️ 这个 RPC 是我在写用户服务时就为网关加的,注释里写明了理由;这里是它的第一个调用方。

**守着它的测试**:`AnUnavailableIdentityServiceIs503NotAnInvitationToLogInAgain`。

### 1.4 ★ 凭据放在消息体里,而且有四个服务的请求体里根本没地方放

**原版**:`session_id` 是每个请求消息的一个字段。

三个问题:

1. **不通用。** `GetRecentMsgReq` / `NewMessageReq` **没有 `session_id` 字段**(它们的设计前提就是「网关已经解析好了」)。原版靠给每个消息加 `optional session_id` 绕过去,等于两个已经建好、测好的服务被迫改契约。
2. **凭据不是载荷的一部分。** 放在头里,body 可以随便打日志、抓包、贴进 bug report;放在 body 里,它跟着 body 去所有地方。
3. **中间层看不懂。** 想在网关前面加限流或者终止鉴权,得先有个 protobuf 解析器。

**我的修法**:`Authorization: Bearer <session_id>`,30 条路由统一。**请求消息里有 `session_id` 字段的,网关从头里填进去**,所以被调方的契约一个字没改。

**守着它的测试**:`AMalformedCredentialCostsNoRoundTrip`(形状先查,不花 RPC)、`AnAuthorizationHeaderThatIsNotBearerIs401`。

### 1.5 ★ 全部 200

**原版**:所有情况都 `response.set_content(body, "application/x-protobuf")`,状态码一律 200 —— 包括 body 解析失败、会话过期、下游连不上。

**后果**:客户端要实现「重新登录」和「稍后重试」,只能去**匹配错误字符串**;运维要区分「部署炸了」和「今天很忙」,得先解码 body。

**我的修法**:

| 码 | 含义 |
|---|---|
| 200 | 路由跑了。业务成不成看 body 的 `success` —— 「已经是好友了」是 200 |
| 400 | body 不是这条路由的请求消息 |
| 401 | 会话缺失 / 畸形 / 过期 / 已撤销 |
| 413 | body 超限 |
| 503 | 这条路由需要的服务连不上 |

⚠️ **不管哪个码,body 永远是这条路由的响应消息类型** —— 客户端每条路由只需要一个 parser,不需要第二个专门解析错误。

**守着它的测试**:`AMalformedBodyIs400AndStillAnswersWithTheRoutesResponseType`、`ABusinessRefusalIs200`、`AnUnreachableServiceIs503NotAnEmpty200`。

### 1.6 ★ 长连接没有握手期限、没有会话复检、没有回应

原版的 `connection.hpp` 63 行,`onOpen` 是空的,`onMessage` 解析 `ClientAuthenticationReq` 后 `insert`,**从不给客户端任何回应**。

| 缺的东西 | 后果 |
|---|---|
| **握手回应** | 客户端分不清「已认证」「还没轮到我」「马上要被踢」,只能猜什么时候 socket 可用 |
| **握手期限** | 一个连上但不认证的 socket 永远不回收。开 TCP 连接是免费的 |
| **会话复检** | 会话滑动续期只在**被使用**时发生,而挂着的 socket 什么都不用;`Logout` 之后 socket 照样在,照样收消息 |
| **多设备驱逐** | 原版 `_uid_connections` 是 `uid → conn` 的 map,第二次登录**覆盖了 map 项但不关旧 socket**;旧 socket 变成一个没人认领、也没人关闭的泄漏 |

**我的修法**:握手必答 `ClientAuthRsp`;`ws_handshake_deadline_sec` 到点回收未认证 socket;`ws_session_sweep_sec` 定期把每条连接的会话拿去重解析 —— **一次调用干两件事**:撤销/过期的踢掉,在线但空闲的用户会话被续上。第二次认证同一个用户时,**显式关闭**旧 socket。

⚠️ 复检时遇到 `Unavailable` **什么都不做** —— 因为用户服务抖一下就断开所有人,会把一次依赖故障变成对同一个依赖的重连风暴。

**守着它的测试**:`TheHandshakeIsAnsweredRatherThanLeftToBeGuessed`、`ASocketThatNeverAuthenticatesIsReaped`、`ARevokedSessionLosesItsSocketWithoutTheClientDoingAnything`、`SigningInAgainDisconnectsThePreviousSocket`,端到端还有 `SigningOutEndsBothTheRequestsAndTheSocket`。

### 1.7 ⚠️ 驱逐的时序:一个会「把活着的连接注销掉」的写法

这条不是原版的 bug(原版根本没关旧 socket,所以撞不到),是我实现单连接模型时**必须处理的顺序问题**,写在这里因为它是这个模块最容易写错的一行。

顺序是:用户重连 → `bind()` 驱逐旧 socket 并把 uid 指向新 socket → **然后**旧 socket 的 close handler 才被调用。

如果 close handler 是「按 uid 删」,它删掉的是**当前活着的那条连接** —— 用户看起来还连着,但再也收不到任何推送。

**修法**:`unbind(hdl)` 只删这个 handle,而且只在「uid 仍然指向它」时才删 uid 项。
**守着它的测试**:单测 `TheEvictedSocketsCloseHandlerDoesNotUnregisterTheLiveOne`,集成测试 `SigningInAgainDisconnectsThePreviousSocket` 的后半段(驱逐之后,**新** socket 仍然收得到事件)。

### 1.8 ★★ A3:断开 WebSocket = 被登出,崩溃一次 = 永久锁死

**原版的 `onClose`**([`gateway_server.hpp:128-145`](../../server/gateway/source/gateway_server.hpp)):

```cpp
void onClose(websocketpp::connection_hdl hdl) {
    ...
    //1. 移除登录会话信息
    _redis_session->remove(ssid);     // ⚠️ 把用户的登录会话删了
    //2. 移除登录状态信息
    _redis_status->remove(uid);
    //3. 移除长连接管理数据
    _connections->remove(conn);
}
```

**长连接的关闭回调,承担了认证状态的生命周期。** 两个方向都坏:

| 方向 | 后果 |
|---|---|
| **回调跑了** | 地铁进隧道、切了个 Wi-Fi、App 被系统回收 —— socket 一断,**HTTP 的登录态也没了**,用户正打着字就被要求重新登录 |
| **回调没跑** | 网关崩溃、滚动发布、客户端在建 socket 之前被杀 —— 会话和登录标志**永远留在 Redis 里**。而登录标志正是原版拒绝「重复登录」的依据,所以那个用户**再也登不进来**,只能人工 `DEL` |

★ 这条和 [`13-user-diff.md`](13-user-diff.md) 里那个「永久锁死」是**同一个 bug 的两端**:用户服务把「是否在线」做成了一个没有过期的标志,而清除它的唯一代码路径在**另一个服务的一个回调**里。

**我的修法**(两个服务各改一半):
- 用户服务:登录**直接顶掉**上一个会话,不再回答「你已经在别处登录了」;会话键有 TTL;并且**有 `Logout` RPC**。
- 网关:`onClose` **只动自己的连接表**,一个字节的会话状态都不碰。socket 的生死和登录态的生死是两件事 —— 一个用户可以登录着但没连 socket(在用 HTTP),这完全正常。

▎面试话术:「原版把登录会话的删除放在 WebSocket 的 close 回调里。这一行让两件本来无关的事绑死了:掉一次线就等于登出,而回调没跑到就等于账号永久锁死。**认证状态的生命周期不该由一条 TCP 连接决定** —— 我的版本里 close 回调只清连接表,会话有自己的 TTL 和自己的 Logout。」

### 1.9 ★ 网关重写响应体

**原版**在群聊创建那条路由上,通知完之后把响应字段**删掉**再回给客户端:

```cpp
// server/gateway/source/gateway_server.hpp:970
rsp.clear_chat_session_info();   // 课件:「清理响应中的会话信息」
```

**后果**:客户端解析到的消息和 `.proto` 描述的消息不是一回事,而这个差别只存在于网关的源码里 —— 拿着 proto 写客户端的人会踩空:建群成功了,却拿不到刚建的会话 id。

⚠️ 顺带一个**它和课件不一致**的地方:课件在「好友申请处理」那节也要求「清理响应中的会话 ID 信息」,但代码里没做。所以原版实际上是**一条路由删、一条不删** —— 这正是「响应重写只活在源码里」的代价:连它自己的文档都对不上。

**我的修法**:**服务返回什么,客户端拿到什么,一个字节都不改。** `FriendAddProcessRsp.chat_session_id` 和 `agreed` 对客户端本来就有用(幂等语义),`applicant_id` 也不是泄露 —— 被申请人本来就能在待办列表里看到申请人是谁。

### 1.10 单聊会话的通知,两边其实不该收到同一条

课件写的是「使用对方的昵称作为会话名称、对方的头像作为会话头像」,而**同一个会话对两个人来说「对方」不是同一个人**。原版对申请人和处理人分别组织了一次,这点是对的;但它是靠**两段拷贝粘贴**做的,两段里都各自查了一次用户信息。

**我的修法**:`pushesForFriendAddProcess()` 是一个**纯函数**,吃两个 `UserInfo`,吐三条 `Push`(处理结果 1 条 + 会话创建 2 条,各自用对方的名字)。两个 profile 用**一次** `GetMultiUserInfo` 取。

**守着它的测试**:单测 `AcceptedApplicationProducesThreePushesNamedPerRecipient`,集成 `AnAcceptedRequestNamesTheNewConversationDifferentlyForEachSide`,端到端 `AcceptingAnnouncesOneConversationUnderTwoNames`(用的是真实用户服务里的真昵称)。

### 1.11 `notify.proto` 用了 proto3 `optional`
原版的 `NotifyMessage.notify_event_id` 是 `optional string`,而这台机器上的 **protoc 是 3.12.4**,proto3 `optional` 还是要 `--experimental_allow_proto3_optional` 才能过的实验特性(原版的 CMakeLists 里确实带着这个 flag)。我的 `notify.proto` 一个 `optional` 都没有:需要 presence 的地方用 message 字段,`oneof` 表达互斥载荷。而且那个字段原版从来没设过。

### 1.12 Content-Type 全项目拼错

原版 56 处 `response.set_content(..., "application/x-protbuf")` —— **少了一个 `o`**。全部一致,所以自己跟自己是通的;但任何按 content type 分发的客户端、代理或抓包工具都对不上。C 档,但很典型:**一个到处复制的字符串,拼错一次就错到底。** 我的版本只有一处常量 `kContentType`。

### 1.13 body 没有大小上限
原版没有 `set_payload_max_length`。网关是全系统**唯一**从不可信对端读字节的进程,也就是唯一能设这个限制的地方。我设了 16 MiB,并有一条测试断言超限时**下游一次都没被调用**。

---

## 二、我补的健壮性增强

| 项 | 原版 | 我的做法 | 为什么 |
|---|---|---|---|
| 身份注入 | 每条路由手写 `req.set_user_id(uid)` | `if constexpr` 检测请求类型**有没有**这个字段,自动注入 | 加路由不可能忘;契约加字段自动跟上 |
| 两套约定 | 靠人记 | 编译期同时处理 `user_id` 和 `session_id` | 不需要一张会和 `.proto` 不一致的路由表 |
| `Logout` | — | 要撤销的会话被覆盖成**已认证的那个** | 否则这条路由是「把任何人踢下线」的接口 |
| 熔断 | 无 | **每个服务一个**熔断器,只对传输层失败计数 | 一个共享熔断器会让语音厂商挂掉时好友申请也发不出去 |
| 超时 | 无 | 两档:普通 3s,**file / speech 30s** | 一档要么切断合法的大文件/语音,要么让一个死掉的用户服务占住 worker 三十秒 |
| `request_id` | 客户端给什么用什么 | 空/超长/含控制字符 → 重新 mint | 它会进每一行日志和每一条推送 —— 换行符就是伪造日志行 |
| 通知失败 | — | profile 查询**在响应发出之后**做,失败就退化成只带 id | 一条通知的装饰不能反过来让已经成功的请求失败 |
| 启动门禁 | — | **完全没有**,而且这是全项目最该没有的一个 | 六个依赖,谁缺就崩 = 网关成了最后能起来的、也是最容易被拖垮的那个 |
| 关停顺序 | 无 | 先停 HTTP,再关 socket;SIGTERM 接管 | 反过来 = 客户端拿到「成功」却等不到对应的事件 |
| 心跳的用途 | 只发 ping | ping + **`set_pong_timeout_handler` 里关连接** | 只发不收等于没检测:原版发了 ping 但不管有没有 pong,消失的客户端照样留在表里 |
| websocketpp 日志 | 默认 | 关掉 `rerror` 通道 | 客户端没走 close 握手就断线(掉信号、进程被杀)会被记成 error,量一大就是一条稳定的错误流在描述正常行为 |

---

## 三、测试的重写

| | 原版 | 我的 |
|---|---|---|
| 测试 | **没有**(`server/gateway/` 下只有 source 和 dockerfile) | 三层,73 项 |
| 纯逻辑单测 | 0 | **22** —— 连接表(含驱逐时序、并发)+ 状态码映射 + `request_id` 归一化 + **五条通知装配规则** |
| 桩服务集成 | 0 | **38** —— 真 httplib + 真 websocketpp + 六个进程内 brpc 桩。不需要 MySQL / Redis / ES / MQ |
| 端到端 | 0 | **13** —— 真的六个进程 + etcd,而且**这个二进制只知道网关一个地址** |

★ 三条值得单独说的:

1. **「网关做对了什么」只能从外面观察。** 它不拥有数据,所以没有库可以查。三个观察点:客户端看到的状态码和 body、**桩实际收到的请求**(身份注入是在这里被证明的)、**另一个客户端的 socket 上有没有那一帧**。直接调 handler 的测试三样都看不到 —— 所以集成层是真的开 socket 说 HTTP 和 WebSocket。
2. **端到端那层里没有服务发现,没有 protobuf stub,只有一个地址。** 真实客户端就是这样。这层测的不是逻辑(那是集成层的事),是**契约**:真的用户服务认不认我注入的 `user_id`、真的好友服务解不解我透传的 session。
3. **`AClaimedUserIdIsIgnoredInFavourOfTheAuthenticatedOne`** —— 第三个用户 mallory 带着 alice 的 `user_id` 去读 alice 和 bob 的会话。对着原版这条能读出来;这里字段在离开网关前被覆盖,消息服务按成员身份拒绝。**一条测试同时守着网关的注入和消息服务的授权。**

---

## 四、有意保持一致的地方(以及为什么不改)

| 项 | 原版怎么做 | 我为什么保留 |
|---|---|---|
| **全部用 POST**,包括读 | 一致 | body 是二进制 protobuf,有的很大(文件、音频)。带 body 的 GET 不是所有中间层都处理,query string 装 protobuf 要 base64,涨三分之一 |
| **HTTP 和 WebSocket 用两个端口** | 一致 | 两者连接生命周期相反(一次一请求 vs 一个登录用户挂几小时),要分开扩容和做负载均衡 |
| 路径命名 `/service/<服务>/<动作>` | 一致 | 是个好约定,而且换掉它对已有客户端是破坏性变更,换不来任何东西 |
| WebSocket 的握手用**第一条消息**,不是握手头 | 一致 | 握手阶段塞自定义头,各家客户端库支持程度不一;显式的第一条消息更清楚 |
| 通知里带**完整消息**,不是「来拿」的 ping | 一致 | ping 会让每一条投递出去的消息在系统最忙的时刻多一次对存储服务的往返 |
| 网关**不做**授权,只做认证 | 一致 | 「你是谁」可以在边缘终结,「你能不能看」不行 —— 只有拥有数据的服务知道所有权规则 |
| **60 秒心跳** | `keepAlive()` 递归 `set_timer` | 一致(改成在维护线程里统一发) | 判断「连接还活着」和「会话还有效」是两个不同的问题,都要问。原版这点是对的,我只补了「没收到 pong 就关」 |

---

## 五、工程约定上的替换(无优劣)

| 项 | 原版 | 我的 |
|---|---|---|
| 命名空间 | `bite_im` | `chat_im` |
| 代码组织 | 单文件 1420 行 | 七个文件:policy(纯函数)/ registry(唯一的状态)/ upstream(一个泛型调用)/ notifier(接口)/ http / ws / server |
| cpp-httplib | `server/third/include/`,0.16.0 | `myim/third/include/`,**0.46.0**,在 `third/README.md` 里记了版本和来源 |
| 注释/日志 | 中文 | 英文(北美作品集) |
| 配置 | `gateway_server.conf` | `gateway.conf` + 提交进库的 `.example`。★ 这是全项目**唯一一份没有任何密钥**的配置 —— 网关不拥有数据库、缓存或第三方账号 |
| 端口 | 9000 / 9001 | 9000 / 9001(**一致**) |

---

## 六、面试怎么讲这些差异

▎**30 秒版**
> 「网关是这套系统唯一对外的进程:HTTP 进来、WebSocket 出去,三十条路由转发给六个服务,五类事件推回去。原版是 1420 行单文件,同一段转发代码抄了三十遍;我把它做成一个泛型调用,并且把身份注入变成编译期的事 —— 请求类型有哪个身份字段就注入哪个,加路由不可能忘。另外我修了三件事:发消息会被 brpc 自动重发、断一次 WebSocket 就等于被登出、以及长连接没有任何生命周期管理。73 项测试。」

▎**「你觉得最有意思的一个设计决定」**(A1)
> 「把三十条路由收成一个泛型函数。我原本的理由是『抄 28 遍肯定有几条漏了校验』,结果我数了一遍 —— **没有,23 条要鉴权的全都查了**。真正的代价不是漏,是**一个错误决定被复制 28 次**:那 28 份里一份 RPC 超时都没设,Content-Type 那个字符串 56 处全拼错了一个字母。而且拷贝之间唯一的分歧恰好也是个 bug。收成一份之后,每条路由剩下的差异只有 stub、请求类型、响应类型、鉴权与否、重试策略 —— 全是编译器会检查的东西。」

▎**「你怎么发现那个重试问题的」**(A2)
> 「不是发现的,是从转发服务那边带过来的:那个 RPC 会 mint 消息 id 并发布到队列,contract 注释里就写着调用方要设 `max_retry(0)`。真正花力气的是**怎么把它变成一条测试**。brpc 的重试白名单里有 ELIMIT,所以桩返回 ELIMIT,然后数桩被调了几次:读路由 4 次,发消息 1 次。**一个框架默认值只有变成断言之后才不会回来。**」

▎**「你踩过 / 见过最坏的一个设计」**(A3)
> 「原版把登录会话的删除放在 WebSocket 的 close 回调里。这一行让两件本来无关的事绑死了:**掉一次线就等于登出**,用户在地铁里进个隧道就得重新登录;而**回调没跑到就等于账号永久锁死**,因为它同时是清除『已登录』标志的唯一代码路径,网关崩一次那个用户就再也登不进来了。这个 bug 跨两个服务,所以我两边都改了:用户服务改成新登录顶掉旧会话、会话有 TTL、加了 Logout;网关的 close 回调只清自己的连接表。**认证状态的生命周期不该由一条 TCP 连接决定。**」

▎**「长连接你怎么管理的」**(1.6 + 1.7)
> 「三件事:握手必答、未认证的 socket 有回收期限、每条连接的会话定期重解析。第三件最有意思 —— 会话是**被使用时**才滑动续期的,而一个挂着的 socket 什么都不用。所以那个复检一次干两件事:撤销和过期的踢掉,在线但空闲的续上。踢的时候还有个时序陷阱:驱逐旧 socket 之后,旧 socket 的 close handler 才被调用,如果它按 uid 删,删掉的是刚刚建立的那条活连接 —— 用户看起来连着,但再也收不到东西。所以 unbind 只删这个 handle,而且只在 uid 还指向它的时候才动 uid。」

▎**「这个网关能水平扩展吗」**(必须诚实)
> 「不能,而且原因就是它唯一的那点状态:连接表。一条通知只有**持有收件人 socket 的那个实例**能投递出去。要多实例就得加一层(把推送发到一个所有网关都订阅的广播频道,或者用一致性哈希把用户路由到固定网关)。**这个我分析出来了,没有实现。**」

---

## 七、★ 已知的缺口(我分析出来的,不是我修掉的)

> ⚠️ 铁律 3:这一节里的东西**一件都没做**。面试只能说「我分析出了这个问题、我的修法是……」。
> (等 [`../17-gateway.md`](../17-gateway.md) 写出来后,这一节移到那篇的 §八。)

1. ⬜ **单实例。** 连接表不共享,所以网关不能靠加进程扩容。
2. ⬜ **没有多设备。** 单连接模型的直接代价。转发服务的契约其实为多设备留了空间(`target_id_list` 包含发送者,注释写明「过滤是网关的事,因为同一用户可能多设备在线」)—— 我的模型表达不了那个场景,所以直接把发送者丢掉了。
3. ⬜ **两类事件没有补偿路径。** 「好友删除」和「会话创建」离线就丢了,只能靠下次拉列表时**推断**(某一行没了/多了)。好友申请有 `GetPendingFriendEventList` 兜底,新消息有历史接口兜底,这两个没有。
4. ⬜ **每个已认证请求多一次 `AuthenticateSession`。** 网关解析一次,`user` / `friend` 自己再解析一次(它们必须再解析 —— 服务间没有认证,信任调用方声称的身份就等于信任任何能连到端口的人)。真正的解法是**自校验的签名 token**,那是对用户服务契约的改动。
5. ⬜ **没有限流。** 网关是唯一能对单个客户端限流的地方,一条都没做。而且注意 brpc 内建的 `max_concurrency` 用不了 —— 它返回 `ELIMIT`,在重试白名单里。
6. ⬜ **没有 TLS。** `asio_no_tls`,HTTP 不是 HTTPS。会话 id 是明文过网的。
7. ⬜ **没有健康检查端点。** 唯一对外的进程,却没有 `/health` 给负载均衡用。
8. ⬜ **没有访问日志。** 每个请求的 uid 和 request_id 都在手上,但没有结构化的 access log,也没有任何指标。
9. ⬜ **通知的组织还在调用方的关键路径上。** 推送本身不会改变响应内容(响应先组好),但 cpp-httplib 是在 handler **返回时**才把响应写出去的,所以 `add_friend_apply` / `add_friend_process` 这两条会去查 profile 的路由,让调用方多等一次 RPC。修法是把 fan-out 丢进一个**有上限**的工作线程池(上限是必须的 —— 否则被调方一挂,「通知积压」就变成「OOM 被杀」,和转发服务那次的教训一样)。⚠️ 顺带说明:原版在这点上更糟,它是**先组织通知再组织响应**,所以一次失败的 profile 查询能直接改变调用方看到的东西。
10. ⬜ **`speech` 路由没验证过。** 端到端测试里语音服务是**故意不启动**的(用来测「一个服务缺席只损失一条路由」),所以那条路由只在集成层对着桩验过。

---

## 八、自测

- [ ] 能说出「28 份拷贝」的真正代价是什么 —— 注意**不是**「漏了校验」(核实过,没漏),是「一个错误被复制 28 次」
- [ ] 能说出 A2 是怎么被**数**出来的,以及为什么桩要返回 ELIMIT
- [ ] 能说出「close 回调删会话」两个方向各自的后果,以及它和 13 号笔记里那个永久锁死的关系
- [ ] 能说出网关直读别人 Redis 的三个后果,其中一个和**滑动续期**有关
- [ ] 能说出凭据为什么要放 HTTP 头,以及哪两个请求类型让「放 body」根本不通用
- [ ] 能背出五个状态码各自对应什么,以及为什么 body 永远是路由的响应类型
- [ ] 能说出驱逐旧 socket 的时序陷阱,以及 `unbind` 为什么要检查「uid 是否仍指向它」
- [ ] 能说出会话复检**一次调用干的两件事**,以及遇到 `Unavailable` 为什么什么都不做
- [ ] 能说出为什么网关是全项目最该没有启动门禁的服务
- [ ] 能说出这个网关为什么不能水平扩展,以及两条可行的解法
- [ ] 能分清 §一(修掉的)和 §七(只分析出来的)
