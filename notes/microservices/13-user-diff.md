# UserServer:我的实现 vs 原版

> **对比对象**:我的 `myim/user`(命名空间 `chat_im`)↔ 老师的 `server/user`(命名空间 `bite_im`)
> **完成日期**:2026-08-31(提交 `ec1d640`) &nbsp;|&nbsp; **测试**:36 单元 + 37 直连集成 + 9 端到端 = **82 项全绿**,另有 1 个跨服务契约交接检查 + 1 个手工短信验证
>
> 这篇只记**差异**。服务本身的设计逻辑(五角度 + B1/B2 深挖)见 [`../13-user.md`](../13-user.md)。
>
> 写之前实读的原版代码:`server/proto/user.proto`、`server/user/source/user_server.hpp`(774 行)、`server/odb/user.hxx`、`server/common/{mysql_user,data_redis,data_es,icsearch}.hpp`、`server/gateway/source/gateway_server.hpp`(会话清理那一段)、`server/user/test/user_client.cc`,以及课件 `material/20.UserServer设计与开发.pdf`。

---

## 零、一句话总结

原版 `UserServiceImpl` 774 行、11 个 RPC;我的实现拆成 6 个文件(policy / table / session / index / service / server)约 1700 行 + 3 个共享层(`password` / `token` / `sms`),14 个 RPC。

**功能骨架一致**(用户名注册登录、手机验证码注册登录、资料读写、批量查、ES 搜索),但我**修掉了 11 处重大缺陷** —— 其中 **5 处是安全缺陷,3 处能造成永久性的数据/账号损坏** —— 并补了原版完全没有的 9 项设施。测试从「8 个 happy-path、依赖一个硬编码的已存在账号、手机号那两个用 `std::cin` 手工输码」重写成「82 项、三层分层、覆盖全部失败路径与并发」。

★ **最值钱的三条**(A 档):

1. **契约里带调用方 `user_id`,而声明了的 `session_id` 一行没读** ⇒ 任何能连到端口的人可改写任意人资料、读任意人手机号。修法不是加校验,是**把字段从 proto 里删掉**。
2. **空密码能登进任意「手机号注册」的账号** —— 三个各自都不算错的决定叠出来的无凭据接管,而所需的 `user_id` 到处都是。
3. **原版的 ES「创建索引」其实是写了一份文档**,真 mapping 一直是 ES 猜的;而它的搜索**依赖这个 bug**(查 `phone.keyword`,那个子字段只存在于动态 mapping 里)⇒ **把配置改对,搜索反而会坏。**

⚠️ **两处必须说清的范围差异:**

1. **我加了 3 个 RPC、去掉了 0 个**:`Logout`、`AuthenticateSession`、`UserSearch`。前两个原版没有(而这正是「永久锁死」和「网关直读我的 Redis」的根因);`UserSearch` 在原版里**长在 friend 服务里**,我把它搬回索引的所有者这边(理由见 §一.8)。
2. **头像接口的形状变了**:原版收 `bytes avatar` 并代为转发文件服务,我只收 `avatar_id`。这是 `base.proto` 早就定下的项目级规矩,不是本服务的临时决定。

---

## 一、★ 我修掉的原版缺陷

### 1. 契约里带调用方的 `user_id`,而 `session_id` 声明了却从不读(安全)

**原版**:

```protobuf
// server/proto/user.proto
message SetUserNicknameReq {
    string request_id = 1;
    optional string user_id = 2;    // 这个字段是网关进行身份鉴权之后填入的字段
    optional string session_id = 3; // 进行客户端身份识别的关键字段
    string nickname = 4;
}
```

```cpp
// server/user/source/user_server.hpp — SetUserNickname / SetUserDescription /
// SetUserAvatar / SetUserPhoneNumber / GetUserInfo 五个处理函数,全都是这一行:
std::string uid = request->user_id();
// grep session_id → 整个文件 0 次
```

**后果**:不是「鉴权不严」,是**鉴权不存在**。任何能连上 10005 的东西都能:

- 改写任意用户的昵称 / 签名 / 头像
- 读取任意用户的手机号(`GetUserInfo` 返回 `phone`)
- ★ **换绑任意用户的手机号到自己的号上,再用手机号登录进去** —— 而换绑路径**不查号码归属**(见 §一.9),这条链完全不需要任何凭据

**我的修法**:字段在契约里**不存在**。

```protobuf
// myim/proto/user.proto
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

★ **为什么删字段而不是加一行校验**:校验是要靠人记住的规则,第 15 个 RPC 是三个月后另一个人照抄前 14 个写的,他会漏掉那一行。字段不存在,就没有能漏掉的东西 —— 想退回旧设计必须先改 proto,那是 review 看得见的一次显式动作。

**唯一的豁免**是 `GetMultiUserInfo`(内部接口,收 id 列表),代价写在 [`../13-user.md`](../13-user.md) 深挖专栏 B1 里,并用 `kMaxUserBatch = 100` 限制了它的最坏情况。

**守着它的测试**:`UserE2E.AuthenticateSessionIsTheOnlyWayToNameAUser`、`UserE2E.ForgedSessionsAreRefusedAsBusinessErrorsNotTransportErrors`、`UserTest.ForgedAndMalformedSessionsAreRefused`、`UserTest.ProfileEditsPersistAndRequireASession`。

---

### 2. ★★ 空密码登进任意「手机号注册」的账号(安全)

这一条值钱在**没有任何一处单独看是错的**。三个决定:

```cpp
// ① server/odb/user.hxx —— NULL 的访问器返回默认值
std::string password() { if (!_password) return std::string(); return *_password; }

// ② server/user/source/user_server.hpp —— 手机注册不设密码,列是 NULL
user = std::make_shared<User>(uid, phone);
//   User(const std::string &uid, const std::string &phone):
//       _user_id(uid), _nickname(uid), _phone(phone){}
//                      ^^^^^^^^^^^^^^ 昵称被设成了 user_id

// ③ 登录:直接比较,而且登录路径压根没调 password_check
if (!user || password != user->password()) { ...失败... }
```

**接起来**:

```
攻击者只需要一个 user_id —— 而它到处都是(任何一条消息的 sender_id、好友列表、搜索结果)
手机注册的账号 nickname == user_id,select_by_nickname(user_id) 找得到
UserLogin(nickname = 那个 user_id, password = "")
  → "" != ""  → false  → 密码检查通过  → 发出会话
```

**⇒ 任意手机注册账号,只要知道 user_id 就能被空密码接管。** 而 user_id 不是秘密。

★ **顺带的第二个后果:密码是明文存的,而且进日志。**

```cpp
LOG_ERROR("密码字符不合法：{}", password);                       // 注册路径
LOG_ERROR("用户名或密码错误 - {}-{}！", nickname, password);      // ★ 登录失败路径
```

后者最糟:**人输错密码时打的往往是自己在别处的正确密码**,于是日志文件成了一份跨站凭据清单。

**我的修法(四处,每一处独立地让这条链断掉)**:

| 位置 | 修法 |
|---|---|
| `myim/odb/user.hxx` | `hasPassword()` 暴露**存在性**;「NULL」和「空串」不再长得一样 |
| `myim/common/password.hpp` | `verifyPassword()` 对空/畸形 encoded **一律 false** —— 没存哈希的行就没有任何密码能匹配 |
| `UserLogin` | 显式 `if (!found.user->hasPassword()) return fail(...)` |
| 存储形式 | PBKDF2-HMAC-SHA256、16 字节随机盐、12 万轮、`CRYPTO_memcmp` 常数时间比较,自描述格式 `pbkdf2-sha256$迭代$盐$摘要` |

外加两条原版没有的:

- **登录成功时按需重做哈希**(`upgradeHashIfStale`)—— 这是让「提高 cost」对**已有账号**真正生效的唯一时机
- **密码在任何路径上都不写日志**,而且这条被测试守着(见 §三)

**守着它的测试**:`Password.AnEmptyStoredHashMatchesNothing`、`Password.MalformedStoredValuesAreRejectedNotTrusted`、`Password.AbsurdIterationCountIsRefusedRatherThanHonoured`、`Password.StoredHashIsNotThePassword`、`Password.SameInputHashesDifferentlyEveryTime`、★ `UserTest.AnEmptyPasswordCannotLogIntoAPhoneRegisteredAccount`、★ `UserTest.LoggingInUpgradesAPasswordStoredAtAnOlderCost`。

---

### 3. 会话 ID 用 `uuid()` —— 一个服务器发出来又邀请全世界去猜的密码(安全)

**原版**:

```cpp
std::string ssid = uuid();          // 会话 ID
_redis_session->append(ssid, user->user_id());
```

而 `server/common/utils.hpp` 的 `uuid()` = `std::mt19937` + 一个进程内自增计数器拼出来的字符串。

**后果**:两半都是致命的。mt19937 **不是 CSPRNG** —— 观察到足够多输出就能恢复内部状态,之后每一个未来的 id 都可预测;而那个计数器意味着**相近时间铸出的 id 只差最后几位**,知道一个就把邻居的搜索空间缩到几乎为零。

**我的修法**:`myim/common/token.hpp`,`secureToken()` = `RAND_bytes` 24 字节(192 bit)→ 48 个小写 hex。

★ **而 `user_id` 我仍然用 `uuid()`** —— 这不是漏改,是这条差异的重点:`uuid()` 对「命名一条消息 / 一个文件 / 一个请求」是**完全正确**的工具,唯一要求是不撞。**id 和凭据是两种东西**,`token.hpp` 的文件头专门写了这一段,防止后来的人把两者混起来。

⚠️ 配套:`RAND_bytes` 失败时 `secureToken()` 返回空串,调用方**必须拒绝发会话**,绝不降级到弱随机源 —— `startSession()` 里就是这么写的。

**守着它的测试**:`Token.ShapeIsHexAndFixedLength`、★ `Token.TokensDoNotShareAPredictablePrefix`(这一条正是在证明「没有计数器结构」)、`Token.TenThousandTokensAreAllDistinct`。

---

### 4. 验证码不绑手机号 —— 拿自己的码登别人的号(安全)

**原版**:

```cpp
// GetPhoneVerifyCode
std::string code_id = uuid();
std::string code = vcode();               // 4 位随机码
_dms_client->send(phone, code);
_redis_codes->append(code_id, code);      // ⚠️ 键里没有 phone
response->set_verify_code_id(code_id);    // code_id 直接给客户端

// PhoneLogin / PhoneRegister / SetUserPhoneNumber
auto vcode = _redis_codes->code(code_id);
if (vcode != code) { ...失败... }         // 只问「码对不对」,从不问「发给谁的」
```

**后果**:用自己的手机号拿一对 `(code_id, code)`,然后拿它去 `PhoneLogin(phone=受害者的号)` —— 校验通过。手机号登录**完全失效**。

⚠️ 三个附带问题:

- `PhoneRegister` 校验完**不删码**(只有 `PhoneLogin` 删),所以一个码能反复用
- Redis 里的码 TTL 是 **300 秒**,而课件写的是 60 秒 —— 文档和实现不一致
- 码是 **4 位**,300 秒窗口内爆破一万种可能,没有任何尝试次数限制

**我的修法**:契约里**没有 `verify_code_id`**。用阿里云**号码验证**产品(dypnsapi 的 `SendSmsVerifyCode` / `CheckSmsVerifyCode`):码由提供商生成、**绑定号码**、设过期、校验。这个服务从来看不到也不保存任何码。

★ 这不是「避免了一个 bug」,是**消除了一整类 bug**:没有 `code_id`,就没有可以对不上的东西 —— 手机号本身就是键。

**守着它的测试**:`Sms.ACodeIsOnlyValidForThePhoneItWasSentTo`、`Sms.ACodeIsConsumedByASuccessfulCheck`、★ `UserTest.ACodeIssuedForOnePhoneDoesNotWorkForAnother`。

---

### 5. 「已登录」标记永不过期,只由**另一个服务**的 WS 关闭回调清除 ⇒ 永久锁死

**原版**:

```cpp
// 登录时
bool ret = _redis_status->exists(user->user_id());
if (ret == true) return err_response(rid, "用户已在其他地方登录!");
_redis_status->append(user->user_id());     // SET uid ""  —— 没有 TTL

// server/common/data_redis.hpp
void append(const std::string &uid) { _redis_client->set(uid, ""); }   // 无过期
void append(const std::string &ssid, const std::string &uid) { _redis_client->set(ssid, uid); }  // 会话也无过期
```

清除它的**唯一**地方在**网关**里:

```cpp
// server/gateway/source/gateway_server.hpp:128 onClose()
bool ret = _connections->client(conn, uid, ssid);
if (ret == false) { LOG_WARN(...); return; }      // ← 连接没登记过就直接返回
_redis_session->remove(ssid);
_redis_status->remove(uid);
```

**后果 —— 任何一条不经过这个回调的路径都会永久锁死账号:**

| 场景 | 结果 |
|---|---|
| 客户端拿到会话后没建 WS 连接就退出 | 标记留着,**这个用户再也登不上任何设备** |
| 建了连接但没发第一条鉴权消息(`_connections` 里没登记)| `client()` 返回 false,**直接 return,什么都不清** |
| 网关进程崩溃 / 滚动更新 | 所有在线用户的标记全部留下 |
| **原版没有 Logout 接口** | 用户自己也没有任何办法解锁 |

⇒ 唯一的修复手段是**人工去 Redis 里 DEL**。而这个「跨服务清理状态」的耦合本身就是设计问题:一个服务的数据正确性依赖另一个服务的回调一定被执行。

**我的修法**:**不用「是否在线」这个标记,新登录直接驱逐旧会话。**

```lua
-- myim/user/source/user_session.hpp  SessionStore::issue()
local prev = redis.call('GET', KEYS[1])            -- uses:<uid>
if prev then redis.call('DEL', 'sess:' .. prev) end
redis.call('SET', KEYS[1], ARGV[1], 'EX', ARGV[2])
redis.call('SET', 'sess:' .. ARGV[1], ARGV[3], 'EX', ARGV[2])
```

★ **这是「让故障不可能」而不是「让故障更短」**:登录永远成功,旧设备被登出。而且这也是单会话聊天应用的用户预期。

配套三件:**所有键都有 TTL**、加了 `Logout`(幂等)、加了 `AuthenticateSession` 让网关不必碰这些键。

**守着它的测试**:★ `UserTest.ANewLoginEvictsTheOldSessionAndAlwaysSucceeds`、`UserTest.LogoutInvalidatesTheSessionAndIsIdempotent`、`UserTest.LoggingOutOneSessionDoesNotDisturbTheCurrentOne`、`UserTest.ConcurrentLoginsLeaveExactlyOneLiveSession`、`UserE2E.EvictedSessionsStopWorkingImmediatelyAcrossConnections`。

---

### 6. 批量查询把调用方给的 id 拼进 SQL 字符串(安全)+ 数量不等就整批失败

**原版**:

```cpp
// server/common/mysql_user.hpp  select_multi_users()
std::stringstream ss;
ss << "user_id in (";
for (const auto &id : id_list) {
    ss << "'" << id << "',";          // ★ 调用方给的字符串直接进 SQL
}
std::string condition = ss.str();
condition.pop_back();
condition += ")";
result r(_db->query<User>(condition));
```

```cpp
// server/user/source/user_server.hpp  GetMultiUserInfo()
auto users = _mysql_user->select_multi_users(uid_lists);
if (users.size() != request->users_id_size()) {
    return err_response(rid, "从数据库查找的用户信息数量不一致!");   // 整批失败
}
```

**两个后果:**

1. **SQL 注入,注入点是全系统账号表**,而这个接口任何能开端口的人都能调
2. **一个注销/不存在的账号让整个会话读不出来**;⚠️ 同一个 id 传两次也会触发 —— SQL `IN` 会去重,`users.size()` 永远小于请求数

★ 还有第三个更隐蔽的:`select_multi_users` 在迭代中途抛异常时,**已经 push 进 `res` 的部分结果照样返回** —— 一个被截断的答案和一个完整的答案长得一模一样。

**我的修法**:

```cpp
// myim/user/source/user_table.hpp
auto r = _db->query<User>(
    odb::query<User>::user_id.in_range(uids.begin(), uids.end()));   // 绑定参数
std::vector<std::shared_ptr<User>> found;
for (auto it = r.begin(); it != r.end(); ++it) found.push_back(...);
t.commit();
*out = std::move(found);     // ★ 事务提交之后才发布,半途抛异常交不出截断的列表
```

加上三件:**部分成功写进契约**(没解析出的 id 从 map 里缺席)、`kMaxUserBatch = 100` 上界、畸形 id **丢弃而不是让整批失败**(它匹配不到任何东西)。

⚠️ **契约注释里还写了调用方侧的坑**:必须用 `find()` 而不是 `operator[]` —— 后者会给缺失的键默认构造一个空白资料,然后带着 `success=true` 发出一条没有发送者的消息。

**守着它的测试**:★ `UserTest.BatchLookupIsNotInjectable`、`BatchLookupReturnsWhatResolvedAndOmitsTheRest`、`BatchLookupToleratesDuplicatesAndEmptyInput`、`BatchLookupIsBounded`、`UserE2E.BatchProfileLookupHonoursTheFrozenContract`。

---

### 7. 「查询失败」和「查无此人」不可区分 ⇒ MySQL 挂了 = 全体密码错误

**原版**:四个查询函数全是同一个形状 ——

```cpp
std::shared_ptr<User> select_by_nickname(const std::string &nickname) {
    std::shared_ptr<User> res;
    try { ... res.reset(_db->query_one<User>(...)); ... }
    catch (std::exception &e) { LOG_ERROR("通过昵称查询用户失败 {}:{}！", ...); }
    return res;      // ⚠️ 异常路径和「没查到」都返回空指针
}
```

```cpp
if (!user || password != user->password())
    return err_response(rid, "用户名或密码错误!");
```

**后果**:一次数据库故障表现为**成千上万个用户同时输错密码**;资料读则统一回「未找到用户信息」。而这些路径**都不设 controller error**,所以 **brpc 自己的指标全程干净** —— 运维看到的是一墙认证失败,不是数据库告警。

**我的修法**:三态,而且默认值是**最保守**的那个。

```cpp
// myim/user/source/user_table.hpp
enum class Lookup { Found, NotFound, Unavailable };
struct UserLookup {
    Lookup status = Lookup::Unavailable;   // fail-closed 默认:忘了设 = 不可用
    std::shared_ptr<User> user;
};
```

```cpp
// UserLogin —— 三条分支,三种处置
if (found.unavailable()) return fail("service temporarily unavailable");
if (!found.found())      return fail("username or password is incorrect");
```

★ 「没这个用户」和「密码错了」**仍然合并成同一句话**(不能用它来枚举哪些用户名存在),但「数据库不可用」必须分出来 —— **该合并的合并,该分开的分开,不是一刀切。**

> 这条和 transmit / message 里的 `MemberLookup` 是同一条教训的第三次出现(见 [`16-transmit-diff.md`](16-transmit-diff.md) §一.3)。区别是这次它长在**认证**路径上,后果更尖锐。

**守着它的测试**:`UserTest.UnknownUserAndWrongPasswordAreIndistinguishable`(守合并的那一半)。

---

### 8. ★★ ES「创建索引」写的是一份文档 —— 而搜索**依赖**这个 bug

**原版**:

```cpp
// server/common/icsearch.hpp  ESIndex::create()
bool create(const std::string &index_id = "default_index_id") {
    mappings["dynamic"] = true;
    mappings["properties"] = _properties;
    _index["mappings"] = mappings;
    ...
    auto rsp = _client->index(_name, _type, index_id, body);   // ← 写 DOCUMENT
}
```

elasticlient 的 `index()` 发的是 `PUT /user/_doc/default_index_id`。那份写得很正经的 `settings` + `mappings`,**被当成一个文档的 body 存进了索引**,`_id` 叫 `default_index_id`。**真正的 mapping 从头到尾是 ES 自己猜的。**

**为什么它看起来能用** —— ES 对字符串的猜测是 `text` 外加一个 `.keyword` 子字段,而原版的查询正好用的是那个子字段:

```cpp
// server/common/data_es.hpp  ESUser::search()
.append_should_match("phone.keyword", key)
.append_should_match("user_id.keyword", key)
```

★★ **所以把这个 bug 修对,搜索会坏**:mapping 一旦按声明生效,`phone` 就是纯 `keyword`,`phone.keyword` 这个子字段**不存在**,那两个 should 子句全部失效。一个从未生效的配置,和一份依赖它未生效的查询,互相扶着站了很久。

⚠️ 而且 ES 的 **mapping 建完不能改**,所以这类问题只能靠**启动时校验**发现,不可能靠事后修配置。

**附带两个字段级错误:**

- `append(key, type, analyzer, bool enabled)` 生成的是 `"enabled": false`。**ES 7.17 只在 object 字段和 `_source` 上接受 `enabled`**,写在 keyword 上会**整份 mapping 拒绝**:`unknown parameter [enabled] on mapper [...] of type [keyword]`。要「存但不可搜」得写 `"index": false`。
- 课件里的 mapping 用的是 `"index": "not_analyzed"` —— 那是 ES 2.x 的写法,5.0 就删了。

**我的修法**:`myim/user/source/user_index.hpp`,mapping **只有一份定义**(`ensureUserIndex()`),三个使用者共用 —— 服务端启动建、索引失败后修复回路重建、测试自己建。三份拷贝迟早会在「正好让查询行为不同」的那个字段上分叉。

```cpp
return ESIndex(es, index)
    .append("user_id",  "keyword", "standard", true)
    .append("nickname", "text",    "ik_max_word", true)
    .append("phone",    "keyword", "standard", true)
    .append("description", "text", "ik_max_word", true)
    .append("avatar_id", "keyword", "standard", false)   // index:false
    // ★ username 整个字段不进索引:它是凭据
    .create();
```

**守着它的测试**:`UserTest.SearchFindsByNicknameAndExcludesTheCaller`、★ `UserTest.SearchNeverReturnsPhoneNumbers`、`UserTest.SearchHonoursTheRequestedSize`、`UserTest.SearchIsRefusedRatherThanWrongWhileTheIndexIsUnavailable`。

---

### 9. 换绑手机号:不校验格式、不查归属、不算「证明控制权」

**原版**:

```cpp
// SetUserPhoneNumber
std::string new_phone = request->phone_number();
auto vcode = _redis_codes->code(code_id);
if (vcode != code) { ...失败... }        // ⚠️ 只校验了码(而码和号码无关,见 §一.4)
// 没有 phone_check(new_phone)
// 没有 select_by_phone(new_phone) 查这个号是不是别人的
user->phone(new_phone);
```

**三个后果**:任意字符串进 `varchar(64)` 列;号码已属他人时撞唯一索引,报出来的是一句面向列的 duplicate key;而配合 §一.1 的 `user_id`,这就是那条**不需要任何凭据的账号接管链**的最后一环。

**我的修法**:三道检查,顺序也有讲究 ——

```cpp
if (!validPhone(request->phone())) return fail("invalid phone number");
const SmsResult vr = _sms->verify(request->phone(), request->verify_code());  // 证明控制权
if (vr != SmsResult::Ok) return fail(smsErrorFor(vr));
const UserLookup owner = _users->byPhone(request->phone());
if (owner.unavailable()) return fail("service temporarily unavailable");
if (owner.found() && owner.user->user_id() != uid)
    return fail("phone number is already bound to another account");
```

★ 顺带一个同类的顺序问题在 `PhoneRegister` 里:**先验码,再查这个号有没有注册过**。反过来的话,这个接口就成了「查询任意手机号有没有账号」的工具。

**守着它的测试**:★ `UserTest.RebindingAPhoneRequiresACodeAndRespectsOwnership`。

---

### 10. ES 写失败让请求失败 ⇒ 账号永久无法注册、永久搜不到

**原版**(注册第 6 步):

```cpp
ret = _es_user->appendData(uid, "", nickname, "", "");
if (ret == false) {
    return err_response(rid, "ES搜索引擎新增数据失败！");     // ⚠️ MySQL 行已经提交了
}
```

**后果链**:

```
MySQL 插入成功(行在了)→ ES 失败 → 告诉用户「注册失败」
用户重试 → 「用户名被占用」(被自己占的)
⇒ 这个账号永远注册不了、永远登不进去、永远搜不到,而且没有任何地方记录它的存在
```

同样的形状在四个资料修改接口上重复:改动**已经落库**,却回失败 —— 客户端会以为没改成功。

**我的修法**:承认两个存储的**权威等级不同**。

| 失败 | 含义 | 处置 |
|---|---|---|
| MySQL 写失败 | 改动**没有发生** | 请求失败 |
| ES 写失败 | 改动**确实发生了** | 请求**成功**,`user_index_backlog` 记一行,修复回路每 30s 排空 |

配套的三件(原版都没有):

1. **顺序固定为 MySQL 先写** —— 「ES 是派生的、随时可以重建」这个性质**只在这个顺序下成立**
2. **backlog 表主键是 `user_id` 本身**,重复失败撞主键然后 update ⇒ 一个用户永远只有一行;修复时从 MySQL 重读当前值,所以**只记身份不记内容**
3. **启动时索引建不出来 → 照常启动但暂停索引**(`setIndexReady(false)`),写入直接进 backlog。⚠️ 因为「照写不管」比「不写」更糟:第一份文档会自动建出一个**猜的 mapping,事后改不了**

**守着它的测试**:★ `UserTest.AnIndexingOutageDoesNotFailTheWriteOrLoseTheRepair`(制造 ES 故障 → 断言写请求成功 + backlog 有记录 + 恢复后能搜到)、`UserTest.SearchIsRefusedRatherThanWrongWhileTheIndexIsUnavailable`。

---

### 11. 资料修改没有版本列 ⇒ 并发编辑静默丢更新

**原版**:`#pragma db object table("user")`,没有 `optimistic`,没有版本列;修改流程是 `select_by_id` → 改字段 → `update`。而 **ODB 的 `update()` 写全部列**。

```
手机上改昵称  读到行(nickname=老王, avatar=旧)
电脑上改头像  读到行(nickname=老王, avatar=旧)
手机 写回(nickname=小王, avatar=旧)
电脑 写回(nickname=老王, avatar=新)     ← 改名被静默回滚
两个请求都返回 success=true
```

**我的修法**:`optimistic` + `#pragma db version` 列;输的那次 `update` 抛 `odb::object_changed` → `classifyDbException` 归成 `DbResult::Retry` → `applyEdit()` **重新加载后整体重试**(最多 3 次)。

★ **「重新读」是这个修法的核心**:复用第一次读到的对象去重试,等于把那个陈旧副本再写一遍 —— 正好是它要防的丢更新。三次都输回的是「正在被并发修改,请重试」,而不是「你的输入有问题」。

> ⚠️ 诚实记录:**我的第一版也没有版本列**,和原版一样。是写 `ConcurrentEditsOfDifferentFieldsDoNotOverwriteEachOther` 时暴露的。

**守着它的测试**:★ `UserTest.ConcurrentEditsOfDifferentFieldsDoNotOverwriteEachOther`。

---

### 其他(较小,但都是真的)

| 缺陷 | 原版 | 后果 | 我的做法 |
|---|---|---|---|
| **昵称同时当登录名和显示名** | `_nickname` 是 `unique`,登录用 `select_by_nickname` | 逻辑上不可能成立:凭据要唯一、显示名要可改 ⇒ **改个昵称就把登录名交给下一个人** | 拆成不可变的 `username`(ASCII、唯一、不进索引)+ 自由可改的 `nickname` |
| **密码字符白名单用了严格不等号** | `password[i] > 'a' && password[i] < 'z'` … | 字母 `a z A Z` 和数字 `0 9` **六个字符全被判非法**,而且报错信息把密码打进日志 | 只查长度和编码(现行 NIST 指引:去掉组合要求);上界 128 **字节**是为了给 PBKDF2 的开销封顶 |
| **昵称校验只查长度** | `return nickname.size() < 22;`(注释写的是「3~15、字母数字下划线连字符」) | 空昵称合法;22 字节在 utf8mb4 下只够 7 个汉字;控制字符/首尾空格都能进 | 按**码点**计数(1~32)、验 UTF-8 合法性(拒绝 overlong / 代理半区 / 截断)、拒控制字符、拒首尾空白 |
| **签名无长度上限** | `_description` 是无 `type()` 声明的 nullable string → TEXT | 而每次**无关**的资料修改都会把整份签名重发给 ES ⇒ 60 KB 签名 = 每次改头像 60 KB 流量 | `VARCHAR(255)` + 255 码点上限 |
| **Redis 无超时** | `RedisClientFactory::create(host, port, db, keep_alive)`,`connect_timeout`/`socket_timeout` 全默认 = **永远等** | 一台消失(而不是拒绝)的机器会**永久占住一个 RPC worker**;brpc 实测跑 9 个 worker ⇒ 9 次就停摆,而健康检查全绿 | 300ms 双超时 + 连接池 ≥ worker 数 |
| **Redis 调用无异常捕获** | 9 处调用一处都没包 | redis-plus-plus 靠抛异常报错,未捕获的异常会**越过 `ClosureGuard`**,把一次 Redis 重启变成 RPC 连接层的错误行为 | `redisTry()` 统一包裹,失败一律**当「拒绝」**处理 |
| **Redis 键无前缀、同库混放** | 会话 / 登录标记 / 验证码三类键共用一个无前缀命名空间 | 一个会话 ID 撞上一个 `code_id` = **四位验证码覆盖掉一个活会话**,还带来一个 5 分钟 TTL | `sess:` / `uses:` / `smsreq:` 三个前缀,全部有 TTL |
| **计数器与 TTL 分两条命令** | (原版无限流) | 我自己实现时的坑:`INCR` 后 `EXPIRE` 两个来回可能只成功前一半 ⇒ **这个手机号再也拿不到验证码** | 一个 Lua 脚本 |
| **头像走 `bytes` 经用户服务转发** | `SetUserAvatarReq.avatar` 是 bytes;服务把它 `PutSingleFile` 给文件服务 | 硬依赖文件服务 + 无界请求体 + 落库失败留孤儿文件 + 上传全程占住一个 worker | 只收 `avatar_id`(客户端直传文件服务),`validAvatarId()` 复用文件服务的 id 格式定义 |
| **`GetUserInfo` 顺带下载头像字节** | `GetSingleFile` 取 `file_content` 塞进 `UserInfo.avatar` | 一次「读资料」变成两次跨服务调用 + 一份图片进内存;文件服务挂了则**资料完全读不出来** | `UserInfo` 只带 `avatar_id` |
| **手机注册的昵称 = user_id** | `User(uid, phone) : _nickname(uid)` | 每个手机注册用户在所有人眼里显示一串 22 字符 hex(★ 而这也是 §一.2 那条链的关键) | `"user-" + 手机号后四位` |
| **无优雅关停 / 无主动摘除** | `_rpc_server->RunUntilAskedToQuit()` | etcd key 等租约过期(TTL 3s)才消失,期间路由过来的请求全失败 | 先 `unregister()` → 停留 grace 窗口 → 停修复线程 → `Stop(0)`+`Join()`;并显式打开 `graceful_quit_on_sigterm` |
| **搜索没有 size** | `ESSearch(...).search()` | ⚠️ ES **默认只返 10 条**,不报错不告警 —— 静默截断 | 契约强制 `size`,`validSearchSize()` 限 1~50 |
| **无启动探测** | 三个客户端构造成功即认为可用 | 一个连不上 MySQL 的实例会把自己注册成健康的,然后对所有人回答「查无此人」 | 三档门禁(MySQL/Redis 拒启、ES 降级、短信不设门禁)|

---

## 二、我补的健壮性增强(原版没有,不算「缺陷」)

| 项 | 原版 | 我的做法 | 为什么 |
|---|---|---|---|
| **短信熔断** | 无 | `BreakingSmsVerifier` 包裹提供商,**只对 `Unavailable` 计数** | 提供商是同步的第三方调用,跑在 RPC worker 上;它不应答时熔断保住的是 worker,让不需要短信的登录注册照常工作。⚠️ 拿「码输错了」计数会让熔断器在健康流量上跳闸 |
| **短信限流** | 无 | `SmsRateLimiter`,每号每小时 5 次,Lua 原子 | 提供商自己也限流,但那时**短信已经发出去、钱已经花了**,而它的拒绝和投递失败长得一样。不限流的话,这个接口是「谁都能调、按需花钱」 |
| **三态 `SmsResult`** | `bool` | `Ok` / `Rejected` / `Unavailable` | 「码错了」和「提供商连不上」是两件事;bool 会迫使调用方把一次故障报成「你的验证码错误」——不真实、不可行动、且掩盖故障 |
| **索引修复回路** | 无 | 30s 一轮:重建索引 + 排空 backlog | 没有它,一次启动时的 ES 故障会让这个实例**整个生命周期都不索引任何东西** |
| **输入校验层** | 散落在处理函数里的两个 helper | 独立的 `user_policy.hpp`:纯函数、无存储无网络无时钟 | 这是全系统**每个敌意字符串第一个到达**的地方,必须能在没有任何中间件的情况下整套测 |
| **UTF-8 按码点计长** | 无(按字节) | `utf8Length()` 拒绝 overlong / 代理半区 / >U+10FFFF / 截断 | VARCHAR(n) 在 utf8mb4 下数的是**码点**;按字节算会在列容量三分之一处就拒掉合法中文昵称,不算则让 MySQL 静默截断或报 errno 1366(那个错误信息说的是连接字符集,客户端拿它没用) |
| **`request_id` 贯穿日志** | 部分路径有 | 每条日志都带 | 这是把一次客户端投诉和存储层日志行连起来的唯一线索 |
| **`curl_global_init` 显式调用** | 无 | `main` 里调一次 | libcurl 7.81 的它**不是线程安全的**(7.84 起才是),而 ES 和短信都从多个 worker 走 curl |
| **配置项带解释** | 裸 flag | 每个 `DEFINE_*` 的说明写「为什么是这个值」 | 例:`redis_pool_size` 的说明里写着「brpc 实际跑 9 个以上 worker,不管 `--rpc_threads` 设多少」 |

---

## 三、测试的重写

| | 原版 | 我的 |
|---|---|---|
| 组织 | 1 个 `user_client.cc`(279 行)+ 3 个手工 demo 目录(`mysql_test` / `redis_test` / `es_test`,各带 Makefile) | 三层:`user_unit_test`(36,**无网络**)/ `user_direct_test`(37,真 MySQL+Redis+ES,**不走服务发现**)/ `user_client`(9,**走 etcd 发现**)|
| 数量 | **8 个 TEST**(另 2 个被注释掉) | **82 个** |
| 覆盖 | 全是 happy path | 每个失败路径都有断言:不可用 vs 不存在、并发、注入、越权、伪造会话、ES 故障、限流 |
| 前置状态 | ⚠️ 依赖一个**硬编码的已存在账号** `"1d56-513d8e49-0002"` 和昵称「猪妈妈」 | 每个用例自己造数据自己读回,不共享状态(`--gtest_filter` 单跑也过) |
| 手机号相关 | ⚠️ `std::cin >> code` **手工输验证码**,所以那两个用例被注释掉了 | `FakeSmsVerifier` 注入(单测/集成),真提供商单独一个 `sms_manual_check` 手工二进制 |
| 安全断言 | 无 | 注入载荷、空密码登录、伪造/畸形会话、跨号码用码、搜索不回显手机号、越权改资料 |
| 并发 | 无 | 同名并发注册只产生一个账号 / 并发改不同字段互不覆盖 / 并发登录只留一个活会话 / 端到端并发注册 id 不撞 |
| ★ **日志断言** | 无 | `user_direct_test` 跑完**回读自己的日志文件**,断言明文密码从未被写进去 |
| ★ **跨服务契约** | 无 | `handover_check`:message 服务对着**真**用户服务解析发送者资料,**message 侧一行未改**(桩必须没注册,任何来自桩的答案都算失败)|
| 服务发现 | 客户端里有服务发现,但只用来选 channel | `user_client` 里**不出现任何 ip**;含「请求在多实例间均分」和「主动摘除比租约到期快得多」两个用例 |

★ **三条并发用例是这次最有价值的测试**:§一.11 的乐观锁、§一.2 的哈希升级、§三.5 的会话原子性,全都是它们逼出来的 —— 前两个我第一版写错了。

---

## 四、有意保持一致的地方(以及为什么不改)

这一节比第一节更能说明这是**有判断的取舍**而不是无脑改。

| 保留 | 为什么不改 |
|---|---|
| **三层类结构**(`Impl` / `Server` / `Builder`) | 装配顺序有硬依赖(存储 → RPC → 注册),Builder 把「必须先调 X」变成一句显式的 `abort()` 而不是一段口头约定。这个结构是好的,我只加了顺序检查和门禁 |
| **`user_id` 继续用 `uuid()`** | ★ 它不是凭据,唯一要求是不撞。id 和凭据是两种东西 —— 把所有 id 都换成 CSPRNG 是没看懂问题在哪 |
| **三个存储的划分** | 「昵称模糊搜索用关系库做是全表扫」这个判断完全正确,ES 存一份派生副本是对的。我改的是**失败语义和 mapping**,不是这个决定 |
| **手机号格式规则** | 「1 开头、第二位 3~9、共 11 位」直接沿用 —— 提供商接受的就是这个,原版这条是对的 |
| **`GetMultiUserInfo` 用 `map` 而不是 `repeated`** | 调用方(message)是拿 sender_id 去查,`map` 是 O(1);而且这个契约已经冻结,改它要重测一个已经绿的服务 |
| **验证码状态放 Redis 而不是 MySQL** | 短命数据不该进持久存储。我把码本身推给了提供商,但「这类状态归 Redis」这个判断保留 |
| **头像存文件服务、库里只存 file id** | 原版的**数据模型是对的**,错的是接口层让字节流经了这个服务。所以我改接口,不改表 |
| **密码在网线上是明文** | 依赖 TLS 在网关终结。应用层再加一层加密只是把密钥问题搬个地方,而且会让「服务端永不知道明文」这句话变成假的(登录时按需重做哈希需要明文)|
| **启动时建 ES 索引** | 比懒建好:mapping 建完改不了,所以必须在**能拒绝启动的时刻**验证它。我保留时机,只改「建不出来时怎么办」|
| **`success=false` + `errmsg`,不用 `SetFailed`** | 全项目一致。理由在 `5-brpc.md`:controller error 是传输层失败,会被重试到别的节点 |
| **ES 里存手机号并可精确匹配** | 「已经知道号码的人可以找到人」是真实功能。我加的是「搜索结果里永不回显手机号」|

---

## 五、工程约定上的替换(无优劣)

| 项 | 原版 | 我的 |
|---|---|---|
| 命名空间 / 目录 | `bite_im` / `server/user` | `chat_im` / `myim/user` |
| 注释、日志、错误串 | 中文 | **一律英文**(北美求职作品集);笔记保持中文 |
| 给客户端的错误信息 | 中文且**很具体**(「用户名或密码错误 - 昵称-密码」) | 英文、**故意含糊且统一**,不回显输入 |
| 构建 | 每个服务一个手写 Makefile | 顶层 CMake,`myim_proto` 一个共享目标 |
| 单文件 774 行 | 一个 `user_server.hpp` 装下全部 | 6 个文件按职责切:policy / table / session / index / service / server |
| 时间戳 | 无(表里没有创建时间) | `nowMs()` 毫秒,`_create_time` 列;单位在 `common/utils.hpp` 一处决定 |
| 共享层 | `server/common/*` | `myim/common/*`,本次新增 `password` / `token` / `sms` / `redis` / `base64` |
| 短信 SDK | 阿里云 C++ SDK(`DMSClient`)| ⚠️ **链不上**(jsoncpp ABI 冲突,见 [`../13-user.md`](../13-user.md) §四.6),改用 libcurl + OpenSSL HMAC 直连 HTTPS |
| ODB 生成物 | 进源码树 | 进构建目录 |

---

## 六、面试怎么讲这些差异

▎**「你在这个项目里做过最有价值的一件事?」**
> 「用户服务。我是照一份参考实现重写的,过程中读它的源码查出了 11 处缺陷,其中 5 处是安全问题。最能说明问题的一条是:它的 proto 里每个写接口都有两个字段,一个 `user_id` 注释写着『网关鉴权后填入』,一个 `session_id` 注释写着『客户端身份识别的关键字段』。我 grep 了整个实现,`session_id` **一次都没有被读过**。所以任何能连到那个端口的东西都能改写任意人的资料、读任意人的手机号。我的修法不是加一行校验,是**把 `user_id` 从契约里删掉** —— 校验要靠人记住,不存在的字段没法漏。」

▎**「最难的 bug?」**(两个都能用,看面试官偏安全还是偏系统)
> **偏安全**:「一条无凭据的账号接管。手机注册的账号密码列是 NULL,ODB 访问器对 NULL 返回空串,登录是 `submitted != stored` 直接比较 —— 于是空密码变成 `"" != ""`,判定通过。而登录名就是昵称,手机注册时昵称被设成了 user_id,user_id 在任何一条消息里都能看到。**三个决定单独看都不算错**:空串兜底、手机注册不设密码、用 `!=` 比。我修了三处,每处单独都能断掉这条链。」
>
> **偏系统**:「它有一段创建 ES 索引的代码,settings、mappings、每个字段的类型和分词器都写得很正经。我读客户端库时发现它调的是 `index()` —— 那是写文档的接口。那份 mapping 被当成一条数据存进了索引,真 mapping 一直是 ES 猜的。更有意思的是它的搜索**依赖**这个 bug:它查 `phone.keyword`,而那个子字段只有在动态 mapping 下才存在,把配置改对搜索反而会坏。ES 的 mapping 建完不能改,所以这种问题只能靠启动时校验发现 —— 我把 mapping 收成一个函数,服务端、修复回路、测试三处共用一份。」

▎**「你怎么保证你的实现不是换了一批新 bug?」**
> 「三件事。一是分层测试:36 项完全不碰网络,37 项打真的 MySQL/Redis/ES,9 项走服务发现;二是把每个设计决定变成可执行断言 —— 比如『明文密码永不进日志』是一个**回读自己日志文件**的测试,『生成的会话 id 没有可预测前缀』是一个统计断言;三是并发用例,它们逼出了我自己的两个 bug:资料修改的丢更新、和登录时哈希升级的顺序。」

▎**「有没有你判断原版是对的、所以保留了的地方?」**(★ 这题几乎一定会被问,§四 就是为它准备的)
> 「不少。比如 `user_id` 我仍然用它那个基于 mt19937 的 `uuid()` —— 因为它不是凭据,唯一要求是不撞;会话 id 才换成 `RAND_bytes`。再比如它的三存储划分、头像只在库里存 file id、验证码状态放 Redis、启动时建索引这几个判断都是对的,我改的是失败语义而不是这些决定。**只列改动像在挑刺,把保留的说清楚才是取舍。**」

---

## 七、自测

- [ ] 说清「删字段」和「加校验」在三个月后新加第 15 个 RPC 时的差别
- [ ] 完整讲出空密码接管那条链的四步,并指出三个「各自都不算错」的决定
- [ ] 为什么把 ES 索引配置的 bug 修对,搜索反而会坏?
- [ ] 「MySQL 挂了」为什么不能和「密码错了」合并,而「没这个用户」为什么**必须**和「密码错了」合并?
- [ ] `user_id` 用 `uuid()`、会话 id 用 `RAND_bytes` —— 这个区别说明我理解了什么?
- [ ] 「已登录标记」这个设计要靠哪个别的服务的哪个回调才正确?我为什么换成驱逐旧会话?
- [ ] ES 写失败为什么不该失败请求?这依赖哪一个前提?
- [ ] 我保留了原版哪五个判断,理由分别是什么?
