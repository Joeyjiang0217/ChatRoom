# ODB —— C++ ORM 与 MySQL 持久化层

---
## 一、逻辑设计（面试怎么答）

### ODB 是什么？解决什么问题？

- **ODB = Code Synthesis 出品的 C++ 对象关系映射（ORM）框架**，把 C++ 类 ↔ 数据库表自动对应起来，让你**用操作对象的方式操作数据库**，不用手写 SQL。
- 不用 ORM 时的痛点：手写 SQL 字符串 → 手动绑定参数 → 手动遍历结果集 → 手动赋值给 C++ 对象。**重复、易错、列名写错要到运行时才发现、还容易写出 SQL 注入。**

### ★ 核心机制：编译期代码生成（面试必须理解的第一件事）

**C++ 没有反射**，运行时拿不到"这个类有哪些成员、叫什么名字"。所以 ODB 采用和 **protobuf/protoc 完全相同的思路**——**用一个独立的编译器在构建时生成代码**：

```
odb/user.hxx  ──[odb 编译器]──►  user-odb.hxx  (声明)
   (你写的类)                     user-odb.cxx  (持久化/查询实现)
   #pragma db 标注                user.sql      (建表语句)
```

项目里的真实命令（`transmite/test/mysql_test/Makefile:4`）：
```bash
odb -d mysql --std c++11 --generate-query --generate-schema \
    --profile boost/date-time ../../../odb/*.hxx
```
| 选项 | 作用 |
|---|---|
| `-d mysql` | 目标数据库 |
| `--generate-query` | 生成 `odb::query<T>` 查询支持（不加就只能按 id 查） |
| `--generate-schema` | 生成建表 SQL |
| `--profile boost/date-time` | 支持 `boost::posix_time::ptime`（`message.hxx` 用了） |

链接：`-lodb-mysql -lodb -lodb-boost`

### 面试话术：

▎ "C++ 没有反射，ORM 拿不到类的元信息，所以 ODB 用**编译期代码生成**——在 `.hxx` 里用 `#pragma db` 标注类和字段，`odb` 编译器读取这些标注生成持久化代码和建表 SQL。这跟 protobuf 用 protoc 从 `.proto` 生成 C++ 类是**同一个套路**。好处是类型安全（列名写错编译期就报错）、自动参数化查询（天然防注入）；代价是构建流程变复杂、表达能力受 DSL 限制。"

---
## 二、语法/技术点（只挑关键）

### ★ 1. `#pragma db` 标注（最核心）

```cpp
#pragma db object table("user")        // ← 这个类映射到 user 表
class User {
public:
    User(){}                            // ★ 必须有默认构造（ODB 要用它构造对象）
    // ... getter/setter ...
private:
    friend class odb::access;           // ★ 必须！让 ODB 生成的代码能访问私有成员

    #pragma db id auto                  // ← 主键 + 自增
    unsigned long _id;

    #pragma db type("varchar(64)") index unique
    std::string _user_id;               // 业务ID：加唯一索引

    #pragma db type("varchar(64)") index unique
    odb::nullable<std::string> _nickname;   // ← 可为 NULL

    #pragma db type("TIMESTAMP")
    boost::posix_time::ptime _create_time;  // message.hxx 里的时间字段
};
```

**四个必记项：**
| 写法 | 含义 |
|---|---|
| `#pragma db object table("xxx")` | 类 → 表 |
| `#pragma db id auto` | 主键 + 自增 |
| `#pragma db type("varchar(64)") index unique` | 指定列类型、建索引、唯一约束 |
| `friend class odb::access;` | **必须写**，否则生成的代码访问不了私有成员 |

### ★ 2. `odb::nullable<T>` —— 对应 SQL 的 NULL

```cpp
odb::nullable<std::string> _nickname;
// 取值时必须拆包（项目里 getter 统一这么写）：
std::string nickname() { if (_nickname) return *_nickname; return std::string(); }
```
用法和 `std::optional` 一样。`_nickname` 可空是因为手机号注册的用户一开始没昵称。

### ★ 3. 三种查询写法（重要性递减）

```cpp
// ① 类型安全 DSL —— ★首选，参数化查询，天然防注入，列名写错编译不过
_db->query_one<User>(query::nickname == nickname);
_db->query<User>(query::create_time >= stime && query::create_time <= etime);

// ② IN 查询 —— ODB 提供 in_range（项目没用，是应该用的写法）
_db->query<User>(query::user_id.in_range(list.begin(), list.end()));

// ③ 裸字符串重载 —— ⚠️"逃生舱"，原样拼进 WHERE，有注入风险
_db->query<User>(condition_string);
```

### ★ 4. `odb::transaction` —— RAII 事务（又是 RAII）

```cpp
try {
    odb::transaction trans(_db->begin());   // 开启事务
    _db->persist(*user);                    // 增
    _db->update(*user);                     // 改
    _db->erase_query<User>(query::...);     // 删
    trans.commit();                         // ★ 必须显式提交
} catch (std::exception &e) {
    LOG_ERROR("...{}", e.what());           // 未 commit 就析构 → 自动 rollback
    return false;
}
```
**这是项目里每个 DAO 方法雷打不动的模板。** RAII 保证：**只要没走到 `commit()`，析构时自动回滚**——和 brpc 的 `ClosureGuard`、etcd 那课的 RAII 是同一个思想。

### ★ 5. 视图 View —— 只读的多表连接

单表映射解决不了"我的所有单聊会话，以及对方是谁"这种需求。View 做只读多表连接：

```cpp
#pragma db view object(ChatSession = css)\
                object(ChatSessionMember = csm1 : css::_chat_session_id == csm1::_session_id)\
                object(ChatSessionMember = csm2 : css::_chat_session_id == csm2::_session_id)\
                query((?))                       // ← ? 是运行时传入的 WHERE 条件
struct SingleChatSession {
    #pragma db column(css::_chat_session_id)
    std::string chat_session_id;
    #pragma db column(csm2::_user_id)
    std::string friend_id;                       // ← 对方的 uid
};
```
**View 是只读的**（不能 `persist`/`update`），且**连接结构编译期固定**，只有 WHERE 条件能运行时传。

---
## 三、项目使用

### 1. 连接工厂 `common/mysql.hpp`（只有 30 行）

```cpp
class ODBFactory {
public:
    static std::shared_ptr<odb::core::database> create(   // ← 返回【父类】
        user, pswd, host, db, cset, port, conn_pool_count) {
        std::unique_ptr<odb::mysql::connection_pool_factory> cpf(
            new odb::mysql::connection_pool_factory(conn_pool_count, 0));  // ★ 连接池
        return std::make_shared<odb::mysql::database>(     // ← 创建【子类】
            user, pswd, db, host, port, "", cset, 0, std::move(cpf));
    }
};
```
配合 gflags：`-mysql_host=10.0.0.235 -mysql_user=root -mysql_pswd=123456 -mysql_db=bite_im -mysql_cset=utf8 -mysql_port=0 -mysql_pool_count=4`

### 2. DAO 层 —— 每个表一个 Table 类

`mysql_user.hpp` / `mysql_message.hpp` / `mysql_chat_session.hpp` / `mysql_relation.hpp` …
构造函数统一接 `std::shared_ptr<odb::core::database>`（**父类指针**），每个方法都是「try + transaction + commit + catch 记日志返回 false」。

### 3. ★ View 在项目里只用了两处（业务价值最高的部分）

**定义**（全项目只有 `odb/chat_session.hxx` 有 view）：
- `:46` `SingleChatSession`（三表连接，`chat_session_member` **自连接两次**）
- `:58` `GroupChatSession`（两表连接）

**消费**（`common/mysql_chat_session.hpp` 三个方法）→ **业务层只有 friend 服务用**：

| 场景 | 代码位置 |
|---|---|
| 登录后拉会话列表 | `friend_server.hpp:309` `singleChatSession(uid)` + `:323` `groupChatSession(uid)` |
| 删好友时连带删会话 | `friend_server.hpp:101` → `mysql_chat_session.hpp:39` `remove(uid, pid)` |

**为什么要自连接两次？** 一个单聊会话在 `chat_session_member` 里占**两行**，要在**一行结果**里同时拿到"我"和"对方"，必须 JOIN 两次：
```sql
SELECT css.chat_session_id, csm2.user_id AS friend_id
FROM chat_session css
  JOIN chat_session_member csm1 ON css.chat_session_id = csm1.session_id
  JOIN chat_session_member csm2 ON css.chat_session_id = csm2.session_id
WHERE css.chat_session_type = 1        -- 单聊
  AND csm1.user_id = '我'              -- csm1 锚定我
  AND csm2.user_id != csm1.user_id     -- csm2 是"不是我"的那个人
```
**业务动机：单聊会话在数据库里没有名字**（`chat_session_name` 只对群聊有意义）——微信里你看到的会话名和头像其实是**对方的**昵称和头像。所以必须知道"另一个人是谁"。

**收益：避免 N+1 查询。** 不用 view 就得"先查我的所有会话(1次) → 逐个查每个会话的成员(N次)"，50 个会话 = 51 次往返；用 view 是 **1 次**。

### 面试话术：

▎ "项目里用了 2 个 ODB view，都在 `chat_session.hxx`。核心场景是**用户登录后拉会话列表**：单聊会话在库里没有名字，前端显示的其实是对方的昵称和头像，所以必须同时拿到会话 ID 和对方的用户 ID。但会话成员在独立的表里、一个单聊占两行，所以定义了一个 view 把成员表**自连接两次**——`csm1` 锚定当前用户，`csm2` 取出另一个人，一次查询搞定，**避免了 N+1 问题**。删好友时也用同一个 view'根据两个成员反查会话 ID'，然后在一个事务里把会话和成员一起删掉。"

---
## 四、面试可能问到的（延伸）

- **Q：ORM 的优缺点？** → 优点：类型安全、免写样板 SQL、自动参数化防注入、跨数据库可移植。缺点：**表达能力有限**（复杂 SQL 写不出来，只能走逃生舱）、**性能不透明**（生成什么 SQL 不直观、容易 N+1）、**构建复杂**（本项目 ODB 装环境要 3~5 小时）。
- **Q：为什么 view 只用了两处？** → 因为**其他所有场景都是单表 CRUD**，只有"会话列表"需要跨表并返回多个表的列。
- **Q：`friend class odb::access` 为什么必须？** → 成员是 private，ODB 生成的代码在外部，需要友元授权才能读写。
- **Q：为什么用连接池？** → 每次建 TCP + MySQL 认证很贵；池化复用连接，`pool_count=4` 意味着最多 4 条并发连接。
- **Q：ODB 和 MyBatis/Hibernate 的区别？** → Hibernate/MyBatis 靠 **Java 反射**在运行时映射；ODB 因为 C++ 无反射，只能**编译期生成代码**。代价是多一步构建，收益是零运行时开销 + 编译期类型检查。

---
## 小结 / 自测

1. ODB 靠什么把类映射到表？→ `#pragma db` 标注 + **编译期代码生成**（类比 protoc）。
2. 为什么必须代码生成？→ **C++ 没有反射**。
3. 必写的两行是什么？→ 默认构造函数 + `friend class odb::access`。
4. 事务怎么保证安全？→ `odb::transaction` RAII，没 commit 就自动 rollback。
5. View 是什么？能写吗？→ 只读的多表连接映射，**不能 persist/update**。
6. 项目里 view 用在哪？→ 拉会话列表 + 删好友删会话，只有 friend 服务用。
7. 为什么成员表要自连接两次？→ 一个单聊会话占两行，csm1 锚定我、csm2 取对方。
8. view 解决了什么性能问题？→ **N+1 查询**。

---
---

# 📌 本次 Session 我问过的问题（复习用，只列要点）

### Q1. Factory 模式的父类是什么？为什么不用 Builder？

**父类是 `odb::core::database`（抽象基类），子类是 `odb::mysql::database`。**
```
        odb::core::database          ← 抽象基类（纯虚 begin()/execute()/query()...）
                 ▲
      ┌──────────┼──────────┬──────────────┐
odb::mysql::   odb::pgsql:: odb::sqlite::  odb::oracle::
```
`odb::core::database` **不能实例化**。工厂返回父类指针、内部造子类，所以全项目的 DAO 和微服务只依赖抽象接口——**`mysql.hpp` 是全项目唯一出现 `odb::mysql` 字样的文件**，换数据库只改这 30 行。

**⚠️ 但这不是 GoF 的"工厂方法模式"：**

| | GoF 工厂方法 | 这里 |
|---|---|---|
| 工厂本身 | 是类层次，有 `virtual create()`，靠**子类**决定造什么 | 一个 `static` 函数，写死造 mysql |
| 正式名字 | Factory Method | **简单工厂 / 静态工厂方法** |

**准确说法：产品（database）有父子关系 ✅ 是价值来源；工厂（ODBFactory）没有父子关系 ❌ 也不需要。**
（对照：`RedisClientFactory` 返回的 `sw::redis::Redis` **没有任何父类**，那个根本没多态，只是参数打包函数。）

**为什么不用 Builder —— 四个适用条件一条都不满足：**
1. **参数里有大量可选项** → ❌ 这里 7 个全必填，没有伸缩构造函数爆炸问题。
2. **多处以不同配置构造** → ❌ 4 个微服务各在启动时调**一次**，全生命周期就这一次。
3. **需要分步/条件式构造** → ❌ 参数全来自 gflags，同一行同时可用。
4. **底层库支持** → ❌ `odb::mysql::database` 只有**位置构造函数**（9 个参数），套 Builder 只是把丑陋往后挪一层。

**但这个签名确实有真实缺陷**：`user/pswd/host/db/cset` 是**连续 5 个 `std::string`**，传错顺序编译期发现不了。而且 ODB 内部参数顺序还和外面不一样（外 `host, db`，内 `db, host`）。
**正确修法不是 Builder，是「参数对象（Parameter Object）」**——也正是 redis++ `ConnectionOptions` 的做法：
```cpp
struct MysqlOptions { std::string user, pswd, host="127.0.0.1", db, cset="utf8"; int port=0, pool_count=4; };
ODBFactory::create({.user="root", .pswd="123456", .db="bite_im"});   // 具名 + 有默认值
```

### Q2. ★ ODB 怎么防 SQL 注入？项目里破坏了吗？（最重要的一条）

**① 正常情况下 ODB 生成的是预处理语句（Prepared Statement）**，在 MySQL **协议层**走两个包：
```
COM_STMT_PREPARE (0x16)  "SELECT ... WHERE nickname = ?"
    → MySQL 立刻【解析】，语法树【冻结】，占位符位置永远是"一个标量值"
COM_STMT_EXECUTE (0x17)  参数值以二进制单独发送
    → 填进已冻结的语法树，★ 不会再解析第二次 ★
```
**这是防注入的根本原理：代码和数据走两条不同通道，数据永远没机会被当成代码解析。** 不是"转义"——转义依赖字符集（GBK 宽字节注入就能绕过），是下策。

**② 项目里破了两处，第二处是真漏洞（我一开始只找到第一处）**

| 位置 | 拼接内容 | 是否可利用 |
|---|---|---|
| `mysql_user.hpp:71` `select_multi_users` | `user_id in ('id1','id2')` | ❌ 当前打不到 |
| **`mysql_message.hpp:35` `recent`** | `session_id='<ssid>'` | 🔴 **可从公网打穿** |

**破口①（有隐患但打不到）**：`IN` 的占位符个数运行时才确定，编译期 DSL 表达不了 → 手拼。但批量接口 `GetMultiUserInfo` **没暴露在网关上**，所有 id 都来自数据库、由服务端 `uuid()` 生成，物理上不含单引号。
**⚠️ 仍是缺陷**：保证它安全的不变量**跨 4 个微服务**，函数签名上完全看不出来。哪天有人加个"批量导入好友"直接复用它，漏洞当天成立。

**破口②（真漏洞）**：
```cpp
// mysql_message.hpp:44
cond << "session_id='" << ssid << "' ";                 // ★ 客户端可控字符串直接拼进 SQL
cond << "order by create_time desc limit " << count;
```
完整链路：
```
① 客户端 POST /service/message_storage/get_recent   (gateway_server.hpp:42 路由)
        body 里 protobuf 字段 chat_session_id = 任意字符串
② 网关 GetRecentMsg：只做了 req.set_user_id(*uid)，chat_session_id 【零校验原样透传】
③ message_server.hpp:137  request->chat_session_id()  【零校验】
④ mysql_message.hpp:44    拼进 SQL 💥
```
攻击载荷 `' OR 1=1 -- ` 拼出来：
```sql
WHERE session_id='' OR 1=1 -- ' order by create_time desc limit 100
```
→ **返回全站所有会话的消息**。而项目**密码是明文存储**的（`user_server.hpp:131` 直接 `password != user->password()` 比对），后果更严重。

**③ 同一接口还叠了 IDOR**：`GetRecentMsg` 拿到了 `user_id` 却**从没校验"你是不是这个会话的成员"** → 只要知道会话 ID 就能读任意会话。**说明项目做了认证但完全没做授权。**

**④ 正确修法（三道独立防线）**
```cpp
// ① 网关：格式校验          if (!valid_uuid(req.chat_session_id())) reject;
// ② 服务层：授权校验        if (!isMember(cssid, uid)) reject;
// ③ DAO：参数化
result r(_db->query<Message>(query::session_id == ssid +
         "ORDER BY create_time DESC LIMIT " + query::_val(count)));
// select_multi_users 改用：query::user_id.in_range(list.begin(), list.end())
```

**⑤ ODB 的固有边界**：参数化**只能保护"值"，永远保护不了"标识符"**（表名、列名、ORDER BY 的列）——因为标识符是语法结构，解析阶段就要知道。**处理标识符的唯一正确方法是白名单，不是转义。**

### Q3. 网关不是校验了 session_id 吗？为什么还能注入？

**⚠️ 命名陷阱：这个请求里有两个 "session"，是完全不同的东西。**
```protobuf
message GetRecentMsgReq {
    string chat_session_id = 2;        // ★ 聊天会话ID：看哪个对话框 —— 网关【零校验】
    optional string session_id = 6;    // ★ 登录会话ID：身份凭证    —— 网关【校验】
}
```
网关只做三件事：查 Redis 换 uid → 覆盖 `user_id` 字段 → 转发。**从头到尾没碰过 `chat_session_id`。**

**更麻烦的是 DAO 层的形参名也叫 `ssid`、列名也叫 `session_id`** —— review 的人很容易误以为它就是网关校验过的令牌，从而得出"值可信"的错误结论。**这个漏洞的根因其实是命名混淆。**

**网关的校验到底挡住了什么？只挡住匿名攻击者。** 攻击者只需要：注册账号 → 登录拿合法 `session_id` → 在同一请求里把 `chat_session_id` 填成载荷。

| | 回答的问题 | 本项目 |
|---|---|---|
| **认证** Authentication | 你是谁？ | ✅ 网关查 Redis |
| **授权** Authorization | 你能碰这个资源吗？ | ❌ **完全没做** → IDOR |
| **输入校验** Input Validation | 这个值格式合法吗？ | ❌ **完全没做** → 注入 |

> **一个通过了认证的用户，依然是不可信的输入源。** 绝大多数真实入侵都来自持有合法凭证的账号。

### Q4. 为什么每张表都有 `_id`（自增）和业务 ID（如 `_user_id`）？

**先看事实**：6 张表全部如此；`_id` **没有 getter、没有 setter、没有任何一处查询用到它** —— 它对应用层完全不可见，**存在理由 100% 在存储引擎内部**。

**理由① InnoDB 聚簇索引（最硬核）**

InnoDB 的**表本身就是一棵以主键排序的 B+ 树**，**叶子节点存整行数据**，所以**主键顺序 = 物理存储顺序**。
- **自增整型**：永远追加在**最右侧页** → 零页分裂、填充率接近 100%、**热点页永远常驻 Buffer Pool**。
- **随机 UUID**：落到树的**随机位置** → ①频繁**页分裂**（填充率掉到 ~50%，占两倍空间）②碎片化 ③ **★ 表一旦大过内存，每次插入都是一次磁盘随机读** —— 吞吐可能差**两个数量级**。

**第二刀：二级索引叶子节点存的是主键值**（不是物理地址，因为行会随页分裂移动）。所以**主键多大，每个二级索引的每条记录就多背多大**：

| 主键方案 | 二级索引里主键占用 | `user` 表 3 个唯一索引 × 1000万行 |
|---|---|---|
| `BIGINT UNSIGNED` | 8 字节 | 240 MB |
| `varchar(64)` UUID | ~20 字节 | 600 MB（**+360MB 纯浪费**，还挤占 Buffer Pool） |

**理由② 解耦**：主键是所有二级索引的引用目标，**改主键 = 重建整棵聚簇索引 + 所有二级索引**；业务 ID 只是普通列，从 UUID 换成雪花算法只改一列数据和一个索引。
（附带技术理由：ODB **强制**每个 `#pragma db object` 有且仅有一个 id。）

**理由③ 不可枚举**：自增 ID 对外暴露 = 送人一个 `for(i=1..N)` 遍历全库的循环，还泄露业务增长速度。
**★ 直接接上 Q3**：`GetRecentMsg` 的 IDOR 现在没被大规模利用，**唯一原因就是 `chat_session_id` 是不可枚举的 UUID**。如果是自增整型，一个 for 循环 5 分钟拖走全站聊天记录。
> **但不可枚举 ≠ 授权。** 它是"锁难撬"，授权是"你根本没有这扇门的钥匙"。ID 一旦泄露（截图、日志、上一课那个注入），IDOR 立刻可用。

**⭐ 现代补充（拉开差距的点）**：问题**不在 UUID，在"随机"**。
| 方案 | 结构 | 单调递增 |
|---|---|---|
| UUIDv4（≈本项目的 `uuid()`） | 纯随机 | ❌ 最差 |
| **UUIDv7 / ULID** | 时间戳前缀 + 随机 | ✅ |
| **雪花算法 Snowflake** | 41位时间戳+10位机器ID+12位序列 | ✅ 且是 64 位整型 |

用 UUIDv7 或雪花算法**完全可以直接当主键**，同时拿到"分布式生成 + 不可枚举 + 插入有序"。本项目还需要双 ID，是因为它的 `uuid()` 前 12 位是**纯随机十六进制**，没有任何有序性。

**⚠️ 项目的真实缺陷（诚实作答素材）**：
```cpp
// relation.hxx —— 好友关系表
#pragma db id auto            unsigned long _id;
#pragma db type("varchar(64)") index   std::string _user_id;   // 非 unique
#pragma db type("varchar(64)")         std::string _peer_id;   // ★ 完全没索引
```
- **缺少 `UNIQUE(user_id, peer_id)` 联合唯一约束** → 客户端网络抖动重试一次"同意好友申请"，就会产生**两条一模一样的好友关系**。`chat_session_member` 同样缺 `UNIQUE(session_id, user_id)`。
- `_peer_id` 没索引 → "谁把我加为好友了"这类反向查询全表扫描。

> **代理主键的经典陷阱**：加了自增 `_id` 后每行天然"唯一"，很容易忘记业务上的唯一性约束还得单独加。**代理主键替代的是主键的物理角色，替代不了业务约束。**
