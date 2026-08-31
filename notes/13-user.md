# 13. UserServer(用户管理服务)

> **这篇讲整个系统里唯一持有「身份」的服务。** 别的服务都只存一个 `user_id` 当外键、不存任何资料,所以**一个人改昵称时全系统只有这一行会变**;反过来,**每一个已认证请求的可用性都挂在它身上**。
>
> 和已有笔记的关系:
> - [`15-message-mq.md`](15-message-mq.md) / [`16-transmite.md`](16-transmite.md) 里那个「向用户服务批量取发送者资料」的被调方,就是这篇的主角。`GetMultiUserInfo` 的契约是**在这个服务存在之前就冻结**的,这篇讲那个决定的代价和红利。
> - [`12-fileserver.md`](12-fileserver.md) 定的规矩「二进制永不走业务链路,只传 id」在这里第一次被**别人的设计**挑战:原版的头像修改是把图片字节发给用户服务,由它转发文件服务。
>
> 主线:**「身份从哪里来」这一个问题,决定了这个服务一半的设计。** 原版的答案是「调用方在请求里填 `user_id`」,我的答案是「契约里根本没有这个字段」。深挖专栏 B1 专门讲这个。

> ⚠️ **实现状态 & 这篇的性质(铁律 3)**
>
> - `myim/user` **已实现**(2026-08-31 提交 `ec1d640`):14 个 RPC,**36 单测 + 37 直连集成 + 9 端到端 = 82 项全绿**,另有 1 个跨服务契约交接检查 `handover_check` 和 1 个手工短信验证 `sms_manual_check`。
> - **这篇笔记是 2026-08-31 回补的**,写在实现之后。所以正文里凡是「我的做法」都是**代码里真的有**的,可以直接点到文件行号;凡是标 ⬜ 的都在 §八,和已实现内容严格分开。
> - **我的实现和原版的逐条差异**在 [`microservices/13-user-diff.md`](microservices/13-user-diff.md),这篇不重复展开代码对比,只在需要讲清「为什么这么设计」时引一小段。
> - user 是 **深挖档**(见 `WORKFLOW.md` 深度分级),所以有深挖专栏。

---

## 零、一句话定位 + 心智图

**用户服务 = 系统里唯一能回答「你是谁」的地方。它回答身份,不回答权限。**

| 角度 | 答案 | 一句话记忆 |
|---|---|---|
| ① 职责与边界 | 注册 / 登录 / 会话 / 资料 / 搜索。**不做授权**、不存头像字节、不管好友关系 | 身份(who)在这儿,权限(may)不在这儿 |
| ② 接口契约 | 14 个 RPC。**没有一个请求带调用方的 `user_id`** | 把危险字段删掉,比「记得校验」强 |
| ③ 数据模型 | MySQL(真相)+ Redis(会话/限流)+ ES(派生的可搜索副本) | 派生 = 可以事后重建,所以它的失败不该失败请求 |
| ④ 组装与启动 | 门禁**按依赖性质分三档**:MySQL 拒启 / Redis 拒启 / ES 照常启动+暂停索引 | 「挂了就别启动」和「挂了降级」是两种依赖 |
| ⑤ 请求调用链 | 每条已认证链路的第 0 步都是 **session → user_id**;最热的 RPC 是 `AuthenticateSession` | 读远多于写,而且读全是同一个读 |

**三档分级(面试怎么用)**

| 档 | 内容 | 怎么用 |
|---|---|---|
| **A** | **A1** 契约里带调用方 `user_id` = 没有鉴权(而 `session_id` 声明了却一行没读)<br>**A2** 空密码能登进任意「手机注册」账号 —— 三个各自合理的决定叠出来的<br>**A3** 原版的 ES「索引配置」其实是一份**文档**,搜索能用是碰巧;**把这个 bug 修对反而会弄坏搜索** | **主动抛**,背到脱口而出 |
| **B** | 三态查询结果(Found/NotFound/Unavailable) / MySQL 是真相 ES 是派生 + backlog 修复回路 / 三档启动门禁 / 乐观锁防丢更新 / Redis 默认永不超时 / 会话 TTL 滑动过期只在过半后写 / 熔断器只对传输层失败计数 / 不用厂商 SDK 的 ABI 理由 | 被问到能答 |
| **C** | hiredis 宏和 brpc enum 撞名要靠 include 顺序 / `dypnsapi` 的签名要 RFC3986 而不是表单编码 / `pbkdf2-sha256$iter$salt$hash` 的分隔符选 `$` | 读代码时别困惑,面试用不到 |

**拓扑位置(★ 这个服务的形状很特别)**

```
        网关 ──每个请求一次 AuthenticateSession──┐
     message ──批量取发送者资料 GetMultiUserInfo─┤
  friend(未实现)──搜索 + 资料 ─────────────────┤──▶ 【用户服务】──▶ 短信提供商(唯一的对外依赖)
                                                 │
        (transmit 故意不调它,见 16 号笔记 §五.2)  ┘
```

★ **它几乎不依赖任何内部服务,却是所有人的依赖。** 唯一的对外调用是短信提供商 —— 一个只在注册/登录/换绑三条路上用到的付费第三方。这决定了两件事:它的**可用性等级必须是全系统最高**,而它的**依赖故障不能拖垮它自己**(所以短信前面有熔断器)。

---

## 一、职责与边界

### 1.1 ★ 「身份」和「权限」的分界线

这是这个服务最重要的一条边界,而且很容易被写糊。

| | 谁回答 | 例子 |
|---|---|---|
| **身份**(authentication):你是谁? | **用户服务** | 这个 `session_id` 属于 `uid-7`,它没过期 |
| **权限**(authorization):你能不能做 X? | **网关 + 每个业务服务** | `uid-7` 能不能读会话 `S9` 的历史 → message 服务查会话成员表 |

**为什么必须分开:** 权限规则是**业务的属性**,不是身份的属性。「谁能往群里发消息」属于 friend/transmit 的业务,「谁能删一条消息」属于 message 的业务。如果把这些塞进用户服务,那么**每加一个业务功能都要改用户服务** —— 而用户服务是所有人的依赖,改它的成本是最高的。

▎**面试话术**:「我的用户服务只回答『你是谁』。权限判断留在各业务服务里,因为权限规则是业务的属性 —— 放进身份服务会让每个新功能都要动那个所有人都依赖的服务。代价是每个业务服务都得自己做授权,所以我在 message 和 transmit 里都是拿会话成员表那一次查询同时回答『发给谁』和『你有没有资格』。」

### 1.2 它不做的三件事

| 不做 | 谁做 | 为什么不在这儿 |
|---|---|---|
| 存头像**字节** | 文件服务,而且是**客户端直传** | `base.proto` 定的规矩:二进制不走业务链路。原版让用户服务收 `bytes avatar` 再转发文件服务,买来了一个硬依赖、一个无界请求体、一个失败后的孤儿文件、和一个被上传全程占住的 worker 线程 |
| 好友关系 / 会话成员 | friend 服务(**未实现**,表暂借在 message) | 见 `myim/common/session_member_table.hpp` 的 `TODO(friend-service)` |
| 授权 | 网关 + 各业务服务 | §1.1 |

### 1.3 ★ 读写比:最热的 RPC 只有一个

14 个 RPC 里,**12 个需要会话**。而网关是**每一个**请求都要先问一次 `AuthenticateSession` —— 所以真实流量长这样:

```
AuthenticateSession   ████████████████████████████████  (每个请求 1 次)
GetMultiUserInfo      ███                               (每页消息 1 次,批量)
GetUserInfo / Search  █
注册/登录/改资料       ▏                                (人一辈子几次)
```

这个形状推出了三个设计决定:

1. `AuthenticateSession` 的响应**只有 user_id**,不带任何资料 —— 它不读 MySQL,只读一次 Redis。
2. 会话的**滑动过期只在剩余 TTL 过半后才写**。每次都续期 = 在全系统最热的读路径上做写;从不续期 = 用户聊到一半被登出。
3. Redis 的超时必须**很短**(我设 300ms):如果它半秒内答不上来,它就不会答了,而这条路上每个请求都要等它。

---

## 二、接口契约(proto)

`myim/proto/user.proto`,14 个 RPC 分四组:

| 组 | RPC | 备注 |
|---|---|---|
| 密码认证 | `UserRegister` `UserLogin` | |
| 手机认证 | `GetPhoneVerifyCode` `PhoneRegister` `PhoneLogin` | 契约里**没有** `verify_code_id` |
| 会话生命周期 | `Logout` `AuthenticateSession` | ★ 原版这两个都没有 |
| 读 | `GetUserInfo` `GetMultiUserInfo`(★ 冻结) `UserSearch` | |
| 写 | `SetUserAvatar` `SetUserNickname` `SetUserDescription` `SetUserPhoneNumber` | |

### 2.1 ★★ A1 档:契约里根本没有调用方的 `user_id`

**原版的契约**(`server/proto/user.proto`):

```protobuf
message SetUserNicknameReq {
    string request_id = 1;
    optional string user_id = 2;    // 网关鉴权之后填入的字段
    optional string session_id = 3; // 客户端身份识别的关键字段
    string nickname = 4;
}
```

五个请求都长这样。而实现里(`server/user/source/user_server.hpp`):

```cpp
std::string uid = request->user_id();   // ← 直接用调用方给的
// session_id 一次都没读
```

**后果:任何能连上这个端口的人,都能改任意用户的昵称/签名/头像/手机号,也能读任意用户的手机号。** 不是「鉴权做得不严」,是**鉴权根本不存在** —— `session_id` 这个字段在整个服务里出现零次。

**我的契约**:这个字段**不存在**。每个已认证请求只带 `session_id`,服务自己解析:

```protobuf
message SetUserNicknameReq {
    string request_id = 1;
    string session_id = 2;  // identifies the caller; there is no user_id field
    string nickname   = 3;
}
```

```cpp
// myim/user/source/user_service.hpp
const std::string uid = authenticate(request->session_id());
if (uid.empty()) return fail("session is invalid or expired");
```

★ **为什么是「删字段」而不是「加校验」:** 加校验是一条**要靠人记住**的规则 —— 第 15 个 RPC 是三个月后另一个人加的,他会照抄前 14 个的样子,然后漏掉那一行。字段不存在,就**没有能漏掉的东西**;想退回旧设计得先改 proto,那是一次显式的、review 看得见的动作。

> 唯一的例外是 `GetMultiUserInfo`,它收 `user_id` 列表 —— 因为它的调用方是**另一个服务**在拼装一页消息,不是终端用户。这个豁免的代价在深挖专栏 B1 讲。

▎**面试话术**:「参考实现的请求里有一个 `user_id` 字段,注释写着『网关鉴权后填入』,同时还有一个 `session_id` 字段。我读实现的时候发现 `session_id` 一行都没被读过,服务直接信了 `user_id`。这不是校验不严,是任何能连到端口的人都能改任意人的资料。我的修法不是加校验,是**把字段从契约里删掉** —— 校验要靠人记住,不存在的字段没法漏。」

### 2.2 ★ 冻结的 `GetMultiUserInfo`:先有契约,后有服务

这个 RPC 是**在用户服务存在之前就写好的**。当时 `user.proto` 里只有它一个,message 服务对着一个桩(`message/test/fake_user_service.hpp`)开发并测完了。写在那个桩里的**主张**是:message 服务只通过 proto 契约 + etcd 发现访问它的依赖,所以真服务落地时 message 侧一行都不用改。

**主张要能被验证,否则就只是句好话。** message 自己的测试证不了 —— 它自己起桩。所以我写了第三个二进制:

```
myim/user/test/handover_check.cc
  用真账号往存储里放一条消息 → 问 message 服务要这条消息
  → 断言返回的发送者昵称是那个真账号的昵称
  前提:桩没有注册。任何来自桩的答案都算这个检查失败。
```

跑过了,**message 服务一行没改**。

★ 代价也要说清楚:字段号、字段名、语义都被冻住了。所以这一块在 proto 里带 `★ FROZEN` 标记,`user_id_list` 这个稍显啰嗦的名字也保留了 —— 改名会让一个已测好的服务重新编译和重测,换来的只是好看一点。

### 2.3 只有批量,没有单个 —— 而且部分成功是合法的

**没有** `GetUserInfoById(uid)` 这种单查接口,是故意的:message 服务的每个调用点都是从「一页消息里收集到的一堆 sender_id」出发的,给它一个单查接口,唯一效果是招来一个 N+1。

**部分成功的语义写进了契约:**

```protobuf
// 没解析出来的 id 直接从 map 里缺席,而不是映射到一个空的 UserInfo。
map<string, UserInfo> users_info = 4;
```

⚠️ **配套的坑写在契约注释里**:调用方必须用 `find()` 而不是 `operator[]` —— 后者会给缺失的键**默认构造一个空白资料**,然后带着 `success=true` 发出一条没有发送者的消息,日志里什么都没有。

对比原版:它拿结果数量和请求数量比,**不等就整批失败**。所以一个注销过的账号能让**整个会话读不出来**;而且同一个 id 传两次也会触发 —— SQL `IN` 会去重。

### 2.4 契约里没有 `verify_code_id`:把状态推给提供商

原版:自己生成 4 位码 → Redis 存 `code_id -> code` → 把 `code_id` 返回客户端 → 校验时比对这两个值。

⚠️ **那个键里没有手机号。** 所以「用自己的手机号拿一个码」+「拿这个 `code_id`/`code` 去登录别人的手机号」是成立的 —— 校验只问「码对不对」,从不问「这个码是发给谁的」。

我用的是提供商的**号码验证产品**(阿里云 dypnsapi 的 `SendSmsVerifyCode`/`CheckSmsVerifyCode`):码由提供商生成、绑定号码、设过期、校验。**这个服务从来看不到也不保存任何验证码。**

★ 这不是「避免了一个 bug」,是**消除了一整类 bug**:契约里没有 `code_id`,就**没有可以对不上的东西**。手机号本身就是键。

### 2.5 原版没有的两个 RPC,为什么必须有

| RPC | 原版 | 为什么必须有 |
|---|---|---|
| `Logout` | **完全没有** | 和「永不过期的登录标记」凑在一起,就是 §三.5 那个**永久锁死** |
| `AuthenticateSession` | 没有,**网关直接读用户服务的 Redis** | 会话怎么存是实现细节;第二个服务开始读那些键的那一刻,它就不再是实现细节了 —— 想换存储、想加前缀、想改 TTL,都变成跨服务的协同发布 |

★ `AuthenticateSession` 还顺手解决了一个更隐蔽的问题:网关直读 Redis 时,**网关必须知道用户服务的 Redis 地址和密码**。凭据的扩散比接口的扩散更难收回。

### 2.6 `username` 和 `nickname` 拆成两个字段

原版用**昵称**同时当登录名和显示名,这在逻辑上不可能成立:

- 它必须**唯一**,因为它是凭据
- 它必须**可改**,因为它是显示名
- ⇒ 改个昵称就把自己的登录名交出去了,下一个人可以立刻占用

拆开之后:`username` 不可变、ASCII、唯一、**不进搜索索引**;`nickname` 可改、不唯一、utf8mb4(emoji 和中文是它存在的意义)。

⚠️ 这个错位在原版里还有一个连锁反应 —— 见 §三.3 和 A2。

### 2.7 失败用 `success=false`,不用 `SetFailed`

全项目一致的规矩,理由在 [`5-brpc.md`](5-brpc.md):controller error 是**传输层失败**,brpc 默认 `max_retry=3` 且**退避为 0**,会把它重发到别的节点。「密码错误」「昵称被占用」如果走 controller error,就变成对同一个数据库的 4 倍放大。

---

## 三、数据模型设计

三个存储,每个都有独立理由,**一致性等级不同**:

| 存储 | 存什么 | 权威性 | 失败时怎么办 |
|---|---|---|---|
| **MySQL** | `user` 表 = 账号本体 | ★ **唯一真相** | 请求失败(改动没发生) |
| **Redis** | 会话 `sess:`/`uses:`、短信限流 `smsreq:` | 短命,可丢 | **fail closed**(拒绝,不放行) |
| **Elasticsearch** | 公开字段的**派生副本** | 派生,可重建 | 请求**照常成功**,记 backlog 稍后修 |

★ 「派生」这个词是可操作的:**ES 里没有任何 MySQL 里没有的东西**,所以任何时候都能从 MySQL 重建。这个性质**只在「先写 MySQL」的顺序下成立** —— 原版是先建索引再插库(注册第 6 步失败时行已经在库里了,反过来另一些路径先动 ES),一旦顺序反了就没有可以重建的源。

### 3.1 `NULL` 而不是空串 —— 一个会在第二个账号上炸的坑

`_username` / `_phone` / `_password` 三列可空,而「没有」**必须存 NULL,绝不能存 `""`**。

⚠️ **MySQL 的唯一索引允许任意多个 NULL,但只允许一个空串。** 所以「这个账号没绑手机号」写成 `""`:第一个这样的账号成功,**第二个开始全部撞唯一键**,而报错是一句面向列的 duplicate key,注册接口对着它无话可说。

### 3.2 ★ 乐观锁:ODB 的 `update()` 写的是**全部列**

每个资料修改都是 read-modify-write:读出行 → 改一个字段 → 把对象写回去。而 ODB 的 `update()` **写所有列**,不是只写改过的那个。

没有版本列时:

```
设备 A 读到行(nickname=老王, avatar=旧)
设备 B 读到行(nickname=老王, avatar=旧)
A 改昵称 → 写回(nickname=小王, avatar=旧)
B 改头像 → 写回(nickname=老王, avatar=新)   ← A 的改名被静默回滚
两个请求都返回 success=true
```

修法是 `#pragma db object table("user") optimistic` + 一个 `#pragma db version` 列,输的那次 `update` 抛 `odb::object_changed`,我的 `classifyDbException` 把它归成 `DbResult::Retry`,`applyEdit()` **重新加载后整体重试**(最多 3 次)。

★ **重试必须包含「重新读」这一步。** 复用第一次读到的对象去重试 = 把那个陈旧副本再写一遍,正好是它要防的丢更新。这一点在 `applyEdit()` 的注释里写着,因为它是最容易写错的地方。

> ⚠️ 诚实记录:**这个文件的第一版就是没有版本列的**,和原版一样。是写并发测试(`ConcurrentEditsOfDifferentFieldsDoNotOverwriteEachOther`)时暴露的。

### 3.3 ★★ A3 档:原版的「索引配置」其实是一份文档

`server/common/icsearch.hpp` 的 `ESIndex::create()`:

```cpp
bool create(const std::string &index_id = "default_index_id") {
    ...
    auto rsp = _client->index(_name, _type, index_id, body);   // ← index() 写的是 DOCUMENT
}
```

elasticlient 的 `index()` 发的是 `PUT /user/_doc/default_index_id` —— 那份精心写好的 `settings` + `mappings` JSON,**被当成一个文档的 body 存进了索引里**,`_id` 叫 `default_index_id`。真正的 mapping 从头到尾是 **ES 自己猜的**(dynamic mapping,第一份文档写进去时创建)。

**为什么它看起来能用:** ES 对字符串的猜测是 `text` + 自动加一个 `.keyword` 子字段。而原版的搜索查询写的正好是 `phone.keyword` / `user_id.keyword`:

```cpp
ESSearch(_es_client, "user")
    .append_should_match("phone.keyword", key)
    .append_should_match("user_id.keyword", key)
```

★★ **所以「修好这个 bug」会把搜索弄坏** —— 一旦 mapping 真的按声明生效,`phone` 就是纯 `keyword`,`phone.keyword` 这个子字段**不存在了**,那两个 should 子句全部失效。一个从未生效的配置,和一份**依赖它未生效**的查询,互相扶着站了很久。

▎**面试话术**:「参考实现里有一段创建 ES 索引的代码,写得很正经:settings、mappings、每个字段的类型和分词器都有。我读客户端库的时候发现它调的是 `index()`,那是写文档的接口 —— 那份 mapping 被当成一个 body 存成了一条数据,真正的 mapping 一直是 ES 猜的。更有意思的是它的搜索**依赖**这个 bug:它查的是 `phone.keyword`,而那个子字段只有在 ES 猜出来的动态 mapping 里才存在。把配置改对,搜索反而会坏。ES 的 mapping 建完不能改,所以这类问题只能靠**启动时校验**发现,我的做法是把 mapping 收成一个函数,服务端启动建、索引失败后重建、测试自己建,三处共用一份。」

**我的做法**(`myim/user/source/user_index.hpp`):mapping 只有一份定义(`ensureUserIndex()`),三个使用者共用;`ESIndex::create()` 走真正的建索引接口;建不出来时**服务照常启动但暂停索引**(见 §四.1)。

### 3.4 索引字段的四个决定

| 字段 | 类型 | 可搜索 | 为什么 |
|---|---|---|---|
| `user_id` | keyword | ✅ | 是标识符,要整体匹配;它也是「把调用方自己排除掉」用的字段 |
| `nickname` | text + **ik_max_word** | ✅ | 索引存在的理由。中文昵称靠分词才能被片段命中 |
| `phone` | keyword | ✅ 但**不回显** | 已经知道号码的人可以找到人;而**搜索结果里绝不返回手机号** —— 这里手机号本身是登录凭据,回显它比隐私泄露更糟 |
| `description` | text + ik | ✅ | |
| `avatar_id` | keyword | ❌ (`index: false`) | 存着让搜索结果能渲染头像,但没人搜文件 id |
| `username` | — | **整个字段不进索引** | ★ 它是凭据。一份可枚举的登录名清单是给撞库送礼 |

⚠️ 两个具体的坑(都在 `4-etcd.md`/`6-es.md` 之外,属于 ES 7.17 实测):
- 想「存但不可搜」要写 `index: false`,**不是 `enabled: false`**。`enabled` 只对 object 字段和 `_source` 有效,写在 keyword 上 ES **整份 mapping 拒绝**。原版的 `append(..., bool enabled)` 生成的正是 `enabled`。
- `analyzer` 只能给 `text`,给 keyword 也会被拒。

### 3.5 Redis 键空间:三个前缀,全部有 TTL

```
sess:<ssid>     -> user_id     会话本体
uses:<uid>      -> ssid        这个用户当前持有哪个会话
smsreq:<phone>  -> 计数器      当前窗口内请求过几次码
```

原版:三类键(会话、登录标记、验证码)**共用一个无前缀的命名空间、同一个 db**,而且会话键**没有过期时间**。

⚠️ 于是一个会话 ID 和一个 `code_id` 撞上,就是**一个四位验证码覆盖掉一个活会话**,并顺手带来一个五分钟的 TTL。前缀让三个空间**在构造上不相交**,顺带让人能看清里面到底有什么。

★ **两个原子性:** `issue()` 和 `allow()` 都是 Lua 脚本,不是几条命令。
- `issue`:读旧会话 → 删旧会话 → 写新会话 + 写归属。中间被另一次登录插进来,会留下一个**没有归属记录的活会话**,于是第三台设备也能登进来,单会话性质**静默腐化**。
- `allow`:`INCR` 后 `EXPIRE`。两个来回可能出现「计数器加了但永远没设 TTL」,之后**这个手机号再也拿不到验证码**。

⚠️ **`issue()` 的脚本不是 Redis Cluster 安全的**:它从读到的 value 拼出 `sess:<old>`,客户端无法知道这个键落在哪个 slot。这一条在代码注释里写明了 —— 单节点部署可用,上集群需要按 user id 做 hash tag。

### 3.6 为什么 backlog 单独一张表

`user_index_backlog` 和 message 服务的 `index_backlog` 机制完全一样,但**故意不复用**:复用意味着**改一个已经上线且测过的服务的 schema**,去迁就一个还没写的服务。重复的代价是几十行;另一条路的代价是对着能跑的代码做迁移,换来零行为收益。

它的主键是 `user_id` 本身、没有代理键:同一个用户重复失败**撞主键然后 update**,所以一个用户永远只有一行。修复任务从 MySQL 重读当前值,所以**只需要记身份,不需要记内容**。

---

## 四、组装与启动

`UserServiceImpl`(业务)/ `UserServer`(持有零件、跑和停)/ `UserServerBuilder`(装配 + 顺序规则),和前四个服务同一套三层。

### 4.1 ★ 启动门禁按「依赖挂了会怎样」分三档

| 依赖 | 门禁 | 理由 |
|---|---|---|
| **MySQL** | **拒绝启动**(`abort()`) | 它持有每个账号的唯一权威副本。连不上还启动 = 对所有人回答「查无此人」,比缺席更糟 |
| **Redis** | **拒绝启动** | 14 个 RPC 里 12 个要会话,而会话 **fail closed** ⇒ 这个实例会把自己注册成健康的,然后拒绝每一个已认证请求 |
| **Elasticsearch** | **照常启动**,索引暂停 + 修复回路重试 | 搜索降级 ≠ 服务错误。⚠️ 而且「照写不管」比「不写」更糟:第一份文档会**自动建出一个猜的 mapping,事后改不了** |
| **短信提供商** | **完全不设门禁** | 付费第三方,唯一的探活方式是发一条短信 |

★ 这张表是 message 服务那条经验的延续(见 15 号笔记),但**多了一档**:message 是「MySQL 拒启 / ES 降级 / user 不设门禁」,user 这里 Redis 进了「拒启」档 —— 因为 fail-closed 的东西挂掉时,服务是**假装健康地全面拒绝**,那是最坏的一种故障形状。

### 4.2 修复回路:两件只在出事后才有用的事

`UserServer::repairLoop()`,每 30s:

1. 索引没建成 → 再试建索引;成了就 `setIndexReady(true)`,恢复索引写入
2. 排空 backlog:从 MySQL(权威副本)重读用户,重写 ES 文档

没有它,一次启动时的 ES 故障会让**这个实例整个生命周期都不索引任何东西**,期间注册的每个用户永久搜不到。

⚠️ 排空时遇到 MySQL 不可用会 `break` 而不是继续 —— 权威源读不到时,重建是没有意义的动作。

### 4.3 有序关停:先摘 etcd,再多服务一会儿

```cpp
_reg_client->unregister();                    // 先从注册中心摘掉
sleep(shutdown_grace_ms);                     // 还在正常应答
_repair_stop = true; _repair.join();
_rpc_server->Stop(0); _rpc_server->Join();
```

顺序的理由:调用方是**通过 watch etcd** 知道你走了的,这有传播延迟。先关端口 = 这段窗口里路由过来的请求全被拒;先摘再等 = watcher 看到实例离开时它**还在正常应答**。等租约自然过期则要付整个 TTL。

⚠️ 而这一切**在真实部署里一次都不会执行**,除非加上那行:

```cpp
google::SetCommandLineOptionWithMode("graceful_quit_on_sigterm", "true",
                                     google::SET_FLAG_IF_DEFAULT);
```

brpc 的 `--graceful_quit_on_sigterm` **默认 false**,它只接管 SIGINT;而 `docker stop` / `kubectl delete` / `systemctl stop` 发的全是 SIGTERM,走系统默认动作 = 进程当场终止。这条坑是在 message 服务的集成测试里被逼出来的(见 `WORKFLOW.md` 已知的坑),这里直接继承。

### 4.4 Redis 的默认值会吃掉整个服务

redis-plus-plus 的 `connect_timeout` 和 `socket_timeout` **默认都是 0 = 永远等**。原版就用的默认值。

⚠️ 一台**消失了而不是拒绝了**的机器(半开连接)会**永久占住一个 RPC worker**。brpc 实测跑 **9 个 worker**(`8 + BTHREAD_EPOLL_THREAD_NUM`,且 `num_threads` 只能往上抬),所以 **9 个这样的调用就让整个服务停摆,而每个健康检查还全绿**。

我设 300ms,并且连接池 `pool_size` 默认 12 —— **至少一个 worker 一个连接**,池比 worker 小会把 Redis 访问变成排队。

### 4.5 ⚠️ include 顺序:hiredis 的宏 vs brpc 的 enum

hiredis 把 `REDIS_REPLY_STRING` 一族定义成**预处理宏**(`hiredis/read.h:50`),brpc 为它自己的 Redis 协议支持声明了**同名 enum**(`brpc/redis_reply.h:32`)。谁第二个被 include 谁输:hiredis 在前,brpc 的 `REDIS_REPLY_STRING = 1` 被改写成 `1 = 1`,编译器在一个你根本没主动引用的头文件里报 `expected identifier before numeric constant`。

⇒ **brpc 的头必须在前。** `common/redis.hpp` 自己**不** include brpc(Redis 客户端不该依赖 RPC 框架),而是把这条规矩写在文件顶部的注释里。

### 4.6 短信:两个决定

**(a) 不用厂商 C++ SDK —— 不是偏好,是装不上。**

`libalibabacloud-sdk-core.so` 声明 `DT_NEEDED libjsoncpp.so.19`(1.8.4),却引用了只有 `libjsoncpp.so.25`(1.9.5)才导出的 `Json::Value::operator=(Json::Value&&)` —— 它编译时和链接时用的不是同一个 jsoncpp。而 `libelasticlient.so` 需要 1.8.4,所以两个一起链进这个服务**直接失败**;强上 1.9.5 则是把**两份 ABI 不兼容的 `Json::Value` 定义**装进一个进程。SDK 贡献的是「请求签名 + 一次 HTTP」,而 libcurl 和 OpenSSL 已经在链接里了,自己写约六十行,少一个依赖。

**(b) 熔断器只对 `Unavailable` 计数。**

`SmsResult` 是**三态**(`Ok` / `Rejected` / `Unavailable`),不是 bool。「码输错了」是 `Rejected`,**不是**故障 —— 拿它计数会让熔断器在完全健康的流量上跳闸(用户输错验证码是最正常的事)。这一条和 `common/breaker.hpp` 在 message 服务里的规矩一致:**只对传输层失败计数,业务错误不计**。

熔断器在这儿的价值很具体:提供商是**同步的第三方调用,跑在 RPC worker 线程上**。它一旦不应答,熔断器让服务停止把 worker 和超时花在它身上,于是**根本不需要短信的登录和注册照常工作**。

### 4.7 `curl_global_init` 必须在 `main` 里显式调

libcurl 7.81 的 `curl_global_init` **不是线程安全的**(7.84 起才是)。ES 客户端和短信客户端都从 brpc 的多个 worker 线程走 curl 出网,依赖 `curl_easy_init` 的隐式初始化会让**第一批并发请求踩初始化竞态**。

---

## 五、一次请求的完整调用链

### 5.1 注册(密码):8 步,每步失败的处置都不一样

```
① 校验 username / password / nickname        → 失败:业务错误,不碰任何存储
② byUsername() 查重                          → Unavailable:「服务暂时不可用」(★ 不是「用户名被占用」)
③ hashPassword()  PBKDF2 12 万轮 + 随机盐    → 失败(CSPRNG 挂):「服务暂时不可用」,绝不降级
④ uuid() 生成 user_id
⑤ INSERT                                     → Duplicate:「用户名已被占用」← 和 ② 同一句话
⑥ indexUser() 写 ES                          → 失败:★ 请求照常成功,记 backlog
⑦ 返回 success + user_id
```

★ **第 ⑤ 步才是保证,第 ② 步只是优化。** 两个并发注册同一个用户名会**都通过 ② 的查重**,最后由唯一索引裁决。把那个 duplicate 映射回和 ② 一样的那句话,是为了让输的那一方看到「用户名已被占用」而不是「数据库错误」—— 后者会让客户端一直重试一个永远不会成功的请求。

**守着它的测试**:`ConcurrentRegistrationOfOneUsernameProducesExactlyOneAccount`。

★ **第 ⑥ 步是这个服务最重要的失败语义。** 原版在这里返回失败,后果非常具体:

```
MySQL 行已提交 + ES 失败 → 告诉用户「注册失败」
用户重试 → 「用户名被占用」(被自己占的)
⇒ 这个账号永远注册不了、永远登不进去、永远搜不到,而且没有任何地方记录它的存在
```

### 5.2 登录:顺带做一件只有此刻能做的事

```
① 校验 username 形状(★ 不校验密码策略 —— 收紧规则不能把老账号锁在外面)
② byUsername()
   ├ Unavailable → 「服务暂时不可用」  ★ 和下面两条严格区分
   ├ NotFound    → 「用户名或密码错误」
   └ Found
③ hasPassword() == false → 「用户名或密码错误」(手机注册的账号没有密码可匹配)
④ verifyPassword() 常数时间比较 → 失败:「用户名或密码错误」
⑤ upgradeHashIfStale()   ← ★ 这一步
⑥ startSession():secureToken() + issue()(Lua,原子驱逐旧会话)
⑦ 返回 login_session_id
```

★ **第 ⑤ 步:一次成功的登录是唯一能拿到明文密码的时刻,因此也是唯一能给老账号重新做哈希的机会。** 只把 `kPbkdf2Iterations` 调高**对已有账号毫无影响** —— 它们会永远按创建时的参数验证下去。那个 cost 设置到底「在不在生效」,差别就在有没有这一步。

失败被**故意吞掉**:凭据本身没有任何问题,不该因为一次重新哈希失败而让用户登不进来;下次登录会再试。

★ **第 ②③④ 的三条分支合起来是一条 B 档教训**:「MySQL 挂了」不能和「密码错了」合并。原版两者都返回空指针,所以一次数据库故障表现为**成千上万个用户同时输错密码**;而它那些路径也从不设 controller error,所以 **brpc 自己的指标全程干净**。运维看到的是一墙认证失败,不是数据库告警。

### 5.3 `AuthenticateSession`:全系统最热的路径

```
① validSessionId() 形状检查(48 个小写 hex)—— 在碰 Redis 之前
② Lua:GET sess:<ssid> → 没有就返回 false
                       → 有,且剩余 TTL < TTL/2,才 EXPIRE 续期(会话 + 归属记录)
③ 空 → success=false;非空 → 返回 user_id
```

**两个细节都是为了这条路的热度:**
- 形状先查,让畸形输入**根本不进入键空间**
- 续期只在过半后做,把「每请求一次写」变成「大约每半个 TTL 一次写」

⚠️ **Redis 不可达时返回空 = 拒绝。fail closed。** 反过来(不可达就放行)会把一次 Redis 故障变成**认证绕过**。

### 5.4 资料修改:load → mutate → save,整体重试

见 §三.2。三次都输 = 这行真的在被争抢,所以回的是「正在被并发修改,请重试」而不是「你的输入有问题」—— 这两句话对客户端的意义完全不同。

### 5.5 失败路径一览(★ 面试爱问这张表)

| 出事的地方 | 客户端看到 | 数据状态 | 为什么这样处置 |
|---|---|---|---|
| 输入不合法 | 具体业务错误 | 没碰存储 | |
| MySQL 不可达 | 「服务暂时不可用」 | 没变 | ★ 绝不说成「密码错误」/「查无此人」 |
| MySQL 唯一键冲突 | 「已被占用」 | 没变 | 和事前查重同一句话 |
| 乐观锁冲突 3 次 | 「正在被并发修改」 | 没变 | 不是输入问题 |
| Redis 不可达(会话) | 「会话无效或已过期」 | 没变 | **fail closed** |
| Redis 不可达(限流) | 「请求过于频繁」 | 没变 | fail closed —— 否则任何能扰动 Redis 的人都能让这个服务无限花钱 |
| ES 写失败 | **success=true** | MySQL 已提交,进 backlog | 改动**确实发生了**,谎报失败才是错的 |
| ES 查询失败 | 「搜索暂时不可用」 | — | 搜索是唯一真正降级的功能 |
| 提供商不可达 | 「验证暂时不可用」 | 没变 | ★ 和「验证码错误」分开 |
| CSPRNG 失败 | 「服务暂时不可用」 | 没变 | **绝不降级到弱随机源** |

---

# ── 深挖专栏 ──

## B1:★★ 「身份从哪来」—— 一个字段决定的信任边界

### 痛点:先看这个字段能干什么

原版契约里 `SetUserPhoneNumberReq.user_id` 加上「实现直接读它」,允许这样一条操作:

```
攻击者能连到 10005 端口(内网、或任何一次 SSRF、或一个被拿下的 pod)
  ↓
SetUserPhoneNumber(user_id="受害者", phone="攻击者的号", verify_code=攻击者自己拿的码)
  ↓
受害者的账号现在绑在攻击者的手机号上
  ↓
PhoneLogin(攻击者的号) → 拿到受害者的会话
```

**注意每一步都不需要任何凭据。** 而且原版的换绑**不查号码归属**,所以连「这个号已经绑了别人」都不会拦。

### 三种「身份从哪来」的架构

| 方案 | 谁说你是谁 | 前提 | 破了会怎样 |
|---|---|---|---|
| **A. 调用方在请求里填**(原版) | 网关填 `user_id`,业务服务信 | **端口只有网关能连** | 端口一旦可达 = 完全没有认证。而「内网可达」在容器编排里是默认状态 |
| **B. 服务自己解析**(我的) | 请求带 `session_id`,服务问 Redis | 会话存储可达 | 一次 Redis 故障 = 全面拒绝(fail closed),这是**可接受**的坏 |
| **C. 签名令牌**(JWT / mTLS) | 令牌自带签名,谁都能离线验 | 密钥分发与轮转 | 撤销难(令牌在有效期内一直有效),需要额外的黑名单 |

★ **A 不是「B 的简化版」,它是把认证整个搬到了网关,然后要求网络拓扑替它兜底。** 这在单机 demo 里成立,在任何真实部署里不成立 —— 而代码本身没有任何地方记录这个前提。

我选 B。理由不是「B 最安全」,是**B 的失败模式最能接受**:它多一次 Redis 往返(所以 `AuthenticateSession` 是最热的 RPC,所以它不读 MySQL、所以超时压到 300ms),换来的是「端口暴露 ≠ 认证失效」。

C 更适合网关到业务服务这一段(省掉每跳一次 Redis),但**它解决的是性能问题,不是这个安全问题** —— 而现在没有性能问题。⬜ 未实现,写在 §八。

### 那 `GetMultiUserInfo` 为什么可以不带会话?

因为它的调用方是**服务**,不是终端用户:message 服务在拼一页消息时,手上有一堆 sender_id,它需要的是资料,而**这些 id 是它从自己的库里读出来的,不是客户端给的**。

⚠️ **但这是一个真实的豁免,代价必须说清:** 任何能连到 10005 的东西,都能用它批量读取任意 user 的公开资料(含手机号 —— `UserInfo.phone` 在里面)。我做了两件事限制它,但**没有消除它**:

1. `kMaxUserBatch = 100` —— 一次请求不能拉走全库
2. `phone` 只出现在 `GetUserInfo`(读自己)和这个内部接口里,**搜索结果里永远不返回**

▎**面试话术**:「内部接口和面向用户的接口,我给的信任级别不一样。面向用户的一律 session 解析,内部批量接口收 id —— 因为它的调用方是另一个服务,起点是它自己库里的数据。但我不会说这是安全的:它等于把『只有服务能连这个端口』当成前提。真做下去应该是服务间 mTLS 或者带 scope 的签名令牌,这个我分析到了,没有实现。」

### 怎么把这个设计变成可执行的断言

设计只写在注释里等于没写。守着 B1 的测试:

- `handover_check` —— 跨进程证明 message 侧通过契约就能拿到真资料
- `UserE2E.AuthenticateSessionIsTheOnlyWayToNameAUser`
- `UserE2E.ForgedSessionsAreRefusedAsBusinessErrorsNotTransportErrors`(★ 同时守着「用业务错误码而不是 SetFailed」)
- `UserE2E.EvictedSessionsStopWorkingImmediatelyAcrossConnections`
- `UserTest.ForgedAndMalformedSessionsAreRefused`
- ★ **契约本身就是一条断言**:proto 里没有 `user_id` 字段,`user_service.hpp` 里也就没有 `request->user_id()` 可写。

---

## B2:★ 密码存储的五个决定(从零)

原版:`VARCHAR(64)` 存明文,登录 `password != user->password()`,而且**密码进日志**(`LOG_ERROR("密码字符不合法：{}", password)`、`LOG_ERROR("用户名或密码错误 - {}-{}", nickname, password)`)。

一句话:**一次数据库备份泄露 = 全部凭据泄露;而日志文件里躺着每一次输错的尝试**(而人输错的往往是自己在别处的正确密码)。

从零重建这五个决定:

| 决定 | 我的做法 | 不这么做会怎样 |
|---|---|---|
| **① 不可逆** | PBKDF2-HMAC-SHA256 | 明文/可逆加密:泄露即凭据 |
| **② 慢** | 12 万轮迭代 | 用 SHA-256 裸哈希:GPU 每秒几十亿次,弱密码几分钟出 |
| **③ 加盐** | 每个账号 16 字节随机盐 | 无盐:一张彩虹表打穿全库,而且**相同密码的行长得一样**,库里直接能看出谁和谁密码相同 |
| **④ 常数时间比较** | `CRYPTO_memcmp` | `==` / `!=` 会泄露公共前缀长度,配合重试足以逐字节恢复 |
| **⑤ 参数可演进** | 自描述格式 `pbkdf2-sha256$迭代$盐$摘要` + 登录时按需重做哈希 | 参数写死:想提高 cost 就得**全库 flag day**,或者只保护新账号 —— 后者是「以为在生效的安全措施」 |

★ 为什么是 PBKDF2 而不是 Argon2id:Argon2 抗 GPU 更好,自由选的话选它。但 OpenSSL **已经链在每个目标里**,而「12 万轮 + 随机盐」不是这个系统的短板 —— 短板是别的地方。这是一个**知情的取舍**,写在 `common/password.hpp` 的文件头。

⚠️ 还有一个容易漏的:`verifyPassword()` 对 `iterations` 做了上界检查(`> 10 * kPbkdf2Iterations` 直接拒)。因为 encoded 串理论上可能来自**被篡改的数据库行**,`iterations=0` 会让验证变成一次廉价操作,一个巨大的值则是对这个进程的拒绝服务。

### A2 档:三个各自合理的决定,叠出一次无凭据接管

这一条值钱在**没有任何一处单独看是错的**:

```cpp
// ① server/odb/user.hxx —— NULL 的访问器返回默认值
std::string password() { if (!_password) return std::string(); return *_password; }

// ② server/user/source/user_server.hpp —— 手机注册不设密码 ⇒ 列是 NULL
user = std::make_shared<User>(uid, phone);        // 没有 password 参数
//    并且: User(uid, phone) : _user_id(uid), _nickname(uid), _phone(phone) {}
//                                            ^^^^^^^^^^^^^^ 昵称 = user_id

// ③ 登录:直接比较,而且登录路径根本没调 password_check
if (!user || password != user->password()) { ... 失败 ... }
```

**把三条接起来:**

```
攻击者需要的只有一个 user_id —— 而它到处都是(搜索结果、好友列表、任何一条消息的 sender_id)
手机注册的账号: nickname == user_id,而 select_by_nickname(user_id) 找得到这一行
UserLogin(nickname = 那个 user_id, password = "")
  → password("") != user->password()("")  →  "" != ""  →  false
  → 密码检查通过 → 发会话
```

**⇒ 任何「用手机号注册」的账号,只要知道它的 user_id,就能被空密码接管。** 而 user_id 不是秘密。

**我的三处修法(每一处都独立地让这条链断掉):**

| 位置 | 修法 |
|---|---|
| `myim/odb/user.hxx` | `hasPassword()` 暴露**存在性**,不是默认值。「NULL」和「空串」不再长得一样 |
| `myim/common/password.hpp` | `verifyPassword()` 对空/畸形 `encoded` **一律 false** —— 没有存哈希的行,就没有任何密码能匹配它 |
| `user_service.hpp` 的 `UserLogin` | 显式 `if (!found.user->hasPassword()) return fail(...)` |

**守着它的测试**:`Password.AnEmptyStoredHashMatchesNothing`、`Password.MalformedStoredValuesAreRejectedNotTrusted`、★ `UserTest.AnEmptyPasswordCannotLogIntoAPhoneRegisteredAccount`(端到端造一个手机注册账号,再拿空密码去登)。

▎**面试话术**:「我在参考实现里找到一条无凭据接管:手机号注册的账号密码列是 NULL,而它的 ODB 访问器对 NULL 返回空字符串,登录又是直接 `submitted != stored` 比较 —— 于是空密码变成 `"" != ""`,判定通过。而登录名就是昵称,手机注册时昵称被设成了 user_id,user_id 在任何一条消息里都能看到。我修了三处,每一处单独都能断掉这条链:访问器暴露存在性而不是默认值、验证函数对空哈希一律返回 false、登录显式检查有没有密码。**教训是这三个决定单独看都不算错** —— 空串兜底、手机注册不设密码、用 `!=` 比较,分开看都很正常。」

---

## 六、面试高频题(按轮次分层)

### 第 1 层 · 简历筛(关键词扫得懂)
- PBKDF2 / 盐 / 常数时间比较 / CSPRNG、会话、Redis Lua 原子性、乐观锁、Elasticsearch 倒排索引与 mapping、熔断、优雅关停

### 第 2 层 · HR 初筛(30 秒 pitch)
> 「我写了一个 IM 后端的用户服务,它是整个系统里唯一持有身份的地方:14 个 RPC、三个存储 —— MySQL 存账号、Redis 存会话、Elasticsearch 存可搜索的派生副本。设计上最重要的一条是**请求里不接受调用方给的用户 id**,一律用会话自己解析;我在参考实现里查出并修掉了包括无凭据账号接管在内的多处安全缺陷。82 项测试。」

### 第 3 层 · Hiring Manager
| 问 | 用哪条素材答 |
|---|---|
| 画一下这个服务在系统里的位置 | 零节的拓扑图 —— 强调「几乎不依赖别人,却是所有人的依赖」 |
| 三个存储为什么各存一份 | §三 的一致性等级表:真相 / 短命 / 派生,失败处置各不相同 |
| 最难的 bug | **A3**(索引配置其实是文档,修对了搜索反而坏)或 **A2**(空密码接管) |
| 你怎么测的 | 三层(36 无网络 / 37 直连真存储 / 9 走服务发现)+ ★ 有一个测试**回读自己的日志文件**断言明文密码从未被写进去 + 跨服务 `handover_check` |
| 重做会改什么 | §八:登录限速(**没做**)、服务间认证(**没做**)、多设备会话 |
| 这个服务挂了会怎样 | 全系统所有已认证请求都不可用 ⇒ 所以门禁分三档、所以关停要有序、所以 ES 故障不许拖垮它 |

### 第 4 层 · 懂后端的深挖
| 问 | 答的骨架 |
|---|---|
| 会话存哪、怎么失效、多实例怎么共享 | Redis(不是进程内);TTL + 滑动续期(过半才写);多实例天然共享;⚠️ 单节点,Cluster 需要 hash tag(代码注释里写了) |
| 两个人同时注册同一个用户名 | 事前查重只是优化,**唯一索引才是保证**;duplicate 映射回同一句用户可见的话;有并发测试 |
| 一个人同时在两台设备改资料 | ODB `update()` 写全列 ⇒ 丢更新;乐观锁版本列 + **重新加载后整体重试** |
| Redis 挂了,认证怎么办 | **fail closed**,全面拒绝。理由:fail open 是认证绕过。所以 Redis 进「拒绝启动」档 |
| Elasticsearch 挂了 | 写:请求照常成功 + 记 backlog + 30s 修复回路(因为 ES 是派生的);读:唯一真正降级的功能;⚠️ 启动时建不出索引也照常启动,但**暂停索引写入** —— 因为自动建出来的 mapping 事后改不了 |
| 密码策略为什么不要求大小写数字混合 | 组合规则把人推向 `Passw0rd!`,还会挡掉真正强的口令;现行 NIST 指引是去掉组合要求、查长度。顺带:原版那个字符白名单用了严格不等号,`a z A Z 0 9` 六个字符全被判非法 |
| 提高哈希 cost 怎么落地到老账号 | 自描述格式 + **登录时按需重做哈希**;没有这一步,cost 只保护新账号 |
| 第三方短信挂了会拖垮你吗 | 熔断器,**只对 Unavailable 计数**(输错码不算故障);它同步跑在 RPC worker 上,所以熔断保住的是 worker |
| 验证码为什么不自己生成 | 自己生成就要自己绑定手机号,而原版那个 `code_id -> code` 的键**里没有手机号** ⇒ 拿自己的码登别人。交给提供商 = 没有可以对不上的东西 |
| 手机号这种 PII 怎么处理 | 索引里可精确匹配(知道号码能找到人)、**搜索结果永不回显**;⬜ 静态加密和字段级审计没做 |

---

## 七、本次 Session 我问过的问题(复盘)

⚠️ **诚实标注:** 这篇是 2026-08-31 回补的,实现当天(同日)的问答**没有逐条记录**。下面列的是**代码里留下痕迹的、当时真正需要判断的问题** —— 每一条都能在文件注释里找到对应的决定记录,不是事后编的。

| 当时的问题 | 结论落在哪 |
|---|---|
| 登录名到底该用 `nickname` 还是单独一个 `username`? | 拆开。`odb/user.hxx` 文件头 |
| 「已经在别处登录」是拒绝新登录,还是驱逐旧会话? | 驱逐。`user_session.hpp` 文件头 |
| 会话 id 能不能用现成的 `uuid()`? | 不能。`common/token.hpp` 整个文件都在回答这个 |
| 验证码自己生成还是让提供商管? | 提供商。`common/sms.hpp` 文件头 |
| ES 写失败到底该不该失败请求? | 不该。`odb/user_index_backlog.hxx` 文件头 |
| 三个存储的启动门禁要不要一样? | 分三档。`user_server.hpp` 的 `UserServerBuilder` 头部 |
| 资料修改要不要乐观锁? | ★ 第一版**没做**,并发测试逼出来的。`odb/user.hxx` 的 `optimistic` 注释 |
| 厂商 SDK 为什么链不上? | jsoncpp ABI 冲突。`common/sms.hpp` 文件头 |

★ **这一条本身就是个教训**:WORKFLOW 流程 A Step 4(生成笔记前先出题口答)在 user 服务上**跳过了** —— 先实现、笔记回补,于是这一节没有素材。§九 的自测清单是补偿,但不等价。

---

## 八、未实现 / 改进方向(★ 与已实现严格分开)

> ⚠️ 这一节里的东西**一行代码都没写**。面试只能说「我分析出了这个问题,我的修法是……」,**不能说「我修掉了」**。

### 8.1 ⬜ 登录尝试没有任何限速(★ 这是最该补的一条)

`GetPhoneVerifyCode` 有 `SmsRateLimiter`(每号每窗口 5 次),**但 `UserLogin` 完全没有限速**。PBKDF2 的 12 万轮拖慢了单次尝试,这是**副作用不是防御**,而且它同时也是一条**对自己的放大**:每一次错误尝试都要花掉一个 worker 12 万轮的算力 ⇒ 密码爆破顺手就是一次 CPU 拒绝服务。

修法(没做):按 `username` + 按来源 IP 两个维度的滑动窗口计数器(Redis,和 `smsreq:` 同一套 Lua 模式),超阈值后指数退避;⚠️ 只按 username 会被「一个密码撞一万个用户名」的撞库绕过,所以两个维度都要。

### 8.2 ⬜ 服务间没有认证

见 B1 末尾:`GetMultiUserInfo` 等于把「只有服务能连这个端口」当前提。修法方向:服务间 mTLS,或带 scope 的签名令牌。

### 8.3 ⬜ 单会话:多设备无法共存

`issue()` 驱逐旧会话是**比原版更好的坏** —— 它修掉了永久锁死,但代价是手机和电脑不能同时在线。真实产品要的是「每设备一个会话 + 一个『登出所有设备』的操作」,即 `uses:<uid>` 从「一个 ssid」变成「一个集合」,并给每个会话记设备信息。

### 8.4 ⬜ 没有找回密码 / 注销账号

找回密码需要「已验证手机号 → 一次性重置令牌」;注销要面对一个跨服务问题:**别的服务都拿 `user_id` 当外键**。硬删会让历史消息的发送者查不出来(而我的 `GetMultiUserInfo` 已经为此支持部分成功),所以正确做法是**软删 + 保留 id**。

### 8.5 ⬜ 可观测性

没有指标、没有登录审计日志。`request_id` 串起了日志,但没有「登录成功/失败率」「会话解析 p99」这类东西 —— 而这个服务是所有人的依赖,它的延迟直接是全系统的延迟底噪。

### 8.6 ⬜ 手机号是明文存储

⚠️ 而且它在 ES 里也有一份。修法方向:MySQL 侧字段级加密 + 单独的查找哈希列(要支持按号码登录就必须能查);ES 侧存哈希而不是原文。**代价**:换绑、按号码登录、`UserInfo.phone` 三条路都要重做。

### 8.7 ⬜ Redis 单节点

`issue()` 的 Lua 脚本从读到的 value 拼键 ⇒ **不是 Cluster 安全的**(已写在代码注释里)。上集群要按 user id 打 hash tag,或者把会话反查改成两次调用。

### 8.8 ⬜ ES mapping 变更没有工具

mapping 建完改不了 ⇒ 加一个可搜索字段 = reindex。现在只有「单个用户重建」(backlog 修复),没有「全量重建到新索引 + 别名切换」。

---

## 九、小结自测清单

⚠️ **只从 A 档出题**(WORKFLOW 规定)。答不上来的回 §二.1 / §三.3 / B2。

- [ ] 用面试官的话说清:一个服务「接受调用方给的用户 id」和「自己解析会话」差别在哪?后者贵在哪、贵得值不值?
- [ ] 为什么我的修法是**删掉字段**而不是**加一行校验**?这两者在三个月后新加第 15 个 RPC 时的差别是什么?
- [ ] 完整讲出「空密码接管」那条链的四步,并说出**三个各自合理的决定**分别是什么
- [ ] 为什么说「把 ES 索引配置的 bug 修对,搜索反而会坏」?这暴露了 ES mapping 的哪个性质?
- [ ] 一个「派生」的存储,它的写失败为什么不该让请求失败?这个性质依赖哪一个前提(提示:顺序)?
- [ ] 三个存储的启动门禁为什么不一样?说出 Redis 为什么和 MySQL 同档而不是和 ES 同档
- [ ] 提高密码哈希 cost,怎么让**已有账号**也真的受益?没有这一步的话那个 cost 设置算什么?
- [ ] 我没做登录限速。这件事除了「密码能被爆破」之外,对**服务自己**还有什么后果?

---

> **下一步**(WORKFLOW §六 进度):friend 服务 —— 它是 `chat_session_member` 那张借放的表的真正主人,也是第一个必须在**每个 RPC** 上重新面对 B1 那个选择的服务。
