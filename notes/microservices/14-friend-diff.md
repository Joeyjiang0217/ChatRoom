# 14. FriendServer —— 我的实现 vs 原版

> 对比对象:`myim/friend/`(我的,`chat_im`)vs `server/friend/` + `server/common/mysql_*.hpp`(老师的,`bite_im`)。
> 写之前完整读过原版的 [`friend_server.hpp`](../../server/friend/source/friend_server.hpp)(636 行,单文件)、[`mysql_relation.hpp`](../../server/common/mysql_relation.hpp)、[`mysql_apply.hpp`](../../server/common/mysql_apply.hpp)、[`mysql_chat_session.hpp`](../../server/common/mysql_chat_session.hpp)、[`mysql_chat_session_member.hpp`](../../server/common/mysql_chat_session_member.hpp) 和 [`friend.proto`](../../server/proto/friend.proto)。
>
> 服务本身怎么设计:[`../14-friend.md`](../14-friend.md)。这篇只讲**差异**。

---

## 零、一句话总结

**原版的好友服务没有鉴权、没有事务、没有分页、没有测试,并且有一条一个 RPC 就能打掉整个进程的空指针路径。** 我的版本是 10 个 RPC(多一个面向服务的内部 RPC)、69 项测试,把「跨四张表的写」收成一个事务,把「一对好友一个会话」变成数据库唯一索引,并且把「上游挂了」从整页失败改成带 `partial` 的降级。

---

## 一、★ 我修掉的原版缺陷

### 1.1 ★★ A1:删一个不是好友的人 → 空指针解引用 → 整个服务进程没了

**原版**([`server/common/mysql_chat_session.hpp:39-56`](../../server/common/mysql_chat_session.hpp)):

```cpp
bool remove(const std::string &uid, const std::string &pid) {
    try {
        odb::transaction trans(_db->begin());
        auto res = _db->query_one<SingleChatSession>(
            query::csm1::user_id == uid &&
            query::csm2::user_id == pid &&
            query::css::chat_session_type == ChatSessionType::SINGLE);

        std::string cssid = res->chat_session_id;   // ⚠️ res 可能是空指针
        ...
    } catch (std::exception &e) {          // 接不住
        return false;
    }
}
```

**后果**:`odb::database::query_one` 找不到时返回**空的智能指针**。`FriendRemove` 会先删关系再调这个 `remove(uid, pid)`,所以只要那两个人之间**没有单聊会话**,就是一次空指针解引用。

- 触发方式:任何登录用户,对任意一个不是自己好友的 id 调一次「删好友」。不需要特殊权限,不需要构造畸形输入。
- ⚠️ **`catch (std::exception &)` 完全帮不上忙** —— 段错误不是异常。进程直接没了,brpc 的 9 个 worker 上所有在途请求跟着断。
- ⚠️ 而且它长得**很像已经处理过错误**:整段包在 try/catch 里,函数还返回 `bool`。

**我的修法**:
- `sessionById()` 里显式检查 `query_one` 的返回([`friend_store.hpp` 的 `SessionLookup`](../../myim/friend/source/friend_store.hpp)),并把结果做成三态 `ok / found / row`;
- `FriendRemove` 根本不去碰会话表(见 §1.7),`unfriend()` 是幂等的:删一个不是好友的人**成功返回**;
- **守着它的测试**:`FriendRemove.RemovingANonFriendSucceedsAndDoesNotCrash`(direct_test.cc)。

▎面试话术:「原版里有一个 `query_one` 的返回值没判空。它写在 try/catch 里,所以看起来像是处理过错误的 —— 但段错误不是异常,catch 接不住。任何登录用户对一个不是好友的 id 调一次删好友,整个进程就没了。我的修法不是加个判空,是让那条路**根本不需要查会话**,再加一条回归测试守着。」

### 1.2 ★★ A2:接受好友申请是四个事务,而且第一步就把申请删了

**原版**([`server/friend/source/friend_server.hpp:170-205`](../../server/friend/source/friend_server.hpp)):

```cpp
ret = _mysql_apply->remove(pid, uid);              // 事务 1 —— 申请没了
if (agree == true) {
    ret = _mysql_relation->insert(uid, pid);       // 事务 2
    cssid = uuid();
    ret = _mysql_chat_session->insert(cs);         // 事务 3
    ret = _mysql_chat_session_member->append(mlist);// 事务 4
}
```

**后果**(每一步失败留下不同的残骸):

| 断在哪 | 留下什么 | 能修吗 |
|---|---|---|
| 事务 2 | 申请被消费了,好友没成 | ❌ 申请没了,被申请人连这条请求都看不见了 |
| 事务 3 | 两人是好友,**没有会话可聊** | ❌ 没有任何代码路径能补建 |
| 事务 4 | 一个空会话,谁也不在里面 | ❌ 同上 |

⚠️ **而这条路是会被自动重试的。** brpc 信道默认 `max_retry=3`,而 `ECONNRESET` / `EEOF` 都在重试白名单里(见 `WORKFLOW.md` 已知的坑)。重试打过来,申请已经被事务 1 删掉了,于是返回「没有找到对应的好友申请事件」—— **客户端得到一个失败,而系统里已经留下了半成品**。

**我的修法**:
- `FriendStore::settle()` 一个事务干完五件事:settle 申请 → 写两行关系 → 找/建会话 → 写两行成员;
- 申请是 `UPDATE status`,不是 `DELETE`,所以重试还找得到它,`event_id` 成为**重试边界之外**的幂等键;
- 关系行是**先查后插**,而不是直接 insert —— 重复键异常会掀翻整个事务,把一次无害的重复变成失败。
- **守着它的测试**:`AcceptingWritesAllFourTablesOrNone`、`AcceptingTwiceIsIdempotentAndReturnsTheSameSession`、`RetryingAnAcceptAfterARejectReportsWhatWasActuallySettled`。

### 1.3 ★★ A3:每次接受都新建会话 → 一对好友两个会话

**原版**:`cssid = uuid();` —— 接受一次就 mint 一个新会话 id,没有任何「这对人是不是已经有会话」的检查。

**后果**:A 申请 B、B 也申请 A(原版的 `FriendAdd` 只检查了 `_mysql_apply->exists(uid, pid)` 一个方向,所以两条申请都能建),然后两人各接受一条 → **两个单聊会话**。而它后面找单聊会话用的 `SingleChatSession` 视图是按「两个成员」join 出来的,那时会查出两行。

**我的修法**:
- `chat_session.pair_key` 列 = 两个成员 id 排序后拼接,**唯一索引**。`pairKey(a,b) == pairKey(b,a)`,所以并发的两次接受算出同一个 key,只有一个能插入,输的那个重跑读到赢家的会话;
- `FriendAdd` 检查**反向**申请,并把对方的 `event_id` 回给客户端(`ReversePending`),让「再申请一次」这条路一开始就不存在;
- 群聊的 `pair_key` 是 **`NULL` 而不是 `""`** —— 唯一索引允许多个 NULL,只允许一个空串。
- **守着它的测试**:`MutualAcceptanceProducesExactlyOneSession`、`ReapplyingAfterRemovalReusesTheSameSession`、单测 `PairKey.*` 七条。

### 1.4 ★ 九个 RPC 全部没有鉴权

**原版** [`server/proto/friend.proto:9-13`](../../server/proto/friend.proto):

```proto
message GetFriendListReq {
    string request_id = 1;
    optional string user_id = 2;    // 当前请求的发起者用户ID
    optional string session_id = 3; //登录会话ID--用于网关进行身份识别--其他子服务用不到
}
```

九个请求全都同时声明了这两个字段,服务端读的全是 `request->user_id()`,`session_id` **一行没读**。

**后果**:能连到端口的人填谁的 id 就是谁 —— 删别人的好友、读别人的会话列表、看别人的待处理申请。

**我的修法**:契约里**没有** `user_id` 字段;每个面向用户的 handler 第一步是 `resolve(session_id)` 去用户服务换 id。代价是每请求一次 RPC(所以有熔断器)。
- **守着它的测试**:`FriendAuth.MalformedSessionsAreRefusedWithoutAnyUpstreamCall`、`ForgedButWellShapedSessionsAreRefused`、端到端 `ForgedSessionsAreRefusedAsBusinessErrorsNotTransportErrors`。

### 1.5 ★ 处理好友申请:用两个调用方给的 id 定位,可以处理**别人**的申请

**原版**([`friend_server.hpp:163-175`](../../server/friend/source/friend_server.hpp)):

```cpp
std::string eid = request->notify_event_id();   // ⚠️ 读了,但从来没用
std::string uid = request->user_id();           // 被申请人 —— 调用方给的
std::string pid = request->apply_user_id();     // 申请人   —— 调用方给的
bool ret = _mysql_apply->exists(pid, uid);      // 按这一对 id 找申请
```

**后果**:两个 id 都由调用方提供 → 可以处理**任何一对人之间**的申请,而且是**以被申请人的身份**处理。同意之后,那两个陌生人就是好友了。

⚠️ **两个缺陷互相撑着**:`FriendEvent.event_id`([`friend.proto:74-77`](../../server/proto/friend.proto))声明了但**在整个待处理列表 handler 里从来没被 set 过**,所以客户端手上根本没有 event_id 可用 —— 而处理接口也就只能靠两个 user id。**单独修任何一个都会把流程弄断。**

**我的修法**:请求里只有 `event_id`;服务端按它查出申请,校验 `app.peer_id == 调用者`;`GetPendingFriendEventList` 真的 set `event_id`。
- **守着它的测试**:`OnlyTheRespondentCanSettleAndTheRefusalLooksIdentical`(顺带断言两种拒绝**消息完全相同**,否则就是一个「这个 event_id 存不存在」的枚举 oracle)、`PendingListCarriesTheEventId`。

### 1.6 ★ 会话列表:N+1、一个失败整页失败、`operator[]` 造出空资料

**原版**([`friend_server.hpp:305-330`](../../server/friend/source/friend_server.hpp)):

```cpp
bool ret = GetUserInfo(rid, users_id_list, user_list);
if (ret == false) { return err_response(rid, "批量获取用户信息失败!"); }   // ⚠️ 整页失败
for (const auto &f : sf_list) {
    ...
    chat_session_info->set_chat_session_name(user_list[f.friend_id].nickname()); // ⚠️ operator[]
    MessageInfo msg;
    ret = GetRecentMsg(rid, f.chat_session_id, msg);   // ⚠️ 每个会话一次 RPC,串行
    if (ret == false) { continue; }
}
```

三个问题叠在一起:

| 问题 | 后果 |
|---|---|
| 用户服务失败 → 整个调用失败 | 一次资料查询慢,用户的**整个会话列表变空白页** |
| `user_list[...]` 用 `operator[]` | 已注销的好友**默认构造出一个空 UserInfo**,渲染成一个没名字没头像的会话,并且 `success=true` |
| 每个会话一次 `GetRecentMsg` | 50 个会话 = 50 次串行往返;消息服务只是慢的话,要等 50 个超时 |

**我的修法**:
- 会话行是自己的表,**永远返回**;资料/预览拿不到就 `partial=true`;
- 全部用 `find()`,查不到就留空 —— 没有假资料;
- 一次 `GetSessionsLastMsg` 拿全页预览(这个批量 RPC 是我写 message 服务时加的,这里是它第一个调用方)。
- **守着它的测试**:`DegradesToIdsWhenTheProfileServiceIsUnavailable`、`SurvivesAnUnavailableMessageServiceWithoutPreviews`、`ADeletedPeerLeavesTheNameEmptyRatherThanLookingReal`、`OneBatchCallPerPageNotOnePerFriend`、`OneLastMessageCallForTheWholePage`。后两条是用桩的调用计数器**直接断言调用次数**。

### 1.7 ★ 删好友把整段对话删掉了

**原版**:`FriendRemove` 删关系之后调 `_mysql_chat_session->remove(uid, pid)`,把会话行和**所有成员行**一起 erase。

**后果**:message 服务是**靠成员身份授权历史消息读取**的。成员行没了 → 这段对话**谁也读不了**,包括当事人自己。「删好友」变成了「销毁双方的聊天记录」。

**我的修法**:只删 `relation` 两行。关系结束,记录留下:历史还能翻,发消息因为不再是好友而被拒。
- **守着它的测试**:`EndsTheRelationshipButKeepsTheConversation`。

### 1.8 ★ 建群:创建者可能不在群里,群成员可以是任意陌生人

**原版**:
```cpp
for (int i = 0; i < request->member_id_list_size(); i++) {   // 只写客户端给的
    ChatSessionMember csm(cssid, request->member_id_list(i));
}
```
契约注释要求「客户端记得把自己也加进去」,并且**对成员是谁没有任何规则**。

**后果**:客户端忘了加自己 → 建出一个自己不在的群:自己的会话列表里看不见,没人能管理它。而没有成员规则 = 这个 RPC 是一个**把任意陌生人拉进群**的原语(spam primitive)。

**我的修法**:`normalizeMembers()` 由**服务端**把创建者加进去、去重、排序;并且要求**每个成员都已经是创建者的好友**。
- **守着它的测试**:`CreatorIsAddedEvenWhenTheClientOmitsThem`、`MembersMustAlreadyBeFriends`、单测 `MemberList.*` 七条。

### 1.9 ★ 知道一个会话 id 就能列出它的全部成员

**原版**的 `GetChatSessionMember` 拿到 `chat_session_id` 直接查成员表返回,**没有任何成员校验**。

**我的修法**:先 `isMember(session, caller)`,不是成员就拒。三态 —— 查不出来时**拒绝**而不是放行。
- **守着它的测试**:`MemberListRequiresMembershipAndPages`。

### 1.10 好友列表会**静默丢人**,而且顺序不确定

**原版**:
```cpp
for (const auto & user_it : user_list) {          // 遍历的是 unordered_map
    auto user_info = response->add_friend_list();
    user_info->CopyFrom(user_it.second);
}
```
遍历的是**批量资料查询的结果 map**,不是好友 id 列表。资料里少一个人,好友列表里就少一个人,`success=true`。而 `unordered_map` 的迭代顺序不确定 → **同样的数据,两次请求的好友顺序可能不同**。

**我的修法**:遍历自己表里的行,资料查不到就只填 id(`fillProfile`)。顺序由 keyset 分页的 `ORDER BY` 决定。

### 1.11 所有列表都没有分页
原版的好友列表、会话列表、待处理申请、群成员全是一次返回全部。我的四个列表全部是 keyset 分页 `(create_time DESC, id DESC)`,`size` 必填且服务端 clamp。

### 1.12 好友服务直接查 ES,一个索引两个 owner
原版持有 `ESUser` 自己查索引。索引是用户服务写的 → **mapping 想改必须两个服务同时发版**。我的做法是把搜索转发给 `UserService::UserSearch`,本服务只做「已是好友 / 我申请过 / 他申请过我 / 陌生人」的注解 —— 注解才是真正属于这里的部分。

---

## 二、我补的健壮性增强

| 项 | 原版 | 我的做法 | 为什么 |
|---|---|---|---|
| 数据库错误语义 | `bool`,失败和「没有」不分 | 三态 `Tri{Yes,No,Unknown}` + `DbResult` | 两个调用点都是**授权输入**,失败必须闭 |
| 上游故障 | 每次都完整等一个超时 | 两个 `Breaker`,**只对传输层失败计数** | 9 个 worker 全等超时 = 服务停摆,而健康检查全绿 |
| 熔断器与信道顺序 | — | `choose()` 失败**先返回,不消耗半开探针** | 拿了探针不打电话,半开状态永远等下去 |
| 启动门禁 | 无 | MySQL 探四张表,失败拒启;user/message **不设门禁** | 见 [`../14-friend.md`](../14-friend.md) §四.1 |
| 关停 | 无 | 先 `unregister()` → grace → `Stop(0)+Join()` | 摘除要传播,先停端口会拒掉窗口内的请求 |
| 输入校验 | 几乎没有 | id 形状、群名 UTF-8 + 码点长度 + 控制字符 + 首尾空白、页大小、关键词长度 | 群名会显示在别人旁边、会进日志 |
| 页大小上限 | 无 | 50,**故意压在** `GetMultiUserInfo` 的 100 之下 | 取满 → 哪天一页要多解析一批 id 就在边界失败 |
| 枚举一致性 | — | `static_assert` 把 ODB 的 `kKindSingle` 和 proto 的 `SessionKind::SINGLE` 钉住 | 重排 proto 枚举 → **构建失败**,而不是每一行被重新解释 |
| 申请对象存在性 | 不检查 | `FriendAdd` 先确认被申请人存在 | 否则申请永远躺在表里,进不了任何人的待办 |
| 错误信息 | 「没找到申请事件」/「不是成员」措辞各异 | 「不存在」和「不是你的」**用同一句话** | 否则是枚举 oracle |
| 网关所需信息 | 客户端自己传 `apply_user_id` | 服务端在响应里回 `applicant_id` | 同一条 id,来源从「客户端声称」变成「服务端读出」 |

---

## 三、测试的重写

| | 原版 | 我的 |
|---|---|---|
| 测试文件 | **没有**(`server/friend/` 下只有 source 和 dockerfile) | 三层 |
| 纯逻辑单测 | 0 | **24**(`unit_test.cc`:pairKey 7 条、成员归一化 7 条、校验规则 10 条),不需要任何服务 |
| 桩上游集成 | 0 | **38**(`direct_test.cc`:自己 fork 起 user / message 两个桩,真 MySQL) |
| 端到端 | 0 | **7**(`friend_client.cc`:etcd 服务发现 + 真 user + 真 message + 真 transmit) |
| 关键覆盖 | — | 每条 §一 的缺陷都有一条以它命名的回归测试;负载均衡分布;**主动摘除比租约到期快**;跨服务交接(在这里建的会话,transmit 发进去的消息,能作为预览读回来) |

★ 值得单独说的两条:
- `OneBatchCallPerPageNotOnePerFriend` / `OneLastMessageCallForTheWholePage` 用桩的**调用计数器**断言「一页 = 一次调用」。N+1 是性能问题,而性能问题通常没有测试守 —— 把它变成一个可执行的断言,它才不会在下次重构时悄悄回来。
- `AStoppingInstanceIsWithdrawnFarFasterThanItsLeaseWouldExpire` 是从 message 服务那次教训继承来的(SIGTERM 那个坑):不断言「摘掉了」,断言「**比租约 TTL 快得多**」。

---

## 四、有意保持一致的地方(以及为什么不改)

| 项 | 原版怎么做 | 我为什么保留 |
|---|---|---|
| 关系表存**两行**(双向) | `relation(uid,pid)` + `relation(pid,uid)` | 存一行 + 查两次的写法会让「我的好友列表」变成 `OR` 查询,索引用不上。冗余一行换一次单列索引扫描,划算 |
| 会话名和头像**不落库**(单聊) | 现取对方的昵称头像 | 落库就要处理「对方改昵称」的失效,而这个服务收不到那个事件 |
| 群名落库 | 群名存在会话行上 | 它不是任何人的资料,没有别处可取 |
| 用 `success=false` 表达业务错误,不用 `cntl->SetFailed()` | 一致 | 业务错误进 brpc 的错误通道会被当成传输失败,踩重试白名单 |
| 一个服务一个 brpc 端口,不做 HTTP | 一致 | 对外的协议转换是网关的事 |
| 好友申请**不带附言** | 一致 | 加一个字段就要加一套长度/内容校验,而它不影响任何设计决策 |

---

## 五、工程约定上的替换(无优劣)

| 项 | 原版 | 我的 |
|---|---|---|
| 命名空间 | `bite_im` | `chat_im` |
| 代码组织 | 单文件 636 行(service + server + builder) | 五个文件:policy(纯函数)/ store(事务)/ upstream(两个客户端)/ service(handler)/ server(装配) |
| 数据访问 | 四个表封装 `Xxxable`,每个方法一个事务 | 一个 `FriendStore`,**一个操作一个事务** |
| 注释/日志 | 中文 | 英文(北美作品集) |
| 构建 | Makefile 风格 CMake | 统一的 `myim/CMakeLists.txt`,protoc/ODB 生成物进构建目录 |
| 配置 | `friend_server.conf` | `friend.conf`(+ 提交进库的 `.example` 模板,密码不进库) |
| 端口 | 10006 | 10006(**一致**,沿用原版) |

---

## 六、面试怎么讲这些差异

▎**30 秒版**
> 「好友服务我重写了三个层面:**安全**(原版九个接口的用户身份都是调用方自己填的,我改成用会话去用户服务换)、**一致性**(接受好友申请原版是四个事务、第一步就把申请删了,我收成一个事务,并且用 `pair_key` 唯一索引保证一对好友只有一个会话)、**可用性**(原版一次资料查询失败就返回空白的会话列表,我改成降级 + `partial` 标记)。另外原版有一条空指针路径,一个 RPC 就能把进程打掉。」

▎**「你发现过什么问题」**(A1,首选)
> 「原版删好友的时候会去查这两个人的单聊会话,`query_one` 找不到会返回空指针,而代码直接解引用了。它包在 try/catch 里,看着像处理过错误 —— 但段错误不是异常。**任何登录用户,对一个不是自己好友的 id 调一次删好友,整个服务进程就没了。** 我的修法不是加判空,是让那条路根本不需要查会话表,再加一条回归测试守着。」

▎**「跨多张表的写你怎么保证一致」**(A2)
> 「接受一条好友申请要动四张表。原版是四个独立事务,而且第一个事务就是删掉申请 —— 断在第二步,申请被消费了、好友没成、被申请人连这条请求都看不见了。更糟的是这条路会被 brpc 默认重试打过来,而那时申请已经不在了,客户端拿到一个失败,系统里留着半成品。我改成一个事务,申请是 settle 不是 delete,`event_id` 由客户端持有 —— 幂等键必须来自重试边界之外。」

▎**「并发怎么处理」**(A3)
> 「两个人同时接受对方的好友申请。原版每次接受都新建一个会话 id,所以会产出两个会话。我在会话表上加了一列 `pair_key`,是两个成员 id **排序后**拼起来的,加唯一索引 —— 两边算出同一个 key,只有一个能插进去,输的那个重跑就读到赢家的会话。**把不变量写进索引,比写进代码可靠。** 顺带还买到两件事:找一对好友的会话变成一次点查,以及单聊的对方可以直接从会话行推出来,渲染会话列表不用再查成员表。」

▎**如果被问「那你还有什么没做」**(铁律 3,必须能答)
> 「服务间没有认证 —— `GetSessionMembers` 谁都能调,我把它限了大小并写进契约注释,但没堵上。还有 message 和 transmit 现在仍然直读我这张成员表,替代它的 RPC 我实现并测过了,但**迁移没做**。这两条我是分析出来的,不是修掉的。」

---

## 七、自测

- [ ] 能说出 A1 的触发方式,以及为什么 `catch (std::exception&)` 接不住
- [ ] 能背出原版接受申请的四个事务,以及断在每一步留下什么
- [ ] 能说清 `pair_key` 为什么必须排序,以及它额外买到的两件事
- [ ] 能说出「`event_id` 声明了但从来没被 set」和「按两个 user id 定位申请」为什么是**互相撑着**的两个缺陷
- [ ] 能说出会话列表那三个问题(整页失败 / `operator[]` / N+1)分别的用户可见后果
- [ ] 能说出删好友为什么不能删会话,而且这个理由是**跨服务**的
- [ ] 能说出我**保留**了原版哪四件事,各自的理由
- [ ] 能说出哪些是「我分析出来的」而不是「我修掉的」
