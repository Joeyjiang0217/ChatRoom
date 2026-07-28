# 18. SpeechRecognitionServer(语音识别微服务)

> **这是项目里第一个「依赖外部付费 API」的服务。**
> 12 号 FileServer 教的是「怎么把一个服务做好」——存储布局、id 生成、原子回滚,全是**我自己能控制**的东西。
> 这一篇教的是「**怎么跟一个我控制不了的东西打交道**」——配额、计费、超时、失败分类、厂商抽象。
> 骨架仍是五角度,但每个角度的重心都变了;真正的新知识集中在**深挖专栏 A/B/C/D**,而且那四块**换任何一家公司、任何一个系统都用得上**。
>
> 关联:[12-fileserver](12-fileserver.md)(有状态服务的对照组) · [18-speech-diff](microservices/18-speech-diff.md)(我的实现 vs 原版)

---

## 零、一句话定位 + 心智图

> **把「调用外部付费 API」这件事,收口成一个无状态服务。**

它是全项目**唯一出公网**的服务,也是唯一一个**能力上限不由自己的机器决定**的服务。

| 维度 | FileServer(12) | **SpeechServer(本篇)** |
|---|---|---|
| 状态 | 有(磁盘) | **无** |
| 能力上限由谁定 | 我的磁盘 | **上游配额**(并发 5 / 日 5 万 / 单次 60s) |
| 失败性质 | 多为终态(文件不存在就是不存在) | **一半可重试、一半不可重试** |
| 重试代价 | 一次磁盘 IO | **一次钱** |
| 扩容 | 加磁盘 / 分片 | 起进程就行,**但加了也没用**(配额封顶) |
| 单次阻塞时长 | 毫秒级 | **1~2 秒**(差 2~3 个数量级) |

★ **最后两行是这个服务的灵魂**:它是全项目唯一一个「**水平扩展解决不了问题**」的服务,也是唯一一个把线程模型问题暴露出来的服务。

---

## 一、职责与边界

**负责**:`语音 bytes → 文字 string`。就这一件事。
**不负责**:存语音(FileServer)、鉴权(Gateway 查 Redis session)、把结果写回消息(客户端自己决定)。

### 1.1 为什么值得单独拆成一个服务(四条,从弱到强)

| 理由 | 强度 |
|---|---|
| 故障隔离:百度挂了只影响转文字,不影响收发消息 | 弱 |
| 独立部署:**唯一需要出公网**的服务,防火墙只对它开一个口 | 中 |
| 密钥收口:全系统只有这一个进程持有第三方密钥,泄露面最小 | 中 |
| ★ **配额收口**:配额是**全局资源**,而网关有 N 个实例 —— 让每个网关自己调,**根本没有地方能装限流器** | **强** |

> 前三条是「**拆了更好**」,第四条是「**不拆就做不到**」。

▎**面试话术**:「这个服务的拆分理由跟别的服务不一样。别的服务按**业务边界**拆,它按**资源边界**拆——上游给的是一份全局配额,而全局配额只有在单一收口点才能被正确限流。所以哪怕它的业务逻辑只有三行,也必须是独立服务。」

### 1.2 拓扑(已 grep 全仓验证)

```
客户端 ──HTTP POST /service/speech/recognition──▶ Gateway
                                                    │ Redis: session_id → uid
                                                    ▼ brpc(RR 负载均衡)
                                              SpeechServer :10001
                                                    ▼ HTTPS(出公网)
                                              百度 vop.baidu.com
```

- **只有 Gateway 调它**([gateway_server.hpp:1260](../server/gateway/source/gateway_server.hpp#L1260)),message / transmite **完全不调**。
- 它**只调百度**,不碰 MySQL / Redis / ES / MQ / 任何内部服务。
- 端口:speech `10001` / file `10002` / user `10003` / transmite `10004` / message `10005` / friend `10006`。

### 1.3 ★ 最容易搞混的一点:语音消息本体不归它管

**发一条语音消息**和**点「转文字」**是**两条完全独立、时间上也不相关**的链路。

**链路 A —— 发语音消息(全程不碰 speech 服务)**

```
客户端录音
 └─ NewMessageReq{ SpeechMessageInfo{ file_contents } }   ← file_id 客户端不填
     └─ Gateway 鉴权
         └─ Transmite:调 user 服务补 sender → 生成 message_id/timestamp
                      → 查会话成员表 → publish 到 MQ  ← ★ 发 MQ 的是 transmite,不是 gateway
                      → 返回 {message, target_id_list} 给 Gateway
             ├─ Gateway 通过 WebSocket 把消息(含完整音频)推给在线成员
             └─ Message 服务从 MQ 消费:
                  ├─ _PutFile("", file_contents, size, file_id)   ← 上传给 FileServer
                  └─ MySQL 只存元信息:file_id / 类型 / 时间 / 发送者
```

**链路 B —— 点「转文字」(独立的一次性调用)**

```
客户端把音频二进制再传一遍 → Gateway → SpeechServer → 百度 → 文字 → 就地显示
                                        ✗ 不落库  ✗ 不进消息  ✗ 不通知任何人
```

**硬证据**:[server/odb/message.hxx](../server/odb/message.hxx) 的 Message 表字段只有
`message_id / session_id / user_id / message_type / create_time / content / file_id / file_name / file_size`
—— **没有任何字段能存识别出来的文字**(`content` 只在 STRING 类型时被填)。

### 1.4 由此产生的三个后果

| 后果 | 说明 |
|---|---|
| **重复扣费** | 一个 10 人群,同一条语音每人点一次 = **10 次调用**。估额度要按**点击次数**算,不是消息条数 |
| **历史语音会「过期」** | 音频在 FileServer 里能躺三年,但转文字依赖「百度当时可用 + 额度还有」。明年点老语音可能就转不了 |
| **结果不一致** | 文字没存,不同人不同时间转同一段音频**可能拿到不同的字**(模型会升级),而且**查不到任何记录** |

**但这个设计并不傻**:如果发送时统一识别,100% 的语音都要付费,而真正点转文字的可能只有 5% —— **浪费 20 倍**;而且会把一个外部依赖塞进发消息的核心链路。

▎**面试话术**:「转文字在这个系统里是**按需触发的旁路操作**,不在发消息的主链路上。这是个刻意的成本决策——代价是同一段音频可能被重复识别,换来的是主链路的简单和可用性。」

---

## 二、接口契约(proto)

原版只有一个 RPC、四个字段([server/proto/speech.proto](../server/proto/speech.proto)):

```protobuf
message SpeechRecognitionReq {
    string request_id = 1;
    bytes  speech_content = 2;
    optional string user_id = 3;      // 网关填,服务端没人用 ← 原版的浪费
    optional string session_id = 4;
}
```

### 2.1 每个决策的「为什么」

| 决策 | 理由 |
|---|---|
| `bytes` 而不是 `string` | protobuf 会对 `string` 做 UTF-8 校验,音频是任意二进制 —— 用 `string` 要么校验失败要么损坏数据 |
| `request_id` | 这里比别处更重要:要串起**内部日志 + 百度返回的 `sn`**。报障时百度只认 `sn`,用户只认 `request_id`,**两者必须出现在同一行日志里** |
| `user_id` 原版没人用 | ★ 我要把它填进百度的 `cuid`(文档:用户唯一标识,用于 UV 统计)。SDK 现在填的是 `getAk()` —— **你的 API Key** |
| **没有批量接口** | file 的批量是为了省 RTT(50 个头像 50 次往返太贵);而这里单次识别 1~2 秒,RTT 可忽略,**批量还会独占整份配额并放大超时** |

▎**面试话术(批量)**:「批量接口的收益是省 RTT,成本是放大超时和阻塞。当**单次处理耗时远大于 RTT** 时,批量就是纯亏。」

### 2.2 ★ 原版缺、必须补的四样

| 补什么 | 硬理由 |
|---|---|
| `sample_rate` | 60 秒是**时长**限制不是字节限制。16k×16bit×单声道 = 32KB/s → 60s ≈ **1.92MB**;8k 的 60s 只有 0.96MB。**不知道 rate 就算不出时长** |
| `format` | 只允许 pcm/wav。压缩格式(amr/m4a)**算不出时长**,而且百度侧还要转码更慢 —— 契约里显式拒绝 |
| `language` | `dev_pid` 决定语种(1537 普通话 / 1737 英语 / 1637 粤语 / 1837 四川话)。不加这个字段,服务**永远只能识别中文** |
| `enum SpeechErrorCode` | **客户端要靠它决定该不该重试**,而重试在这里等于花钱。见 §5.2 |

### 2.3 ★★ 判据:领域概念 vs 厂商编码

`sample_rate` 用**裸整数**,`language` 用**自定义枚举**,处理方式相反,判断标准只有一条:

> **换厂商时,这个字段本身需要改吗?**

| 字段 | 换成 AWS / Google | 结论 |
|---|---|---|
| `dev_pid = 1537` | 对方**根本没有这个概念** → 契约作废 | ❌ **强耦合,拒绝放进 proto** |
| `language = LANG_MANDARIN` | AWS 叫 `LanguageCode="zh-CN"`,Google 叫 `languageCode` —— 每家都要,只改**映射表** | ✅ 不耦合 |
| `sample_rate = 16000` | 采样率是**客观物理事实**,不属于任何厂商 | ✅ 不耦合;用枚举反而把取值集合焊死 |

★ 反过来说:**不加这些字段才是更严重的耦合。** 原版把 `"pcm", 16000` 硬编码在 wrapper 里,等于把「只能处理 16k pcm」这个**百度当时的约束**冻结进了实现,客户端连「我这段是 8k」都表达不了。**契约里没有的信息,再灵活的抽象层也变不出来。**

⚠️ 但有一种更隐蔽的耦合是**取值集合耦合**:我的 `AudioFormat` 只允许 PCM/WAV,这个限制确实来自百度。处理办法:枚举**加值是向后兼容的**,以后可扩展;而**「60 秒」这个数值放 gflag,不进契约** —— 契约只表达「有上限」(错误码 `AUDIO_TOO_LONG`)。

> **三层各归各位**:领域概念放契约、厂商编码放映射表、**具体数值放配置**。

### 2.4 proto3 的 presence 坑

本机 `libprotoc 3.12.4`,proto3 的 `optional` 是**实验特性**,需要 `--experimental_allow_proto3_optional`(老师的 CMakeLists 就被迫带着它),而 `myim/CMakeLists.txt` 没有这个 flag。

所以标量字段**分不清「没设置」和「值是 0」**。判断要不要额外拿回 presence:

> **这个字段的零值本身,是不是一个有意义的合法值?**

- `errmsg` / `recognition_result`:空串就是「没有」,零值无歧义 → 不需要
- `sample_rate`:**采样率 0 = 每秒采样 0 次,物理上无意义** → 零值天然可当哨兵(约定 `0` 视为 16000)
- 枚举的 **0 号值必须是最常用的那个**(`AUDIO_PCM` / `LANG_MANDARIN`),**不能定义成 UNKNOWN** —— 否则老客户端一升级全挂

(补充:message 类型的字段在 proto3 里**天生就有 `has_xxx()`**,不需要 `optional`。证据:[myim/file/test/file_client.cc:254](../myim/file/test/file_client.cc#L254) 用了 `rsp.has_file_data()`,而 `file.proto` 里一个 `optional` 都没有。)

---

## 三、数据模型:**没有数据**,而这正是要讲的

### 3.1 判断无状态的三条自检

| 问题 | SpeechServer | FileServer |
|---|---|---|
| 同一请求打给任意实例结果相同? | 相同 | **不同**(文件只在写它的那台机器上) |
| 进程重启后还能给出同样结果? | 能 | **不能** |
| 有需要「恢复」的东西吗? | 没有 | **有**(批量中途崩溃的孤儿文件) |

### 3.2 「没有数据」一次消掉了六个问题

| 环节 | Speech:因为没数据…… | FileServer:有数据就得…… |
|---|---|---|
| 无 schema | 没有表、没有目录约定 | `data/xx/yy/<uuid>` 的分片布局就是一种 schema |
| 无迁移 | 改字段不影响历史数据 | 改分片规则要搬所有老文件 |
| 实例等价 | 任意实例处理任意请求 | 请求必须路由到**存了那个文件的**实例 |
| 崩溃不用恢复 | 丢的只有在途请求 | 要回滚,否则留孤儿 |
| 扩容只起进程 | 起一个立刻分流量 | 新实例是**空的** |
| 健康检查=进程活着 | etcd 租约续约即健康 | 磁盘满/只读时进程还活着,但已不能服务 |

最后一行在自己的代码里就写着 —— [myim/common/etcd.hpp:26-30](../myim/common/etcd.hpp#L26-L30):`a lease doubles as a health check`。

### 3.3 ★ 但「无状态」有三个例外,而例外正好是雷区

**例外一:SDK 内部的 token 缓存** —— 唯一的真状态,而且有三个 bug(→ 深挖 B)。它让「实例完全等价」打折:**刚启动的实例第一个请求要多花一次换 token 的往返**,产生冷启动抖动。

**例外二:配额是「看不见的全局状态」** —— 它不在你的进程里,却决定你的行为。所以「无状态 → 随便扩容」这条链在这里**断了**:

| 实例数 | 全局在途上限(每实例闸门 4) | 结果 |
|---|---|---|
| 1 | 4 | ✅ < 5 |
| **2** | **8** | ❌ 撞 3304,**比单实例更糟** |

扩容不只是「没用」,而是**有害**:两个「各自守规矩」的进程合起来违规了。

四个解法:

| 方案 | 代价 |
|---|---|
| ✅ 静态分配(每实例 ⌊配额/N⌋,做成 gflag) | 扩容要改配置;N > 配额时有实例分不到 |
| 分布式限流(Redis 令牌桶) | ★ 给一个**刻意零依赖**的服务加了 Redis 依赖 |
| 只跑单实例 | 没有冗余 —— 但转文字是旁路功能,这个取舍可接受 |
| 花钱提配额 | 真实工程的第一选择 |

**例外三:无状态 ≠ 无副作用。** 每次调用都扣一次额度 = 花钱。所以「重试」在这里不是性能问题,是**账单问题**;「幂等」也不是数据一致性问题,是账单问题。

▎**面试话术**:「无状态通常意味着可以随便水平扩容,但这个服务是反例:它的并发上限来自上游配额,而配额是全局的。我在单进程里加信号量是对的,可一旦扩到两个实例,两个各自守规矩的进程合起来就违规了。**本质是:状态不在你的进程里,不等于你不用管它。**」

### 3.4 健康检查其实也不够(而且探针收费)

进程活着但**百度不可达 / 额度耗尽** → 它已经不能服务了,而 etcd 里还显示健康,流量继续打进来。
但**不能主动探测** —— 探一次就烧一次额度。

> ★ 只能做**被动健康检查**:统计最近 N 次真实调用的成功率,连续失败超阈值就主动摘除自己 / 快速失败。
> **因为探针本身收费,所以只能用真实流量当探针。**

### 3.5 要不要缓存识别结果

| 方案 | 结论 |
|---|---|
| 进程内缓存 | ❌ 多实例下命中率被 N 分之一稀释;键要算整段音频哈希(得读完几 MB 才拿到键) |
| Redis 缓存 | ❌ 又给零依赖服务加依赖 |
| ✅ **存进 `message` 表,按 `file_id` 索引** | `file_id` 是天然的键,**不用算哈希**、永久有效、所有实例共享 —— 但需要改 schema,属于**改进方向**(见 §8) |

---

## 四、组装与启动

Builder 三步([speech_server.cc:26-31](../server/speech/source/speech_server.cc#L26-L31)),和 FileServer 完全同构,只是把「存储目录」换成了「ASR 客户端」:

```cpp
ssb.make_asr_object(app_id, api_key, secret_key);   // 1. 造能力
ssb.make_rpc_server(port, timeout, threads);        // 2. 起服务
ssb.make_reg_object(registry, name, access_host);   // 3. 注册 ← 必须最后
```

★ **顺序不能乱**:注册一完成,etcd 里就有你了,负载均衡立刻把流量打过来。先注册再起服务,中间窗口期的请求全是连接失败。`make_rpc_server` 里那几个 `if (!_asr_client) abort()` 就是在守这条不变量 —— **半成品宁可崩,也不能上线**。

**依赖注入在这个服务里价值被放大**:`SpeechServiceImpl` 只持有 `ASRClient::ptr`,不认识 `aip::Speech`。只要把它换成**抽象接口**,注入 Fake,这个服务就能**在没有网络、没有账号、不花钱的情况下跑完整测试矩阵**。原版是具体类,做不到。

### ★ 我要在这一层加的四件事

| 加什么 | 为什么 |
|---|---|
| `curl_global_init(CURL_GLOBAL_ALL)` 在 `main` 里 | SDK 全程没调过(已 grep)。**libcurl 7.81 的全局初始化不是线程安全的**,而 `curl_easy_init` 会隐式调用它 —— 9 个 worker 的首批并发正好踩竞态 |
| 启动时**串行预热 token** | 避开首次并发同时写 `access_token` 的数据竞争;顺带消除冷启动抖动;**并把「密钥配错」提前到启动时暴露**(fail-fast) |
| **并发闸门**(信号量 + 令牌桶) | 见深挖 D |
| 密钥从 secret 文件 / 环境变量读 | 原版硬编码在 [speech_server.cc:17-19](../server/speech/source/speech_server.cc#L17-L19) 且写进 conf,**双份进 git** |

★ 预热**不花钱**的关键:`getAccessToken()` 打的是 OAuth 接口,**不是识别接口**,不消耗识别次数。而它是 `protected`,所以**必须继承**才能调 —— 这是「为什么选继承而不是组合」的直接理由。

---

## 五、一次请求的完整调用链

### 5.1 Happy path(括号是耗时量级)

1. 客户端 POST 语音到网关(几十 ms)
2. 网关 `ParseFromString` → Redis 查 `session_id → uid` → 回填 `user_id`(<1ms)
3. 网关 RR 选一个 speech 节点(<1ms)
4. brpc 调用过网(<1ms,内网)
5. `SpeechServiceImpl` 取出 `speech_content`
6. `recognize` → base64(**数据涨 1/3**)→ 组 JSON → HTTPS 打百度(**1~2 秒,全程同步阻塞**)
7. 解析 `err_no` / `result[0]`
8. 回填响应,`ClosureGuard` 析构自动 `done->Run()`

★ **整条链路 99% 的时间花在第 6 步,而且是同步阻塞的。** 深挖 A 的全部内容由此推出。

### 5.2 失败路径(重点)+ 上游错误码映射

| err_no | 含义 | 我的分类 | 重试? |
|---|---|---|---|
| 3300 / 3309 / 3311 / 3312 / 3316 | 参数不对 / 格式转换失败 / 采样率非法 / 格式不支持 | `INVALID_AUDIO` | ❌ |
| 3301 | 音频质量过差 | `INVALID_AUDIO` | ❌ |
| **3302** | **token 校验失败** | **触发强制刷新** | ✅ 刷新后重试 **1 次** |
| 3303 / 3313 / 3315 | 后端拥塞 / 解析超时 / 处理超时 | `UPSTREAM_ERROR` | ✅ 退避 |
| **3304** | **并发超限** | `UPSTREAM_RATE_LIMITED` | ✅ 退避 |
| **3305** | **日请求量超限** | `QUOTA_EXHAUSTED` | ❌ **重试有害** |
| 3307 | 识别后端错误 | `UPSTREAM_ERROR` | ✅ 一次 |
| 3308 / 3310 | 音频超 60 秒 / 文件过大 | `AUDIO_TOO_LONG` / `AUDIO_TOO_LARGE` | ❌ |
| 3314 | 音频过短 | `AUDIO_TOO_SHORT` | ❌ |
| 2000 | data empty | `INVALID_AUDIO` | ❌ |
| `err_no=0` 但 `result` 为空 | 纯静音 | `NO_SPEECH_DETECTED` | ❌ 原版这里返回**一句空的失败原因** |
| 超时 | **未知** | `UPSTREAM_TIMEOUT` | ⚠️ 谨慎,可能已扣费 |

来源:[错误码汇总 · 百度语音技术](https://cloud.baidu.com/doc/SPEECH/s/Zlbxew2qk)

### 5.3 ★★ 失败其实有三种状态,不是两种

> **成功 / 明确失败 / 不确定** —— 大部分人只设计了前两种。

超时属于第三种:请求可能没到、可能正在处理、也可能处理完了只是回包丢了。

所以**不按「错误严不严重」分类,而按「上游是否可能已经产生副作用」分类**:

- 鉴权失败(3302):上游**肯定没执行** → 安全重试
- 参数非法:肯定没执行,但重试也没用 → 直接失败
- 限流被拒(3304):没执行 → 退避可重试
- **额度耗尽(3305)**:重试**纯属浪费**
- **超时:未知** → 副作用是花钱 → **不自动重试**,交给用户,日志标记「可能已计费」

★ 本地校验(时长/格式/大小/采样率)能挡掉 3300/3308/3310/3311/3312 —— **百度虽然也会校验,但一次非法请求要跨公网往返一次、占掉额度里的一次**。这是「为什么要在调用方重复上游的校验」的标准答案。

▎**面试话术**:「3304 和 3305 都叫『超限』,重试策略却完全相反。这就是为什么 `bool success + string errmsg` 在依赖外部付费 API 时不够用:客户端从一句人类可读的错误信息里,**没法做出正确的机器决策**。」

---

---

# ── 深挖专栏 ──

## 专栏 A:`rpc_threads=1` 是个安慰剂(源码 + 实测)

### A.1 实测

写一个最小程序,`opt.num_threads = 1` 启动 brpc,然后遍历 `/proc/self/task`:

```
>>> options.num_threads after Start = 1
[after Server::Start] total=12
    brpc_wkr:0-0 ~ brpc_wkr:0-8   ← 9 个
    brpc_timer   x1               ← 辅助线程,不是 worker
    bvar_sampler x1
```

**配置写 1,实际跑 9 个。**

### A.2 源码链条(五步)

| 步 | 位置 | 内容 |
|---|---|---|
| 1 | `bthread.cpp:47` | `DEFINE_int32(bthread_concurrency, 8 + BTHREAD_EPOLL_THREAD_NUM, ...)` |
| 2 | `bthread/types.h:150` | `BTHREAD_EPOLL_THREAD_NUM = 1` → **默认 9** |
| 3 | `bthread.cpp:113-116` | `get_or_new_task_control()` 用这个值建线程池 |
| 4 | `server.cpp:1066-1067` | 你的 `1` 先被抬到 `BTHREAD_MIN_CONCURRENCY = 3+1 = 4` |
| 5 | `bthread.cpp:498-510` | `bthread_setconcurrency_by_tag(4)`:`add = 4-9 < 0` → WARNING + `EPERM`,**什么都不做** |

★ 更糟的是:`Server::Start` 改的是**自己内部的 `_options` 副本**,你传进去的对象原封不动;`setconcurrency` 的返回值也被**直接丢弃**。**所以这个配置项失效,从外部完全观察不到。**

### A.3 怎么才能真的调小?

```
实际 worker 数 = max( FLAGS_bthread_concurrency, max(num_threads, 4) )
```

- `-bthread_concurrency=4` → 实测生效,4 个
- `-bthread_concurrency=1` → **被 validator 拒绝**,进程起不来(硬下限 4)

### A.4 但**不该**去砍 worker 数(三个理由)

1. **worker 是进程全局的**,brpc 的 socket 读写、内建服务、其他 RPC 都跑在上面。砍到 4 个再被 4 个慢 curl 占满 → 整个进程对外无响应。而 **etcd 租约跑在 etcd-cpp-apiv3 自己的线程上,不受影响** → **etcd 里你还「健康」,流量继续打进来,但你已经全卡死了**。
2. **用错工具**:想限制的是「同时打给上游的请求数」= 外部资源并发,该用**信号量闸门**;线程池大小是**本机 CPU 资源**的配置。
3. 线程数该按 CPU 核数和阻塞比例定,不是按上游配额定。

### A.5 对 FileServer 同样适用(但被 SSD 掩盖了)

FileServer 也是 9 个 worker,`rpc_threads=1` 同样失效。影响小得多,因为**本地磁盘是毫秒级,差 2~3 个数量级**。但有两个真问题:

- **峰值内存要 ×9**:文件是整个读进内存的,9 × 单请求大小
- **批量是串行的**:一个 50 文件的批量请求会**独占一个 worker 直到全部处理完**

> ★ FileServer 没暴露问题**不是因为设计更好,是因为本地 SSD 快了三个数量级**。换成网络盘会立刻退化成同样的队头阻塞。

▎**面试话术**:「同步阻塞 + 固定线程池,风险和『单次阻塞多久』成正比。两个服务代码结构几乎一样,但一个阻塞几毫秒、一个两秒,所以同一套线程模型在前者无感,在后者致命。**判断一个服务要不要担心线程模型,我看的不是代码,是它单次请求里最长的那段阻塞。**」

---

## 专栏 B:第三方 SDK 的 token 缓存有三个 bug

### B.0 先搞清 access_token 是什么

`api_key + secret_key` 是**长期凭证**,不直接发;先用它们换一张**短期通行证**(OAuth2 client_credentials),之后的请求只带 token。好处:长期密钥只上网一次、token 可被吊销、有效期可控。**所以缓存 token 是对的,问题在「怎么让缓存失效」。**

### B.1 三个 bug([base.h:44-82](../server/third/include/aip-cpp-sdk/base/base.h#L44-L82))

```cpp
std::string getAccessToken() {
    time_t now = time(NULL);
    if (!access_token.empty()) { return this->access_token; }              // ①
    if (now < this->_expired_time - 60*60*24) { return this->access_token; } // ②
    ... 重新获取 ...
}
```

| bug | 说明 |
|---|---|
| **① 过期检查是死代码** | 第 ① 行抢在前面,拿到过一次 token 后第 ② 行**永远执行不到** → **进程内 token 永不刷新** |
| **② `_expired_time` 从未初始化** | 构造函数([base.h:97-107](../server/third/include/aip-cpp-sdk/base/base.h#L97-L107))初始化了 `_app_id/_is_bce/_has_decide_type/ak/sk`,**唯独漏了它** → 第 ② 行读未初始化内存,**UB** |
| **③ 全程无锁** | 第 78 行写 `access_token` 这个 `std::string`,其他 worker 同时在第 ①/② 行读 → **数据竞争**,9 个 worker 首批并发正好命中 |

### B.2 ★ bug ① 为什么最贵

> 服务上线跑得好好的,**一个月后某天所有转文字同时开始失败**,重启就好。

1. **测试期绝对发现不了**(跑 5 分钟 token 好好的)
2. **有个错误的「疗法」**:重启就好 → 归因成「内存泄漏,加定时重启」→ 真根因永远没人查
3. 在**最坏的时机**发作:不是发布日,是一个月后的随机某天

bug ② 的现场表现则是「**第一次调用偶发失败,重试就好**」—— 因为残留字节若恰好是个大正数,会 return 一个空 token,而失败后 `access_token` 仍是空的,下次又会重新走换 token 流程。

▎顺带的 C++ 观点:「这就是我给所有 POD 成员写**默认成员初始化器**(`int _expired_time = 0;`)的原因——它让『忘了写进初始化列表』从 UB 降级成确定行为。」

### B.3 修法:不改一行第三方代码

SDK 的访问权限决定了做法:`getAccessToken()` 是 **protected**、`access_token` 是 **public**、`request_asr()` 是 **public**、还有 `setSocketTimeoutInMillis()`。所以**继承**就够了:

```cpp
// Private inheritance: "implemented in terms of" aip::Speech. Gives access to the
// protected getAccessToken() while keeping the vendor API out of our interface, and
// rules out deletion through a base pointer (the base has no virtual destructor).
class BaiduAsrClient : public IAsrClient, private aip::Speech {
public:
    bool WarmUp() { return !Token().empty(); }          // startup, single-threaded

    std::string Recognize(const AsrRequest &req, AsrError *err) override {
        std::string tok = Token();
        Json::Value r = Call(req, tok);
        if (ErrNo(r) == 3302) {                          // upstream says token is stale
            if (Refresh(tok)) r = Call(req, Token());    // retry EXACTLY once
        }
        return Parse(r, err);
    }
private:
    // Returns a COPY under the lock, so the HTTP call never reads the shared string.
    std::string Token() { std::lock_guard<std::mutex> lk(_mu); return getAccessToken(); }

    // Single-flight: if another thread already replaced the token while we waited
    // for the lock, don't fetch a second one.
    bool Refresh(const std::string &stale) {
        std::lock_guard<std::mutex> lk(_mu);
        if (access_token != stale) return true;
        access_token.clear();                            // forces the SDK to re-fetch
        return !getAccessToken().empty();
    }
    std::mutex _mu;
};
```

| bug | 修法 |
|---|---|
| ① 永不刷新 | **3302 → 清空 token → 刷新 → 重试一次** |
| ② 未初始化 | 预热立刻填满 `access_token`,让第 ② 行**永远走不到** |
| ③ 数据竞争 | 预热(写移到单线程)+ 包装层 mutex + `Token()` 返回**拷贝** |

三个细节:**private 继承**(拿到 protected、不泄漏厂商 API、杜绝基类指针 delete)、**返回拷贝**(HTTP 调用期间不共享 string)、**single-flight**(9 个 worker 可能同时收到 3302,double-checked locking 保证只刷新一次)。

⚠️ **重试严格只有一次**。第二次还 3302 → 密钥本身错了,立刻失败 + 告警,否则是无限刷新循环。

### B.4 灵魂:用上游反馈代替本地猜测

按「本地时间判断」刷新,你要处理 `expires_in`、时钟漂移、提前量、以及**控制台重置密钥导致的提前吊销** —— 全是**猜**。而 **3302 是事实**。

> **乐观执行 + 从错误中恢复 > 悲观预判。**
> 同类:HTTP 401 → 刷新凭证重试;数据库乐观锁;etcd 的 CAS。

▎**面试话术**:「引入第三方 SDK 时,我默认它的状态管理不可信,所以把它包在一个我能控制生命周期和并发的适配层里。具体收获有两个:一是它的 token 过期分支是死代码,这种 bug 测试期发现不了、只会在上线一个月后爆发,而且『重启就好』会掩盖根因;二是我没去猜 token 什么时候过期,而是**拿上游返回的 3302 当刷新信号**,再用 single-flight 保证并发下只刷新一次。」

---

## 专栏 C:超时分层

### C.1 四层计时器

```
客户端 ──①HTTP 超时──▶ Gateway ──②brpc Channel──▶ SpeechServer ──③curl socket──▶ 百度
```

第四个是**冒牌货**:`rpc_timeout` 这个 flag 被赋给 `options.idle_timeout_sec`,而 brpc 对它的定义是
`connections without data transmission for so many seconds will be closed` —— **连接空闲回收**,和「一次调用最多跑多久」**毫无关系**。

★ 更根本的:**brpc 服务端根本没有「单次调用超时」这个选项**。超时天然属于**调用方** —— 只有调用方知道自己愿意等多久。服务端能做的是 `max_concurrency` 和排队限制。

### C.2 原版现状:没有一层是对的

| 层 | 现状 |
|---|---|
| 百度 curl socket | 10s([http.h:38-39](../server/third/include/aip-cpp-sdk/base/http.h#L38-L39)) —— **唯一真正生效的截止时间** |
| brpc Channel | `timeout_ms = -1`([channel.hpp:36](../server/common/channel.hpp#L36)) —— **永不超时** |
| `rpc_timeout=-1` | 名字骗人,管的是连接回收 |
| 网关 → 客户端 | 无 |

**整个系统的响应时间外包给了百度。** 我自己的 [myim/common/channel.hpp:35-37](../myim/common/channel.hpp#L35-L37) 已经改成 `1000 / 10000` —— 但 10s 对 ASR **反而偏紧**,所以不能用信道级的一刀切。

### C.3 倒挂的后果:幽灵请求

```
t=0    网关发起(只等 5s)
t=5s   网关放弃,返回「超时失败」
t=6s   百度识别完成 ← 没人要了,但这次调用已经扣了额度
```

被放弃的内层调用叫**幽灵请求(orphan request)**:还在跑、还占资源、还产生副作用,但**没有任何人在等它**。对这个服务尤其糟:**钱花了,用户还看到失败**,然后用户会再点一次。

### C.4 正确的层级 + 一个矛盾

> **内层超时 < 外层超时**,让最内层先超时 —— 错误在**离故障源最近的地方**被发现,外层还有时间补救。

参考设定:百度 socket 8s < speech 服务预算 10s < 网关 per-call 12s < 客户端 15s。

★ **但重试会把预算撑爆**:`首次 8s + 刷新 0.5s + 重试 8s = 16.5s > 12s`。两种解法:

- **简单**:内部各段配额加起来 ≤ 自己的预算(首次 6s + 重试 3s + 刷新 0.5s = 9.5s < 10s)
- **正解:deadline 传播** —— 传**绝对截止时刻**而不是相对时长

```cpp
auto deadline = steady_clock::now() + milliseconds(FLAGS_request_budget_ms);
int remaining = ms_until(deadline);
if (remaining <= 0) return SpeechErrorCode::UPSTREAM_TIMEOUT;  // 没预算了,别重试
setSocketTimeoutInMillis(remaining);
```

> **timeout 是相对的,deadline 是绝对的。只有绝对时刻能在多次重试、多层调用之间正确传递。** gRPC 原生用 deadline,brpc 用 `timeout_ms`,想跨服务传得自己在 proto 里加字段。

### C.5 必须 per-call 覆盖,不能改信道

`ServiceManager` 是**全项目共用**的,同一套信道服务于 file / user / message / speech。把信道级 timeout 改成 12s,一个卡住的 file 节点会让网关线程**傻等 12 秒**。

```cpp
brpc::Controller cntl;
cntl.set_timeout_ms(12000);   // overrides ChannelOptions.timeout_ms
cntl.set_max_retry(0);        // 按次计费,任何自动重试都可能重复扣费
```

### C.6 隐藏上限:让错误发生在你能控制的地方

brpc 的 `FLAGS_max_body_size` 默认 **64MB**(`protocol.cpp:52`)。超了在**协议层就断连**,业务代码收不到,用户看到「连接被重置」。

| 谁来挡 | 用户看到什么 |
|---|---|
| ❌ brpc 的 64MB | 连接被重置,没有任何业务信息 |
| ✅ 我的 2MB 校验 | `AUDIO_TOO_LARGE` → 「音频太长,请控制在 60 秒以内」 |

> **校验要放在能产生好错误信息的那一层。底层保护机制是最后一道防线,不是第一道。**

▎**面试话术**:「超时不是一个数字,是一组必须协同的数字。**每一层严格小于它的调用方,最内层小于你愿意为一次失败付出的最大等待。** 倒过来就产生幽灵请求。另外**重试和超时预算互相挤压**,加一次重试就得重算各层配额,正解是传绝对 deadline。」

---

## 专栏 D:并发闸门 —— 两道闸,以及**怎么拒绝**

### D.1 为什么要两道闸

| 闸 | 限制什么 |
|---|---|
| 信号量 | 同时**在途**数 |
| 令牌桶 | 每秒**发出**数 |

按 Little's Law:`在途数 ≈ QPS × 平均处理时长`。锁死一个,另一个会随耗时波动:

- 只有信号量 4,每次 300ms → **13 QPS**,超 5 QPS 限制
- 只有令牌桶 4/s,上游变慢到 5s → 5 秒内发 20 个全在途,超并发限制

**两个都装,在两种语义下都安全。**(上游的「5」是 QPS 还是并发我们没确认;错误码表里有 3304「并发超限」却没有单独的 QPS 码,倾向于是并发,但两道闸都上就不用赌。)

### D.2 顺序:能回滚的放前面

```cpp
InflightGuard g(_inflight, _max_inflight);   // RAII,失败自动归还
if (!g.acquired())      { *err = RATE_LIMITED; return {}; }
if (!_bucket.TryTake()) { *err = RATE_LIMITED; return {}; }   // g 析构自动归还
```

★ **令牌取走就回不来,信号量能自动归还** → 顺序必须是**信号量 → 令牌**。反过来会在高压下持续漏令牌,实际 QPS 掉到远低于设定值。

> **多个闸门串联时,能回滚的放前面,不能回滚的放最后。**

### D.3 放在哪一层:由「可测性」倒推出装饰器

闸门若长在真实客户端里,**测闸门就得真调上游 → 烧钱**。所以做成**装饰器**,包住任意 `IAsrClient`:

- 生产:`Throttled(Baidu)`
- 测闸门:`Throttled(Fake)` —— **不花钱就能测出「第 5 个并发被拒」**
- 测业务:`Fake` 裸用

★ 这是装饰器模式的教科书用法,而且**不是「我想用个设计模式」,是被「闸门必须可测」逼出来的**。

### D.4 ★★ 怎么拒绝:业务错误码,不是框架错误

这是最容易做错的地方。brpc 的默认重试策略(`retry_policy.cpp:25-43`)**只对白名单错误码重试**:

```
EFAILEDSOCKET / EEOF / EHOSTDOWN / ELOGOFF / ETIMEDOUT / ELIMIT /
ENOENT / EPIPE / ECONNREFUSED / ECONNRESET / ENODATA / EOVERCROWDED / EH2RUNOUTSTREAMS
```

| 做法 | 错误码 | 会重试吗 |
|---|---|---|
| 正常返回 `success=false` | **0** | ❌ 第一行就 return false —— **框架根本不介入** |
| `cntl->SetFailed("busy")` | **-1**(`controller.cpp:450-451`) | ❌ 不在白名单 |
| **brpc 内建 `max_concurrency`** | **ELIMIT** | ✅ **会** ← 危险就在这 |
| RPC 整体超时 | `ERPCTIMEDOUT` | ❌ 源码注释明说不重试 |
| 连不上 / 连接重置 | `ECONNREFUSED` 等 | ✅ 会 |

重试时会 `_accessed->Add(失败节点)`,负载均衡**避开它换一台**;默认**退避 0 毫秒**(`retry_policy.h:73`),即立刻重发。

> ★ 所以用 brpc 内建限流器 + 信道默认 `max_retry=3` = **一次被限流的请求被立刻转发到另外 3 个节点**。而所有节点**共享同一份上游配额** → **限流变成流量放大器**。

选业务错误码的三个理由:**确定性**(`error_code == 0`,框架不介入,而 `SetFailed(-1)` 不重试只是「碰巧不在白名单」)、**可分类**(客户端能决定要不要重试)、**不误导**(被限流不是传输失败)。
最保险再加一层:调用方 `cntl.set_max_retry(0)` —— `nretry >= _max_retry` 是在 `DoRetry` **之前**判断的。

### D.5 拒绝之后:用户看到什么

```cpp
response->set_success(false);
response->set_error_code(SpeechErrorCode::UPSTREAM_RATE_LIMITED);
response->set_retry_after_ms(_bucket.NextTokenInMs());   // ★ 令牌桶天生知道
LOG_WARN("{} throttled: inflight={} ...", request->request_id(), ...);
```

- **200ms 内给答复**,而不是等 10 秒超时
- **不要客户端自动重试**;给用户一个手动重试按钮 —— 人点按钮的速率天然低,本身就是一层限流
- **不排队**:排队把「拒绝」变成「超时」,还占内存、恢复时二次冲击。快速失败就是**背压**

### D.6 拒绝次数是双向的调参信号

| 观察 | 结论 | 动作 |
|---|---|---|
| 自己 `throttled` 日志多,上游从没报 3304 | 闸门**太小**,在浪费配额 | 调大 |
| 上游频繁 3304 | 闸门**太大**(或实例数变了) | 调小 |

★ 这把「上游的 5 到底是 QPS 还是并发」这个不确定性**变成了可观测量**。

▎**面试话术**:「限流拒绝必须以**业务失败**返回,不是 RPC 失败。RPC 框架看到传输层错误会自动重试别的节点,而我这个服务所有节点共享同一份上游配额——换节点解决不了问题,还会把压力扩散到全集群,配合默认 max_retry=3 且零退避,限流反而成了流量放大器。**判断标准:这个失败换一台机器能不能好?能就用框架错误,不能就必须用业务错误码。**」

---

## 六、面试高频题(★ 按面试轮次分层)

### 第 1 层 · 简历筛(扫一眼)
关键词要能被 30 秒扫懂:C++17 / brpc / protobuf / etcd 服务发现 / 微服务 / 第三方 API 集成 / 限流。

### 第 2 层 · HR 初筛(2 分钟)

| 问题 | 用什么答 |
|---|---|
| 「介绍一下这个项目」 | 30 秒 pitch(见 `notes/interview/`) |
| 「你负责哪部分」 | ⚠️ 诚实版:课程给了参考实现,**我从零重写并修掉了原版缺陷** |

### 第 3 层 · Hiring Manager(项目主场,10~20 分钟)

| 问题 | 用哪条素材 |
|---|---|
| 「这个项目解决什么问题?」 | §零 + §一 |
| 「画一下架构」 | §1.2 拓扑图 |
| 「为什么用 RPC 不用 HTTP?为什么 protobuf?」 | 技术选型一页纸 |
| 「你怎么测的?」 | 专栏 D.3(装饰器)+ 抽象接口 + Fake,**CI 零成本** |
| **「遇到最难的问题是什么?」** | ★ **专栏 B(token 死代码)** 或 **专栏 A(9 个 worker)** |
| 「重做会改什么?」 | §八 |
| 「一个人做的还是团队?」 | 见第 2 层 |

### 第 4 层 · 懂后端的深挖

| 问题 | 用哪条 |
|---|---|
| 「第三方限流了怎么办?多实例呢?」 | §3.3 + 专栏 D |
| 「超时了你怎么知道对方执行没执行?」 | §5.3 三态模型 |
| 「服务过载怎么办?」 | 专栏 D.4~D.6 |
| 「换成 AWS Transcribe 要改什么?」 | §2.3 + 下面这条 ⚠️ |

⚠️ **换厂商题的加分点是主动说出抽象挡不住的地方**:AWS Transcribe 的短音频是**异步任务模型**(提交 job → 轮询),不是同步请求-响应,所以 `Recognize()` 的**接口形态**本身要变;换 Google STT 则很平滑(它有同步接口)。
> **抽象层能不能挡住换厂商,取决于你抽象的是领域概念还是调用形态。领域概念挡得住,调用形态挡不住。**

---

## 七、本次 Session 我问过的问题(复盘)

| 问题 | 落在哪 |
|---|---|
| 「语音消息本体不归它管」是什么意思? | §1.3 —— 两条链路完全独立,**发 MQ 的是 transmite 不是 gateway** |
| 要补的 `rate` 和 `language` 到底是什么? | §2.2 / §2.3 —— PCM 是裸数据,采样率不在数据里 |
| 数据模型「没有数据」那节什么意思? | §3 —— 无状态的三个例外 |
| `curl_global_init` / 预热 / 闸门 这三件事? | §4 + 专栏 B/D |
| 信号量和令牌桶都要拿到吗?没拿到怎么办? | 专栏 D.2 / D.4 / D.5 |
| 9 个 worker 怎么得出的?怎么设成 1?file 也是 9 个吗? | 专栏 A(全部实测) |
| `SetFailed` 是怎么触发自动重试的? | 专栏 D.4 —— 看**错误码白名单**,不看用哪个 API |
| 「不用 optional」这条约定的出处? | §2.4 + WORKFLOW 第四节 |
| 加 `language` 是不是提高了耦合? | §2.3 —— 判据是「换厂商时这个字段本身要不要改」 |

---

## 八、项目未实现 / 改进方向(★ 与已实现内容严格分开)

> ⚠️ 以下**全部未实现**。原版 `server/` 没做,`myim/` 目前也还没写。

| # | 改进 | 收益 | 代价 |
|---|---|---|---|
| 1 | **识别结果持久化**:`message` 表加 `speech_text`,按 `file_id` 索引 | 调用次数从 O(点击数) 降到 **O(1)**;历史语音永远转得出;所有人看到同一份文字 | schema 变更;谁触发第一次转换;两人同时点的并发处理 |
| 2 | **speech 改收 `file_id` 而不是 `bytes`** | 省客户端上行(音频已在 FileServer 里);`file_id` 是天然幂等键 | 新增 FileServer 依赖,从「纯函数」退化;多两类失败 |
| 3 | **RAW 方式上传**(不 base64) | 省 33% 带宽 + 一次全量拷贝 | SDK 只实现了 JSON 方式,要自己发请求 |
| 4 | **异步调用上游**(延后 `done->Run()`) | 彻底解决 worker 被阻塞 | 改动大;`ClosureGuard` 要 `release()` |
| 5 | **分布式限流**(Redis 令牌桶) | 多实例下才真正正确 | 给零依赖服务加依赖 |
| 6 | **deadline 跨服务传播** | 重试不再撑爆预算 | brpc 传的是相对 timeout,要自己在 proto 加字段 |
| 7 | **额度监控 + 告警** | 5 万次是硬额度,用完静默停摆 | —— |
| 8 | **被动健康检查** | 上游不可用时主动摘除自己 | —— |

---

## 九、小结自测清单

- [ ] 能说出「发语音消息」和「点转文字」是**两条独立链路**,并说清发 MQ 的是谁
- [ ] 能说出这个服务拆分的**最强理由**是配额收口,以及「不拆就做不到」的原因
- [ ] 能解释为什么 `sample_rate` 用裸整数、`language` 用枚举(判据是什么)
- [ ] 能说出「无状态」的三个例外,尤其**为什么扩容有害**
- [ ] 能说出 `rpc_threads=1` 实际跑几个 worker,以及**两种验证方法**
- [ ] 能说出为什么限流拒绝要用**业务错误码**,以及 `ELIMIT` 的陷阱
- [ ] 能说出 SDK token 缓存的**三个 bug**,以及为什么用 3302 当刷新信号
- [ ] 能画出**四层超时**并说明为什么内层必须小于外层
- [ ] 能说出**失败的三种状态**,以及按「上游是否已产生副作用」分类的意义
- [ ] 能说出换成 AWS Transcribe 时**抽象挡不住的那一块**是什么
