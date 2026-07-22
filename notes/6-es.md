# Elasticsearch —— 分布式全文搜索引擎

---
## 一、逻辑设计（面试怎么答）

### ES 是什么？解决什么问题？

- **Elasticsearch = 开源分布式全文搜索引擎**，底层基于 Lucene，对外暴露 RESTful HTTP 接口（默认端口 **9200**）。
- MySQL 擅长精确查询和事务，但做**中文模糊全文搜索**时 `LIKE '%key%'` **无法走索引**（前导通配符），只能全表扫描，而且**不支持分词**——搜"张三丰"匹配不到"张三"。
- ES 用**倒排索引 + 分词器**专门解决全文检索，所以本项目里凡是"搜索"功能都交给 ES，其余数据仍在 MySQL/Redis。

### 面试话术：

▎ "MySQL 模糊查询 `LIKE '%x%'` 无法用索引、要全表扫描，且不支持中文分词和相关性排序。ES 用倒排索引 + IK 分词，专为全文检索设计，支持分词、打分、排序，海量数据下性能远优于 MySQL。项目里搜索走 ES，事务性数据仍在 MySQL，各司其职。"

### 项目里 ES 承担两件事（记住这两个索引）

| 索引 | 用途 | 触发点 |
|---|---|---|
| `user` | 好友添加时按 **手机号 / 账号 / 昵称** 搜人 | `friend_server.hpp:228` |
| `message` | 在某个会话里按**关键词搜历史消息** | `message_server.hpp:222` |

---
## 二、语法/技术点（只挑关键）

### ★ 1. 核心概念对照表（面试高频，必须能背）

| ES | 关系型数据库 | 说明 |
|---|---|---|
| **Index 索引** | Database | 一类文档的集合，名字必须**全小写** |
| Type 类型 | Table | 7.x 已弱化，统一用 `_doc` |
| **Document 文档** | Row | 一条 JSON 记录 |
| Field 字段 | Column | JSON 的一个 key |
| **Mapping 映射** | Schema/表结构 | 定义字段类型、是否分词、用哪个分词器 |

### ★ 2. `text` vs `keyword`（面试必问）

| | `text` | `keyword` |
|---|---|---|
| 是否分词 | ✅ 分词，建倒排索引 | ❌ 不分词，整体一个词 |
| 匹配方式 | `match`（全文模糊） | `term`（精确等值） |
| 项目用在 | `nickname`、`content` | `user_id`、`phone`、`chat_session_id` |

**经典技巧：** 一个字段可以同时有两种索引方式，用 **`字段名.keyword`** 访问它的精确子字段。项目里 `phone.keyword`、`user_id.keyword` 就是这个用法。

### ★ 3. 分词器 analyzer

- 默认 **`standard`**：英文按空格切、**中文按单字切** → 中文搜索几乎没用。
- **`ik_max_word`**（IK 中文分词器，需装插件）：把"中文分词器"切成"中文/分词/词器…"，最细粒度、召回率高。
- **规律：要中文全文搜的字段用 `ik_max_word`，精确匹配字段用 `standard`。**

### ★ 4. bool 复合查询（封装的核心，务必理解）

```json
"query": { "bool": {
    "must":     [ ... ],   // 必须满足，参与算分（AND）
    "should":   [ ... ],   // 满足其一即可，影响相关性得分（OR）
    "must_not": [ ... ]    // 必须不满足，只过滤不算分（NOT）
}}
```
- `match`：分词后匹配（模糊）
- `term` / `terms`：精确匹配单个值 / 多个值

---
## 三、项目使用（重点：客户端二次封装）

C++ 没有官方 ES SDK，项目用第三方库 **elasticlient**（底层 cpr 发 HTTP + jsoncpp 拼 JSON）。它只提供最原始的 `index / get / search / remove`，参数全是**字符串 JSON**，要自己手拼正文。

**痛点：** 每次搜索都手写几十行嵌套 JSON，易错且不可读。
**解决：二次封装** —— 用**建造者模式（链式 append）**把拼 JSON 的过程包起来，使用者只填字段名和值。这就是 `common/icsearch.hpp` 的全部内容，**也是面试讲 ES 时你的亮点**。

### 封装的 4 个类

| 类 | 作用 | 关键点 |
|---|---|---|
| `ESIndex` | 建索引（建表） | 链式 `append(字段, type, analyzer, enabled)` 累积到 `_properties`，`create()` 时组装 `settings + mappings` |
| `ESInsert` | 插入文档 | 模板 `append` 支持任意类型；`insert(id)` 传业务 id 当文档 id |
| `ESRemove` | 按 id 删 | 消息撤回时用 |
| `ESSearch` | 搜索 | 封装 bool 查询的 4 种条件累积器 |

### 建索引实战（`data_es.hpp` — `ESUser::createIndex()`）

```cpp
ESIndex(_es_client, "user")
    .append("user_id", "keyword", "standard", true)   // 账号：精确
    .append("nickname")                                // 默认 text + ik_max_word：中文分词
    .append("phone", "keyword", "standard", true)      // 手机号：精确
    .append("description", "text", "standard", false)  // ★ enabled=false 只存不索引
    .append("avatar_id", "keyword", "standard", false) // ★ 头像ID 只存不搜
    .create();
```
注意 `enabled=false` 的字段（签名、头像）——**只存储不建索引**，因为没人会去搜签名和头像，省空间省写入性能。

### 用户搜索：`should` + `must_not`（`data_es.hpp:53`）

```cpp
ESSearch(_es_client, "user")
    .append_should_match("phone.keyword", key)          // 手机号 or
    .append_should_match("user_id.keyword", key)        // 账号   or
    .append_should_match("nickname", key)               // 昵称(分词) —— 三选一命中
    .append_must_not_terms("user_id.keyword", uid_list) // ★ 排除掉已是好友的
    .search();
```

### 消息搜索：`must`（`message_server.hpp:222`）

```cpp
ESSearch(_es_client, "message")
    .append_must_term("chat_session_id.keyword", ssid)  // 必须是这个会话(精确)
    .append_must_match("content", key)                  // 内容必须分词命中
    .search();
```
限定会话 **且** 内容匹配，两个条件都必须满足 → 用 `must`。

### 结果解析的两层壳

```cpp
json_res["hits"]["hits"]          // ← 命中数组
    [i]["_source"]["user_id"]     // ← 真正的业务数据在 _source 里
```

### 面试话术：

▎ "第三方 elasticlient 只提供裸 HTTP 接口、正文要手拼 JSON。我用**建造者模式**封装了 ESIndex/ESInsert/ESRemove/ESSearch 四个类，每个提供链式 `append` 把字段逐个塞进 `Json::Value`，最后统一序列化发请求。使用者只关心字段名和值，不用碰 JSON 格式。搜好友用 should(手机/账号/昵称任一命中) + must_not(排除已有好友)，搜消息用 must(限定会话且内容命中)。"

---
## 四、面试可能问到的（延伸）

- **Q：倒排索引原理？** → 正排是"文档→词"，倒排是"**词→文档列表**"。分词器先把文档切成词条，为每个词条建一个包含它的文档 id 列表；搜索时把查询词分词，直接查每个词命中哪些文档并按相关度打分，避免全表扫。
- **Q：新增和更新怎么区分？**（陷阱题）→ **不区分**。ES 的 index 操作以文档 id 为准，**id 已存在就整体覆盖**。项目把业务 id（user_id / message_id）当文档 id 传进去，所以同一个 `appendData` 接口既是新增也是更新，注册和改资料都调它。
- **Q：`enabled: false` 有什么用？** → 该字段**只存储、不建索引**，不能被搜索但能在 `_source` 里取回。用于头像、签名这类"要展示但不需要搜"的字段。
- **Q：为什么 ES 只支持 JSON，不支持 protobuf？** → ①proto 前提是**双方共享 .proto、结构编译期固定**；ES 要存**未知/动态结构**文档（dynamic mapping），与强 schema 冲突。②ES 定位就是 RESTful HTTP + JSON。③ES 查询 DSL 是**深层嵌套、结构灵活**的表达式，JSON 天然匹配。→ 记忆：proto=熟人暗号（要提前对好），JSON=通用普通话（谁都懂）。
- **Q：索引什么时候建？** → 服务启动时构造函数里就 `createIndex()`（`user_server.hpp:38`），**幂等**，已存在不影响。

---
## 小结 / 自测

1. 为什么不用 MySQL 做搜索？→ `LIKE '%x%'` 不走索引、不分词。
2. text 和 keyword 区别？→ 分词模糊 vs 不分词精确。
3. 倒排索引是什么？→ 词 → 文档列表。
4. must/should/must_not？→ AND算分 / OR算分 / NOT只过滤。
5. 项目怎么封装 ES 的？→ 建造者模式，四个类链式 append 拼 JSON。
6. ES 里怎么"更新"？→ 用同一个业务 id 重新 index，覆盖。
7. 结果里业务数据在哪？→ `hits.hits[i]._source`。

---
---

# 📌 本次 Session 我问过的问题（复习用，只列要点）

### Q1. 网络波动会不会导致 ES 数据没存上？怎么保证一致性？

**先纠正一个混淆**：搜索是只读的，失败重搜即可；真正要担心的是**写入**。而项目里**用户信息**和**消息**的写入路径完全不同，可靠性也不一样。

**路径一：用户信息 —— 同步 RPC 双写（弱）**

`user_server.hpp:95` 注册逻辑，**先 MySQL 后 ES**：
```cpp
ret = _mysql_user->insert(user);        // 5. 先写 MySQL
if (ret == false) return err_response(...);
ret = _es_user->appendData(...);        // 6. 再写 ES
if (ret == false) return err_response("ES搜索引擎新增数据失败！");
```
⚠️ **缺陷真实存在**：MySQL 写成功、ES 写失败 → 返回错误给客户端，**但 MySQL 那条数据已提交、没有回滚**。结果是账号在 MySQL 里存在但 ES 搜不到，客户端重试还会撞"昵称已被占用"。**这是课程代码的简化，面试被问到要诚实指出——反而是加分项。**

**路径二：消息 —— 走 RabbitMQ（这才是"保证存上"的机制）**
```
用户发消息 → transmit服务收到 → 发布到 RabbitMQ（快速返回客户端）
                                     ↓ 异步消费
                       message_server.onMessage() → 写 ES(271) → 写 MySQL(329)
```
MQ 靠三点保证最终存上：①**持久化**（落盘，服务崩了消息还在）；②**消费确认 ACK + 重投**（处理失败不 ACK，MQ 重新投递）；③**削峰解耦**（发消息接口不用等 ES/MySQL 写完）。

**一致性手段清单：**

| 手段 | 项目里有没有 | 作用 |
|---|---|---|
| MQ 持久化 + 重投 | ✅ 消息用了 | 网络波动/宕机不丢，失败自动重试 |
| **写入幂等** | ✅ 天然有 | 重试安全的前提 |
| 分布式事务 | ❌ 没有 | 用户双写无回滚，是缺陷 |
| 定时对账/补偿任务 | ❌ 没有 | 生产环境会加：定期扫 MySQL 补 ES |
| 订阅 binlog 同步(canal) | ❌ 没有 | 生产更优方案：MySQL 为准，异步同步 ES |

**幂等要重点讲**：`ESInsert` 用**业务 id 当文档 id**（`insert(uid)` / `insert(message_id)`），ES 的 index 是"id 存在就覆盖"，所以重复写 ES 是**幂等**的——这正是 MQ 敢重投的前提。

▎ **面试话术**："消息走 MQ 异步落库，靠 MQ 的持久化和消费重试保证不丢；因为写入用业务 id 做文档 id，是幂等的，所以重试安全。用户信息是同步先写 MySQL 后写 ES，没有分布式事务，ES 失败不会回滚 MySQL，只能做到**最终一致**——生产环境我会用 binlog 订阅或定时对账来补这个洞。"
