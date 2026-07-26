# 12. FileServer（文件存储微服务）

> **这是第一份「完整微服务」笔记。** 前面 1–11 都是单个组件/工具，看的是「一个 API 怎么用」；
> 从这里开始，理解单位变成 **「一次请求的完整生命周期」+「一个服务的职责边界」**。
> 微服务几乎没有新语法，重点是 **怎么把十几个零件装配成一个能跑的服务**，以及 **每个设计决策背后的「为什么」**。
> 后续 user / message / friend 等服务都套下面这套「五角度」模板——骨架一样，变的只有 ②契约 和 ③数据。

---

## 零、一句话定位 + 心智图

| 角度 | FileServer 的答案 | 一句话记忆 |
|---|---|---|
| ① 职责与边界 | 只存取二进制，不懂业务 | `file_id → 一坨字节` |
| ② 接口契约(proto) | 4 个 RPC，单/批 × 上/下；bytes；服务端定 id | 命名权在服务端 = 唯一 + 防穿越 |
| ③ 数据模型 | 落盘 + UUID 命名，无 DB，有状态 | 本体走文件系统，元信息走消息 |
| ④ 组装与启动 | Builder + 依赖注入 | 所有子服务同一骨架 |
| ⑤ 请求调用链 | uuid → 写盘 → 回包，ClosureGuard 兜底 | 失败是「响应」不是「崩溃」 |

---

## 一、职责与边界（定位）

**一句话**：FileServer 是一个 **有状态的存储型微服务**，只干一件事——**把二进制文件落盘 / 从盘里读出来**，用 `file_id` 标识。

**负责什么**：存文件、取文件，支持单个和批量。
**不负责什么（边界）**：
- 不认识「用户 / 消息 / 会话」——它眼里只有 `file_id → 字节`。
- 不解析文件内容（图片、语音一律当 bytes）。
- 不做鉴权、不做业务逻辑。

**在拓扑里的位置**：
```
          发消息（带图片/语音/文件）
客户端 ──► transmite（转发） ──► FileService.PutSingleFile   存文件、拿回 file_id
                                    │
拉头像 / 下文件                      └─► 消息里只存 file_id，不存文件本体
客户端/后台 ──► FileService.GetXxxFile ◄── 需要真实数据时，凭 file_id 来取
```

★ **核心设计：消息只存 file_id、不存文件本体**。证据在 `base.proto` 的注释——`ImageMessageInfo`/`FileMessageInfo`/`SpeechMessageInfo` 都写着「在 ES 中存储消息的时候只要 id 不要文件数据」。这就是 **存储分离**：ES 存元信息（可搜索、体积小），文件服务存本体（大、不进搜索引擎）。

▎面试话术：「文件服务是系统里唯一的有状态存储服务之一。单独拆它，是因为文件是**大块二进制、IO 密集**，扩容方式、故障域、资源特征都和无状态业务服务不同。拆开后，消息服务只保存一个轻量的 file_id，文件本体的读写压力全部隔离在文件服务这侧。」

---

## 二、接口契约（proto）——每个决策的「为什么」

`file.proto` 定义 4 个 RPC：

```proto
service FileService {
    rpc GetSingleFile(GetSingleFileReq) returns (GetSingleFileRsp);
    rpc GetMultiFile (GetMultiFileReq)  returns (GetMultiFileRsp);
    rpc PutSingleFile(PutSingleFileReq) returns (PutSingleFileRsp);
    rpc PutMultiFile (PutMultiFileReq)  returns (PutMultiFileRsp);
}
```

每个设计决策背后的理由（★ 这些正是面试问「你接口为什么这么设计」的答案）：

**1. 为什么单个 + 批量各一套？**
批量下载用于「**获取用户列表时一次性拉一堆头像**」。只有单文件接口的话，拉 50 个头像要 50 次 RPC 往返；批量一次搞定，**大幅减少网络往返(RTT)和连接开销**。

**2. 文件内容为什么用 `bytes` 不用 `string`？**
```proto
message FileUploadData {
    string file_name = 1;
    int64  file_size = 2;
    bytes  file_content = 3;   // ← bytes
}
```
protobuf 的 `string` 会做 **UTF-8 校验**，而文件是任意二进制（图片、音频），用 `string` 可能校验失败或损坏；`bytes` **二进制安全**，原样存取。

**3. ★ 上传响应为什么回传 `file_id`，而不是客户端自己指定？（★★重点）**
文件落盘要有文件名，问题是 **文件名由谁决定**：
- **客户端说了算（危险）**：`filename = _storage_path + 客户端给的名字`。恶意客户端传 `"../../etc/passwd"` →
  拼出 `./data/../../etc/passwd`，`../` 一路跳出 data 目录，指向系统文件 → **目录穿越漏洞(Path Traversal)**：上传能覆盖系统文件、下载能读走 `/etc/passwd`。且两个用户都传 `photo.jpg` 会 **互相覆盖（撞名）**。
- **服务端说了算（项目采用）**：服务端生成 UUID 当 id 和文件名，**再把 id 回传给客户端**。
  ```cpp
  std::string fid = uuid();
  std::string filename = _storage_path + fid;
  writeFile(filename, request->file_data().file_content());
  response->mutable_file_info()->set_file_id(fid);   // 把生成的 id 告诉客户端
  ```
  UUID 里 **不含 `/` 和 `..`**，客户端 **从头到尾碰不到磁盘路径** → 穿越无从谈起（**设计即防御**，不是黑名单过滤 `../`）；集中生成也 **不会撞名**。

  ⚠️ 「回传 id」是这个设计的**必然结果**：名字是服务端现生成的，客户端一开始不知道，只能由响应带回，以后凭它下载。

  原始文件名没丢——它 **跟着消息走**，存在 `FileMessageInfo.file_name`（给前端展示用）。**磁盘名=UUID（机器用，唯一+安全），原始名=file_name（人看，存消息里）** 的职责分离。

**4. request_id 为什么处处都有？** → 详见 **专栏 A**。

**5. 下载用 `map`、上传用 `repeated`？** → 详见 **专栏 B**。

**6. `user_id`/`session_id` 为什么 `optional`？** 只是审计/日志辅助，核心逻辑不依赖，故可选。

---

## 三、数据模型设计（从底层数据理解项目）

**核心决策：文件服务没有数据库，直接落磁盘，UUID 当文件名。**

```cpp
std::string fid = uuid();                     // 生成唯一 id
std::string filename = _storage_path + fid;   // id 就是文件名（省掉一张 id→路径 映射表）
writeFile(filename, request->file_data().file_content());
```

一连串「为什么」：

- **★ 为什么文件落盘、不进 DB？** 大二进制塞进 MySQL 会让 **表急剧膨胀、备份变慢、查询变慢**、占满 buffer pool。业界通行做法：**本体走文件系统/对象存储，DB 只存元信息**。这里连元信息表都省了——file_id 本身就是文件名。
- **★ 为什么 file_id 用 UUID、不用自增主键？**
  - **分布式无中心**：多实例同时生成 id 不需要中心分配自增号，天然不冲突。
  - **不可猜测（安全）**：自增 id 是 1,2,3… 能被遍历；UUID 猜不到。
  - **逻辑 id = 物理文件名**：直接当文件名，省一张映射表。

`uuid()` 实现（`utils.hpp`）：6 字节设备随机数（`random_device`+`mt19937`）+ 2 字节 **原子自增编号**，拼成 16 进制串。随机部分防撞、原子编号防同进程同刻重复。

**★ 有状态 vs 无状态对照（把之前的服务串起来）：**

| 服务 | 状态 | 数据在哪 | 怎么扩展 |
|---|---|---|---|
| 语音识别 | 无状态 | 不存，纯计算 | 随便加实例 |
| **文件服务** | **有状态** | **本地磁盘** | ⚠️ 有坑（见第九节） |

---

## 四、组装与启动（Builder + 依赖注入）

这里就是「把之前学的模块应用起来」。三层类结构：

```
FileServiceImpl   ← 业务处理（4个RPC实现），继承 protobuf 生成的 FileService
FileServer        ← 服务器对象，只管 start()/RunUntilAskedToQuit()
FileServerBuilder ← 建造者，把所有零件装配起来
```

**启动 6 步**（`file_server.cc`）：
```cpp
google::ParseCommandLineFlags(...);              // ① gflags：解析配置（端口/存储路径/etcd地址）
bite_im::init_logger(...);                       // ② spdlog：日志初始化
bite_im::FileServerBuilder fsb;
fsb.make_rpc_server(port, ..., storage_path);    // ③ brpc：建 rpc 服务器 + 注入 FileServiceImpl
fsb.make_reg_object(registry_host, ...);         // ④ etcd：注册到注册中心
auto server = fsb.build();                        // ⑤ 校验零件齐全，产出 FileServer
server->start();                                  // ⑥ 阻塞运行
```

★ **两个设计模式点（面试常问）**：
1. **建造者模式(Builder)**：服务装配步骤多且有顺序依赖。Builder 把「分步构造 + 完整性校验」分离——`build()` 里逐个检查 `_reg_client`/`_rpc_server` 是否就绪，缺了 `abort()`，**保证半成品服务不会被启动**。
2. **依赖注入(DI)**：`FileServiceImpl` 的存储路径构造时从外面传进来（`new FileServiceImpl(path)`），不写死。换路径、测试换目录，业务代码一行不改。
3. **所有权**：`AddService(..., SERVER_OWNS_SERVICE)` 把 `FileServiceImpl` 生命周期交给 `brpc::Server`，服务器析构时自动 delete。

★ **两个易被忽略的启动细节（本次深挖）**：
4. **两个 `start` 别搞混**：
   - `_rpc_server->Start(port)`（在 `make_rpc_server` 里）= brpc 框架启动：**开始监听端口 + 拉起后台工作线程，然后立即返回（非阻塞）**。此刻服务器已能收请求，但函数马上返回、继续往下走。
   - `FileServer::start()` → `RunUntilAskedToQuit()` = **阻塞主线程、让进程一直活着**，直到收到退出信号（如 Ctrl+C）。
   - 关系：`Start()` 拉起的是**后台线程**；若 `main` 直接 return，进程退出、后台线程全被销毁 → 服务器秒死。所以必须用 `RunUntilAskedToQuit()` 把主线程钉住。**一个「点火让它能干活」，一个「守着别让它死」，缺一不可。**
5. **`make_rpc_server` 必须在 `make_reg_object` 之前（顺序不能换）**：
   - `make_rpc_server` 内 `Start()` = 立刻开始监听；`make_reg_object` 内 `registry()` = 立刻注册到 etcd（变得可被发现）。
   - 正确顺序：**先能服务、再宣告存在**（register-after-ready）。若调换 → etcd 里已能发现这个节点、客户端连过来发请求，但服务器还没 `Start()` 监听 → **连接被拒/请求失败**（一个「可被发现但不可用」的窗口）。
   - 下线时相反：**先从注册中心摘除，再停服务**。这是分布式服务的通用时序纪律。

▎面试话术：「每个子服务我都用建造者模式统一装配：gflags 读配置 → 日志初始化 → brpc 建服务器并注入业务实现 → etcd 注册 → 启动。所有子服务是同一套骨架，只是业务实现不同。」

---

## 五、一次请求的完整调用链（含失败路径）

以 **PutSingleFile** 为例：

```cpp
void PutSingleFile(...) {
    brpc::ClosureGuard rpc_guard(done);              // ① RAII：任何路径退出都自动回包
    response->set_request_id(request->request_id()); // ② 回填 request_id（追踪）
    std::string fid = uuid();                        // ③ 服务端生成 id/文件名
    std::string filename = _storage_path + fid;
    bool ret = writeFile(filename, request->file_data().file_content()); // ④ 落盘
    if (ret == false) {                              //    失败：填错误响应 + 打日志 + return
        response->set_success(false);
        response->set_errmsg("...");
        LOG_ERROR("{} 写入文件数据失败！", request->request_id());
        return;                                      //    （guard 析构时自动回包）
    }
    response->set_success(true);                     // ⑤ 成功：回填 file_info
    response->mutable_file_info()->set_file_id(fid);
    response->mutable_file_info()->set_file_size(request->file_data().file_size());
    response->mutable_file_info()->set_file_name(request->file_data().file_name());
}
```

★ **`brpc::ClosureGuard` 的意义**：RAII——不管从哪个 `return` 退出，析构时自动 `done->Run()` 把响应发回。**漏掉回包 = 客户端永久卡死**，用 guard 从根上杜绝。（brpc 异步回包关键，面试常考。）

**失败路径**：写盘失败（磁盘满/无权限）时 **不抛异常、不崩溃**，而是把失败 **作为一个正常的业务响应** 返回。这是微服务健壮性的基本要求——**失败是「响应」不是「崩溃」**。（⚠️ 顺带：代码里这条失败 `errmsg` 有个复制粘贴笔误，写成了「读取文件数据失败」，其实是**写入**失败——答辩能主动指出显得读得细。）

★ **失败「向上传播」到客户端了吗？——同步 vs 异步（补充上面的「失败是响应」）**：
「失败作为响应返回」只在**同步调用文件服务**时，客户端才真收得到：
- **下载文件 / 改头像（同步）**：网关/用户服务同步调 `GetSingleFile`/`PutSingleFile`，失败经 `cntl.Failed()`（传输层）+ `rsp.success()`（业务层）**两级检查**一路返回 → **客户端能看到错误**。
- **发消息里的文件存储（异步）**：文件是在 `message` 服务的 MQ 消费者 `onMessage` 里存的。此时客户端**早已收到「发送成功」**（转发服务同步返回）。这里 `_PutFile` 失败只 `LOG_ERROR + return`，**客户端根本收不到**。
- ⚠️ 更糟：MQ 消费是**无条件 ack**（`cb(...); _channel->ack(...)`），`onMessage` 返回 void，存储成没成对 ack 不可见 → **文件存储失败，消息照样被删、静默丢失、不重试**。
- 结论补一句边界：**只有同步路径的失败会变成响应回到客户端；异步存储路径的失败既不回客户端、还可能丢消息**。（详见 message/MQ 笔记）

**批量 = 单个套循环**：`PutMultiFile`/`GetMultiFile` 就是 for 循环调同样逻辑（课件原话「就是将处理过程循环进行」）。下载对称：取 file_id → 读盘 → 失败回错误 / 成功回 `file_data`。

---

# ── 深挖专栏（本次 Session 重点搞懂的三块）──

## 专栏 A：request_id 全解

**是什么**：一次请求的 **唯一标识（correlation id）**，像快递的「运单号」。

**谁生成？→ ★ 本项目是「客户端生成」，网关只透传（和教科书「网关生成」不同！）**
网关几乎每个 handler 第一步都是把客户端正文反序列化，`request_id` 早已在里面：
```cpp
PhoneVerifyCodeReq req;
req.ParseFromString(request.body);   // 客户端发来的正文里已带 request_id
// 网关不调 uuid() 生成，直接 req.request_id() 用、转发
```
测试客户端也是调用方自己填：`req.set_request_id("1111");`

**网关二次调用时「复制」同一个 id**（fan-out 共享）：网关处理时若要额外查数据，会新建子请求，但 **复制原 id、不生成新 id**：
```cpp
std::shared_ptr<GetUserInfoRsp> _GetUserInfo(const std::string &rid, const std::string &uid) {
    GetUserInfoReq req;
    req.set_request_id(rid);          // 复制传入的 rid（来自 req.request_id()）
    ...
}
```
→ **同一次客户端操作，哪怕在网关扇出成多个下游子调用，也共享同一个 request_id**，才能用一个 id 把整片调用树的日志串起来。**规则：入口处产生一次，后面所有人只传递、只打印、只回填，不修改。**

**用途分级（本项目实际情况）**：

| 用途 | 说明 | 本项目 |
|---|---|---|
| 日志 / 全链路追踪 | 每条日志打 request_id，`grep` 一个 id 还原整条链路 | ✅ 真在用 |
| 异步响应配对 | 见下方「事实澄清」 | ❌ 用不到 |
| 幂等去重 / 性能追踪 / 用户支持定位 | 概念存在 | 见第九节（未实现） |

**★ 事实澄清：为什么「异步响应配对」在本项目用不到？**
异步配对是「在一条多路复用的异步通道上自己搭请求-响应语义」时才需要（如 gRPC streaming、自定义 WS-RPC）。而本项目：**发消息走 HTTP**（一问一答、传输层自带配对，用不着 request_id 认领），**WS 只做服务端单向推送**（不是「响应」，没有 req↔rsp 配对）。所以这条在本项目 **不成立**。（详见专栏 C）

**★ request_id ≠ 业务 id（易混）**：

| id | 标识什么 | 生命周期 | 类比 |
|---|---|---|---|
| request_id | 一次请求/操作 | 请求→响应，结束即弃 | 运单号 |
| message_id / file_id / user_id | 一个业务实体（数据） | 永久存库/存盘 | 商品编号 |

---

## 专栏 B：`map` vs `repeated` 容器选型（从零）

**protobuf 装一批数据的两种容器：**
- `repeated FileDownloadData file_data` = **数组/列表**，按顺序排 `[0,1,2...]`，取值靠 **下标** `file_data(0)`。**只有位置，没有名字。**
- `map<string, FileDownloadData> file_data` = **字典/哈希表**，键值对 `{key: 值}`，取值靠 **key** `file_data["key"]`。**每个元素有名字。**

**下载为什么用 map？** 下载请求 `repeated string file_id_list` ——客户端手里 **本来就攥着一把 file_id**：
```cpp
// 响应是 map<file_id, data>，客户端拿已有的 id 直接查，O(1)，不用遍历
auto map = rsp.file_data();
auto data1 = map[multi_file_id[0]];
```
若用 `repeated`，客户端得写循环挨个 `if (file_data(i).file_id() == 想要的id)` 比对（O(n²)），还不能靠下标（顺序可能变/跳过失败项）。**既然请求方拿着 key 还要用 key 对应数据，服务端就直接返回 key→数据 的 map。**

**上传为什么用 `repeated`？** 场景相反——上传时 **file_id 还没生成**（服务端存完才 `uuid()`），客户端手里 **没有任何 key**，只有「第 0 个、第 1 个」的顺序。服务端就按顺序返回数组，客户端靠下标对应：
```cpp
for (int i = 0; i < rsp.file_info_size(); i++)
    multi_file_id.push_back(rsp.file_info(i).file_id());  // 按顺序收下新 id
```

★ **一句话原则**：看「客户端拿到这批数据时，手里有没有一个现成的 key 去索引它们」——**有 → map（下载）；没有 → repeated（上传）**。

---

## 专栏 C：HTTP + WebSocket 混合架构

**★ 发消息走 HTTP，不是 WS。** 网关路由：`_http_server.Post(NEW_MESSAGE, ...NewMessage...)`。
`NewMessage` 是 HTTP handler，解析 HTTP 正文，最后 **同步** 把 `NewMessageRsp` 通过这条 HTTP 连接返回给发送方。

**WebSocket 在本项目只干两件事，都不是「发消息」：**
1. **连接建立时，客户端→服务端，一次性身份绑定**（`onMessage`）：客户端连上 WS 后发的第一条是 `ClientAuthenticationReq`（带 `session_id`），网关查出 uid 后 `_connections->insert(conn, uid, ssid)`——记下「这条长连接属于哪个用户」。
2. **服务端→客户端，单向推送**：`NewMessage` 里算出接收方后，遍历接收方、找他们的 WS 连接、`conn->send(notify...)` 把 `NotifyMessage` 推过去。**发送方自己不推**（`if (notify_uid == *uid) continue;`）。

**完整链路：**
```
                              ┌── HTTP 响应 ──► 发送方（同步告诉他「发送成功」）  ← 发送方 ack 走这里
发送方 ──HTTP POST /new_message──► 网关 NewMessage ──RPC──► transmite（算出接收方）
                              │
                              └── WS 推 NotifyMessage ──► 接收方们（含 message_id 等业务数据） ← 别人收消息走这里
```

★ **为什么发消息用 HTTP、推送用 WS？**
- 发消息是客户端 **主动发起、要立刻拿结果** → HTTP 请求-响应最自然。
- 「别人给你发了消息」是服务端 **主动找你**、客户端事先不知何时来 → HTTP 做不到服务端主动推，必须靠 WS 长连接。
- 这是 **HTTP（客户端拉/请求响应）+ WebSocket（服务端推）** 混合架构的经典分工。

---

## 六、面试高频题（汇总）

- **Q：语音识别服务为什么能水平扩展、文件服务不行？** 语音无状态纯计算；文件有状态、存本地磁盘，多实例下 A 存的 B 读不到（见第九节）。
- **Q：为什么封装 file_id 由服务端生成？** 防目录穿越（UUID 不含 `/`、`..`）+ 防撞名；原始文件名单独存消息里。
- **Q：ClosureGuard 是干嘛的？** RAII 保证任何退出路径都回包，杜绝漏回包导致客户端卡死。
- **Q：批量接口和单个接口关系？** 批量=单个套循环，用于一次拉一批（如头像列表），省 RTT。
- **Q：request_id 除了日志还有什么用？** 概念上还能做幂等键、性能追踪；本项目目前主要用于日志追踪。
- **Q：发消息为什么用 HTTP、推送用 WS？** 客户端主动拉→HTTP；服务端主动推→WS。
- **Q：下载响应为什么用 map？** 请求方带着 file_id，map 能 O(1) 按 id 取，免遍历。
- **Q：`brpc::Server::Start()` 和 `FileServer::start()` 有何不同？** 前者开始监听 + 拉后台线程后**立即返回**；后者 `RunUntilAskedToQuit()` **阻塞主线程保活**，否则 main 一 return 进程就退、服务器秒死。
- **Q：为什么 `make_rpc_server` 要在 `make_reg_object` 之前？** 先监听再注册（register-after-ready）；反了会有「etcd 能发现但端口没监听 → 请求被拒」的窗口。

---

## 七、组装/启动骨架速记（所有微服务通用）

```
gflags(配置) → spdlog(日志) → Builder{ brpc(服务器)+业务Impl(DI) → etcd(注册) → build(校验) } → start()
```
后续 user/message/friend 服务都是这个骨架，只换 **②proto 契约** 和 **③数据模型**。

---

## 八、本次 Session 我问过的问题（复盘）

1. **上传为什么回传 file_id、不让客户端指定？** → 命名权在服务端：防目录穿越 + 防撞名；原始名存消息（专栏思路见 ②-3）。
2. **request_id 什么时候生成、什么时候用？** → 本项目由 **客户端生成**、网关透传；用于日志追踪（专栏 A）。
3. **request_id 只为日志吗？** → 还有异步配对/幂等/追踪等概念，但本项目实际主要用于日志（专栏 A + 第九节）。
4. **客户端发消息不是 HTTP 吗？WS 是转发才用？** → 对，我修正了：发消息 HTTP、WS 只做身份绑定 + 服务端推送（专栏 C）。
5. **map vs repeated 为什么这么选？** → 请求方有没有现成 key：下载有→map，上传没有→repeated（专栏 B）。

**（第二次 session 补充问的问题）**
6. **两个 `start`（`Start()` vs `RunUntilAskedToQuit()`）分别干嘛？** → 一个点火即返回、一个阻塞保活（§4）。
7. **`make_rpc_server` 和 `make_reg_object` 能调换吗？** → 不能，先监听后注册（§4）。
8. **文件读写失败会一路传到客户端吗？** → 同步路径会；异步存储路径不会，还可能因 MQ 无条件 ack 丢消息（§5 + message/MQ 笔记）。

---

## 九、项目未实现 / 改进方向（★ 与上面「已实现」内容严格分开）

> 以下均为 **本项目当前代码没有实现** 的点，仅作概念了解与面试「主动加分」用，不要和前面的真实实现混淆。

| 缺口 | 问题 | 改进方向（仅方向，未落地） |
|---|---|---|
| **幂等 / 去重** | 客户端超时重试会重复存文件（每次都 `uuid()` 无脑写盘），写操作可能重复执行 | 用 request_id 当幂等键：处理前查 Redis「这个 id 处理过没」，处理过直接返回上次结果 |
| **单机存储不可水平扩展** | 文件存本地 `./data/`，实例 A 存的文件请求打到实例 B 读不到 | 换 **共享存储(NFS/分布式文件系统)** 或 **对象存储(OSS/S3)**，或上传下载走同一实例(sticky) |
| **批量无事务** | 批量上传中途某个失败就整体 return，但 **已写入磁盘的文件不回滚** → 产生孤儿文件 | 失败时清理已写入文件；或改成「部分成功」语义逐个返回结果 |
| **无大小限制 / 去重 / 断点续传** | 大文件、重复文件、断网续传都没处理 | 加大小上限；内容哈希去重（相同内容复用一份）；分片 + 断点续传 |

▎面试话术（把缺口变亮点）：「这个实现是单机磁盘存储、无幂等、批量无事务的教学版。生产化我会：引入对象存储解决水平扩展；用 request_id 做幂等防重试；批量失败时清理孤儿文件；再加文件大小限制和内容哈希去重。」

---

## 十、小结自测

- [ ] 文件服务的职责边界是什么？它「不」负责什么？
- [ ] 为什么消息里只存 file_id、不存文件本体？
- [ ] file_id 为什么必须服务端生成？防的是哪两个问题？原始文件名去哪了？
- [ ] file_content 为什么用 bytes 不用 string？
- [ ] file_id 为什么用 UUID 不用自增主键（说 3 点）？
- [ ] 文件为什么落盘不进 DB？
- [ ] Builder + 依赖注入分别解决什么问题？
- [ ] ClosureGuard 的作用？漏回包会怎样？
- [ ] request_id 在本项目谁生成、用来干嘛？异步配对为什么用不到？
- [ ] 下载用 map、上传用 repeated 的判断依据是什么？
- [ ] 发消息为什么用 HTTP、推送为什么用 WS？
- [ ] 说 3 个本项目未实现、可改进的点。
