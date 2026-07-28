# SpeechServer:我的实现 vs 原版

> **状态:已实现并测试通过(2026-07-28)。**
> `myim/speech/` —— **28 + 13 + 10 = 51 项测试全绿**,外加 1 次真实上游冒烟(识别结果正确)。
> 自动化测试**一次都不调付费接口**。
>
> 配套:[18-speech.md](../18-speech.md)(五角度笔记) · 参考范例:[12-fileserver-diff.md](12-fileserver-diff.md)

---

## 零、一句话总结

原版是一个**「能跑通」的最小实现**:取数据 → 调 SDK → 返回,三行业务逻辑,没有任何针对外部依赖的防护。

我的改动几乎全部集中在同一个主题上:

> **把一个「不可靠、有配额、按次计费、状态管理有缺陷」的第三方依赖,包进一个我能控制并发、超时、失败语义和可测性的适配层。**

★ 和 FileServer 那次的根本差别:**那次修的是我自己代码里的缺陷**(目录穿越、孤儿文件);**这次修的大部分是「别人代码里的」缺陷,而且我不能改别人的代码** —— 每一条都必须在适配层绕过去。

---

## 一、★ 我修掉的原版缺陷

### 1. 第三方 SDK 的 token 缓存有三个 bug ✅

**原版**([base.h:44-82](../../server/third/include/aip-cpp-sdk/base/base.h#L44-L82)):

```cpp
std::string getAccessToken() {
    time_t now = time(NULL);
    if (!access_token.empty()) { return this->access_token; }               // ①
    if (now < this->_expired_time - 60*60*24) { return this->access_token; }  // ②
    ... 重新获取 ...
}
```

| bug | 后果 |
|---|---|
| ① 第 ① 行抢在前面,**过期检查是死代码** | **进程内 token 永不刷新**。服务跑一个月,凭证到期那天**全线失败,重启就好** —— 测试期绝对发现不了,而且「重启就好」会让人误判成内存泄漏 |
| ② `_expired_time` **从未初始化**(构造函数漏了它) | 第 ② 行读未初始化内存,**UB**;残留字节若是大正数会 return 空 token → 「**第一次调用偶发失败,重试就好**」 |
| ③ 全程**无锁** | 写 `access_token` 的同时其他 worker 在读 → **数据竞争**(brpc 默认 9 个 worker,首批并发正好命中) |

**我的修法**(⚠️ 不改一行 vendored 代码):

- **private 继承** `aip::Speech`([baidu_asr_client.cc](../../myim/speech/source/baidu_asr_client.cc)):拿到 protected 的 `getAccessToken()`、不让厂商 API 泄漏进我的接口、并且**消除了通过基类指针 delete 的可能**(基类无虚析构)
- 所有 token 访问收口进 [`TokenCache`](../../myim/speech/source/token_cache.hpp):加锁 + **返回拷贝**(HTTP 调用期间不共享 string)
- **用上游返回的 3302 当刷新信号**,不猜过期时间
- **single-flight**:并发下只刷新一次(double-checked)
- **启动预热**:让第 ② 行永远走不到

**测试守护**(全部零成本):

| 测试 | 守的是什么 |
|---|---|
| `token_cache.concurrent_refresh_fetches_exactly_once` | 16 线程同时刷新,断言**只 fetch 一次** |
| `credential_retry.retries_exactly_once_after_an_auth_failure` | 3302 → 刷新 → 重试**恰好一次** |
| `credential_retry.gives_up_after_one_retry` | 连续 3302 **不进死循环** |
| `credential_retry.does_not_retry_other_failures` | 3305 **绝不重试**(重试等于烧钱) |
| `speech_direct.upstream_failures_keep_their_specific_codes` | RPC 层面确认 `UPSTREAM_AUTH_FAILED` 原样传出 |

---

### 2. 全程没有 `curl_global_init` ✅

**原版**:grep 整个 SDK —— **0 处**,而 [http.h:119/155](../../server/third/include/aip-cpp-sdk/base/http.h#L119) 每次请求都 `curl_easy_init()`。

**后果**:libcurl 的全局初始化在 **7.84 之前不是线程安全的**(本机 `libcurl/7.81.0`),`curl_easy_init` 会隐式触发它 → 9 个 worker 的首批并发同时跑「只能跑一次」的初始化 → **偶发崩溃 / SSL 错误,重启就好,极难复现**。

**我的修法**:`main` 里显式 `curl_global_init(CURL_GLOBAL_ALL)`,退出前 `curl_global_cleanup()`([speech_server.cc](../../myim/speech/source/speech_server.cc))。

**测试守护**:⚠️ **这条测不出来**(竞态)。靠代码审查 + 在注释里写清依赖的 libcurl 版本兜底。**如实标注,不假装有测试。**

---

### 3. `cuid` 被填成了 API Key ✅

**原版**([speech.h](../../server/third/include/aip-cpp-sdk/speech.h)):`data["cuid"] = this->getAk();`

**后果**:文档明确 `cuid` 是**用户唯一标识,用于区分用户、计算 UV**。填成 AK → 上游看到的所有请求都来自同一个"用户",统计失真、无法按用户排查。而**网关明明已经把 `user_id` 塞进请求里了,却没人用**。

**我的修法**:不走 `Speech::recognize()`(它写死了 cuid、也不让传 dev_pid),改为自己组 JSON 后调 `public` 的 `request_asr()`,把 `user_id` 填进 `cuid`,顺带拿回 `dev_pid` / `format` / `rate` 的控制权。

**测试守护**:`speech_direct.declared_format_rate_and_language_reach_the_upstream` —— 断言回声里出现 `cuid=u-42`、`rate=8000`、`lang=1`。

---

### 4. 识别结果为空时,返回**一句空的失败原因** ✅

**原版**([asr.hpp](../../server/common/asr.hpp)):`err_no==0` 时直接 `return result["result"][0].asString();`

**后果**:文档里 `result` 是**选填字段** —— `err_no == 0` 但没有 `result`(纯静音)是真实路径。此时返回空串被上层当成失败,而 `err` 从未被赋值 → 用户看到 `"语音识别失败:"` 后面**什么都没有**。

**我的修法**:独立错误码 `NO_SPEECH_DETECTED` + 永远非空的 message([upstream_error.hpp](../../myim/speech/source/upstream_error.hpp))。

**测试守护**:`upstream_parse.silence_yields_a_specific_code_and_a_real_message` —— 三种"空结果"形态(无 `result` 字段 / 空数组 / 空字符串)全部断言 `errmsg` **非空**。

---

### 5. 密钥硬编码进源码**和**配置,双份进 git ✅

**原版**:[speech_server.cc:17-19](../../server/speech/source/speech_server.cc#L17-L19) 写成 gflag 默认值,[speech_server.conf](../../server/conf/speech_server.conf) 又写了一遍明文。

**我的修法**:`--secret_file` 从 git-ignored 文件读(带 `\r` 清理 —— Windows 换行会造成一个完全看不出原因的鉴权失败);**启动预热顺便验证密钥有效性**。

**测试守护**:实测确认 —— 用错误密钥启动会打出
`failed to acquire an upstream credential at startup` + `refusing to start`,**进程不注册、直接退出**(fail-fast)。

---

### 6. 没有任何并发控制 → **必然超配额** ✅

**原版**:没有闸门。而 brpc 实际跑 **9 个 worker**(`rpc_threads=1` 完全失效,见五角度笔记专栏 A),上游免费额度并发只有 **5** → 稳定超发。

**我的修法**:[`ThrottledAsrClient`](../../myim/speech/source/throttled_asr_client.hpp) 装饰器 = **信号量(管在途) + 令牌桶(管速率)**,拿不到立刻失败不排队;**顺序是信号量 → 令牌**。

★ **顺序不是随手写的**:信号量由 RAII 自动归还,令牌取走就没了。反过来会在每个「被信号量拒掉」的请求上**漏掉一个令牌**,高压下实际速率持续衰减。

**测试守护**:

| 测试 | 守的是什么 |
|---|---|
| `throttle.concurrency_limit_sheds_extra_callers` | 6 并发 / 1 个槽 → 恰好 1 成功 5 被拒 |
| `throttle.rate_limit_rejects_and_reports_when_to_retry` | 令牌耗尽后被拒,且 `retry_after_ms > 0` |
| ★ `throttle.a_concurrency_rejection_must_not_consume_a_token` | **专门守着上面那个顺序**:被信号量拒掉的请求不许吃掉令牌 |
| `speech_e2e.concurrent_load_is_shed_cleanly` | 24 并发过 RPC:要么成功要么 `UPSTREAM_RATE_LIMITED`,**没有第三种结果、不崩** |

---

### 7. 没有任何输入校验 ✅

**原版**:拿到 `speech_content` 直接发。

**后果**:非法请求要**跨公网往返一次、并占掉额度里的一次**才被拒;而 brpc 的 `max_body_size` 默认 64MB,超了在**协议层直接断连**,用户看到「连接被重置」。

**我的修法**([audio.hpp](../../myim/speech/source/audio.hpp)):采样率 ∈ {8000,16000};格式 ∈ {PCM,WAV} 且 WAV 要有 RIFF/WAVE 头;时长 `字节数 ÷ (rate×2)` 落在 [500ms, 60s];字节上限 2MB(**远小于 64MB,让错误发生在我能控制的地方**)。

**测试守护**:`audio_validate.*`(4 个)、`speech_direct.*` 与 `speech_e2e.invalid_input_fails_as_a_reply_never_as_a_crash`(6 种非法输入的矩阵)—— 全部断言**失败是一条响应,不是崩溃、也不是 RPC 错误**。

---

### 8. 格式与采样率硬编码,契约无法表达 ✅

**原版**:`_client.recognize(speech_data, "pcm", 16000, aip::null)`。

**后果**:① 客户端录的是 8k 时,服务照样说"这是 16k" → 上游按 16k 解码 → **识别出乱码或空,而且 `err_no == 0`**,日志里只有"识别失败",无从查起;② 服务端**算不出时长**;③ 永远只能识别中文。

**我的修法**:proto 补 `sample_rate`(裸整数)、`format`、`language`(**自定义枚举** → `DevPidOf()` 映射到厂商编码)。

**测试守护**:

| 测试 | 守的是什么 |
|---|---|
| ★ `audio_duration.identical_bytes_mean_different_durations` | **同样的字节数在 16k 是 60 秒、在 8k 是 120 秒** —— 一句话说明为什么 rate 必须进契约 |
| `speech_e2e.duration_is_judged_against_the_declared_rate` | 同一段数据声明成 16k 通过、声明成 8k 被判 `AUDIO_TOO_LONG` |
| `upstream_devpid.language_maps_to_vendor_model_id` | 1537/1737/1637/1837 映射正确 |

---

### 9. ⭐ 实现时才发现的两条(原分析里没有)

**9a. vendored 头文件里有非 inline 的自由函数** ✅
`base64_encode` / `url_encode` / `canonicalize_params` 等都是**非 inline** 的,被两个 `.cc` 同时包含就会**重复定义、链接失败**。
→ 我用 **pimpl** 把 SDK 关进 `baidu_asr_client.cc` 这**唯一一个编译单元**,让"只能包含一次"从一条要靠记性的纪律变成**结构性保证**;顺带把 `Json::Value` / `aip::*` 全部挡在业务代码之外。

**9b. `getAccessToken()` 失败时返回的不是空串,而是一段 JSON 文本** ✅
[base.h:70-73](../../server/third/include/aip-cpp-sdk/base/base.h#L70-L73):curl 出错时 `return obj.toStyledString();` —— 一个**非空的垃圾 token**。拿它去请求,会在很久之后收到一个莫名其妙的鉴权错误。
→ 适配层加 `LooksLikeCredential()`(含 `{` 或 `"` 一律视为失败),让错误在**产生的地方**就被发现。

---

## 二、我补的健壮性增强(原版没做,不算 bug)

| 项 | 原版 | 我的做法 | 为什么 |
|---|---|---|---|
| 失败语义 | `bool success + string errmsg` | `enum SpeechErrorCode`(11 个值),显式区分**可重试 / 不可重试 / 结果未知** | 重试在这里等于花钱;客户端从一句中文错误里做不出机器决策 |
| 调用超时 | 信道 `timeout_ms = -1` | 调用点 `set_timeout_ms(15000)` **per-call 覆盖** | 同一套信道也服务毫秒级的 file 调用,不能一刀切 |
| 框架重试 | 信道默认 `max_retry = 3`,退避 0 | 调用点 `set_max_retry(0)` | 所有节点共享同一份上游配额,换节点无用;且按次计费 |
| 上游超时 | SDK 默认 10s | `--upstream_socket_timeout_ms=6000`,**内层严格小于外层** | 否则外层先放弃,内层还在跑 → 幽灵请求 + 白扣费 |
| 限流响应 | —— | 带 `retry_after_ms`(令牌桶天生知道下一个令牌何时到) | 比让客户端瞎猜退避准确 |
| 可观测性 | 只有一句"识别失败" | 固定字段:`request_id / user_id / bytes / rate / upstream_ms / code / sn` | `sn` 是上游的请求标识、报障必须提供;`request_id` 是用户侧的 —— **两者必须在同一行** |
| 冷启动 | 第一个请求才换 token | 启动预热 | 消除抖动 + 把配置错误提前到启动时 |

---

## 三、测试的重写(差异最大的一块)

| | 原版 | 我的 |
|---|---|---|
| 形态 | 一个 `speech_client.cc`,`main` 跑一遍**打印给人看** | 三层 + 一个手动冒烟:`speech_unit_test`(28)→ `speech_direct_client`(13)→ `speech_client`(10)→ `speech_smoke`(手动) |
| 断言 | **没有断言** | 51 项断言 |
| 花钱 | **每跑一次都真调上游** | ★ **自动化测试一次都不调**;只有手动的 `speech_smoke` 会 |
| 失败路径 | **完全没测** | 静音 / 3302 / 3304 / 3305 / 超时 / 传输失败 / 6 种非法输入,全部可注入 |
| 素材 | 仓库里放 `16k.pcm` | ★ **测试代码现场生成**(静音 / 正弦波 / WAV 容器)—— `.gitignore` 全局忽略 `*.pcm`,放素材别人 clone 下来跑不了;而且**边界时长只有生成才表达得出来** |
| 并发 | 无 | 单元层(16 线程刷新 token、6 线程抢槽)+ RPC 层(24 并发) |
| 服务发现 | 手工看日志 | `speech_client` 断言 RR 命中多个实例;实测两实例 **64 / 64 均分** |

★ **可测性是在契约层决定的,不是在测试层。** 原版 `SpeechServiceImpl` 直接持有具体的 `ASRClient`,**无论后面怎么努力都测不了**。我把它换成 `IAsrClient` 抽象 + 依赖注入,才有上面这一整列。同理,**闸门做成装饰器**才使得"用假下游 + 真闸门"测限流成为可能。

---

## 四、有意保持一致的地方(以及为什么不改)

> 这一节证明这是**有判断的取舍**,不是无脑改。

| 保持不变 | 为什么不改 |
|---|---|
| **仍然收 `bytes`,不收 `file_id`** | 收 `file_id` 能省客户端上行、还能做幂等缓存(我认为长期更优),但会让这个服务**从零下游依赖退化成有依赖**,并新增两类失败。本次目标是"复刻 + 修缺陷",契约级改动记入改进方向 |
| **仍然只有一个 RPC,不加批量** | 批量的收益是省 RTT,而单次识别 1~2 秒,RTT 可忽略;批量还会**独占整份配额**并放大超时。**原版这里是对的** |
| **仍然同步调用上游** | 异步(延后 `done->Run()`)才是彻底解法,但改动大、diff 讲不清楚。先复刻同步版 + 闸门 |
| **三层类 Impl / Server / Builder** | 骨架是对的,而且和 FileServer 同构 —— 保持一致本身就是价值 |
| **Builder 的调用顺序**(能力 → 服务 → 注册) | 注册必须最后,原版顺序正确。实测:杀进程后 6 秒内租约自动摘除 |
| **端口 10001 / 服务名 `/service/speech_service`** | 无必要改动,和现有 gateway 配置一致 |
| **`request_id` 由调用方生成** | 和 FileServer 一致,原版正确 |
| **`rpc_threads` 这个 flag 仍然保留** | 明知它抬不下来也保留:删掉会让人以为可以不管线程模型。**改的是注释,把真相写进去** |

---

## 五、工程约定上的替换(无优劣,只是我的选择)

| 项 | 原版 | 我的 |
|---|---|---|
| 命名空间 | `bite_im` | `chat_im` |
| 注释 / 日志 / 错误串 | 中文 | **全英文**(北美求职作品集) |
| proto `optional` | 用了 4 处,CMake 必须带 `--experimental_allow_proto3_optional` | **不用**(protoc 3.12.4 下是实验特性);标量用哨兵值 + 注释约定 |
| jsoncpp / curl 链接 | 硬编码 `/usr/lib/x86_64-linux-gnu/libjsoncpp.so.19` | `find_package` + `JsonCpp::JsonCpp` / `CURL::libcurl` |
| 第三方 SDK | 放在被 gitignore 的 `server/third/` | **vendored 进 `myim/third/aip-cpp-sdk/`**(只取用得上的 5 个头文件),保留 Apache-2.0 版权头,附 [`third/README.md`](../../myim/third/README.md) 说明来源、版本与**所有已知缺陷及绕法** |
| 密钥 | 硬编码 + 明文 conf | `--secret_file`,git-ignored |
| `rpc_timeout` flag 名 | 名字骗人(实际是连接空闲回收) | 改名 `idle_timeout` + 注释写明「这不是 per-call 超时」 |
| 构建 | 每个服务一个 CMakeLists | 单一顶层 CMake,**所有 target 加服务前缀**(`file_unit_test` / `speech_unit_test`…)—— 否则两个服务的 `unit_test` 会撞名 |

---

## 六、面试怎么讲这些差异

▎**主线(一句话)**:「这个服务的业务逻辑只有三行,我的工作几乎全在**外部依赖治理**上——因为它的能力上限不由我的机器决定,而由上游配额决定。」

▎**讲 token 那条(最强)**:「我读第三方 SDK 源码时发现它的 token 缓存有一段**死代码**:先判断缓存非空就直接返回,导致下面的过期检查永远执行不到——进程内的 token 永不刷新。这种 bug 测试期发现不了,只会在上线一个月后突然全线失败,而且'重启就好'会把根因掩盖成'内存泄漏'。我没有改第三方代码,而是用 **private 继承**拿到它的 protected 接口,**用上游返回的 3302 当刷新信号**——用上游的事实代替我对过期时间的猜测,再配 single-flight 保证并发下只刷新一次。这几条都有测试守着,而且**一分钱不花**。」

▎**讲不改 vendored 代码这个原则**:「vendored 的代码我一行都不改。改了它就变成'我的代码里混着别人的代码',升级和讲清楚都会变难。我的做法是在适配层绕过去——这次三个 token bug、加上 cuid 用错字段,全都靠继承 + 预热 + 加锁 + 自己组请求体绕掉了。实现过程中还发现它的头文件里有**非 inline 的自由函数**,只能出现在一个编译单元里,所以我干脆用 pimpl 把它锁死在一个 .cc 里——**把一条要靠记性的纪律变成结构性保证**。」

▎**讲可测性(北美最吃这套)**:「这个服务依赖一个**按次计费**的 API,所以可测性必须在**契约层**解决:我把上游定义成抽象接口,生产注入真实现,测试注入 Fake,CI 里一次外部调用都不发。连限流闸门都是装饰器——否则测一个限流器就得真把上游打爆。51 项测试全绿,真调用只保留一次手动冒烟。」

▎**讲取舍(第四节)**:「我也有明确不改的地方。比如我认为让客户端传 `file_id` 而不是重传音频长期更优,但那会让这个服务从零依赖退化成有依赖,所以我记成改进方向而不是直接做。**判断改不改,我看的是这次的目标是什么。**」

---

## 七、自测

- [ ] 能说清**三个 token bug 各自的现场表现**(全挂 / 偶发失败 / 崩溃),而不只是"有 bug"
- [ ] 能说清为什么用 **private 继承**、为什么用 **pimpl**(两个不同的理由)
- [ ] 能说清 `curl_global_init` 的问题**依赖哪个 libcurl 版本**,以及**为什么这条我没写测试**
- [ ] 能说清为什么闸门要做成**装饰器**(答案与"可测性"有关)
- [ ] 能说清为什么信号量必须排在令牌桶**前面**,以及哪个测试守着它
- [ ] 能说清为什么测试音频要**代码生成**而不是放进仓库(两个理由)
- [ ] 能说出**至少三处我有意不改**的地方,以及各自的理由
- [ ] 能说清 3304 和 3305 为什么必须是两个不同的错误码
