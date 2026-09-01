# 学习 / 复习 / 实现 工作流

> **这个文件是给 AI 读的操作手册。** 新会话开始时读完它就能直接干活,我不需要再交代任何背景。
> 我只会说一句「我们今天学 XX 模块」或「我们自己实现 XX」,剩下按本文件执行。

---

## 一、背景:这个仓库是什么

我(joey)在跟一门中文 C++ 微服务 IM(即时通讯)后端课程(「比特就业课」),目标是**吃透项目 + 准备面试(北美求职)**。

| 目录 | 是什么 | 怎么用 |
|---|---|---|
| `material/` | 课件 PDF(按 `NN.模块名.pdf` 编号) | 讲解的原始依据,先读它 |
| `server/` | **老师给的完整后端**(命名空间 `bite_im`) | 参考实现,讲「项目里怎么用」时查它;**绝不修改** |
| `training/` | 我早期的单组件练习 demo(`*-test` / `*_demo`) | 我真正动手跑过的代码 |
| **`myim/`** | **我自己从零写的后端**(命名空间 `chat_im`,CMake) | **我的作品集,以它为准** |
| `notes/` | 复习笔记(中文) | 1–11 是旧的组件笔记;新笔记进 `notes/microservices/` |

技术栈:brpc + protobuf(RPC)、etcd(服务注册发现)、MySQL/ODB、Redis、RabbitMQ、Elasticsearch、spdlog、gflags、gtest、cpp-httplib、websocketpp、百度语音识别、阿里云短信。

微服务:`gateway / user / friend / message / transmite / speech / file`。

---

## 二、铁律(每次都适用)

1. **交流用中文。代码里的注释、日志、错误字符串一律用英文** —— 我在北美找工作,`myim/` 是给雇主看的作品集。笔记保持中文。
2. **以我自己的实现为准。** 如果 `myim/` 或 `training/` 里我写的版本和 `server/` 不一样(这发生过多次,比如短信用了阿里云不同产品、语音识别的密钥加载方式),**先查我的代码,以我的为准,并明确指出差异**。不要默认老师的就是我做的。
3. **已实现 vs 未实现严格分开。** 讲解和笔记里,「项目当前真的做了什么」和「概念上应该怎么做但没做」不能混在一起写。未实现的单独成节,标注清楚。
   ★ 这条同样约束**面试话术**:没实现的东西只能说「我分析出了这个问题、我的修法是……」,**不能说「我修掉了……」**。面试官追问一句「你怎么验证的」就会穿帮。
4. **开工前先主动找问题。** 每次给出方案/大纲后,主动列出两件事:
   - **「你可能遗漏的点」** —— 我经常想不全,你要补(这是最有价值的部分)
   - **「我需要你拍板的点」** —— 只问真正会改变做法的决策,有合理默认值的自己定
   然后我会回一句「我有什么遗漏和你不理解的地方?」,你据此收敛。
5. **不猜 API、不猜代码。** 讲之前先读真实文件/头文件确认签名;我的质疑往往是对的,被质疑时先去核实再回答,错了就直接改正、不要辩解。
6. **不要修改 `server/`**(老师的代码)。
7. ★ **不要自己 commit / push。** 只有我明确说「commit 一下」「提交」时才执行,**绝不把提交当成任务的收尾动作自动做掉**。写完代码/笔记就停下来告诉我改了什么,由我决定什么时候进版本库。同理不要自己 `git add`、改分支、`amend` 已有提交、或做任何改写历史的操作。
8. ★ **不要用「上游 / 下游」。用「调用方 / 被调方」或「依赖」。**

   这两个词在本项目里**方向相反、同时成立**。对 message 服务而言:

   | 视角 | 谁是它的「上游」 | 拓扑图上的方向 |
   |---|---|---|
   | 数据流 | transmite(消息从它流过来) | 左 |
   | 依赖 | user 服务(它调它) | 右 |

   同一个服务两个「上游」,每次都要靠上下文猜 —— 这是理解成本,不是措辞洁癖。

   - **中文(讲解 / 笔记 / 面试话术)**:一律写 **调用方 / 被调方 / 依赖**,不写上游下游。
   - **英文注释**:`myim/` 现有 150 处 `upstream` 全部指「被调方」,**含义一致,不要为这条去重构**。新写的优先 `caller` / `callee` / `dependency`;`upstream` 只留给**真正的外部第三方**(如 speech 的百度 API)——那个语境下它没有歧义。
   - 读 `server/` 或任何别人的代码遇到「上游」,**先确认它是哪一派**再往下读。

---

## 三、流程 A:复习一个模块

### Step 1 — 定位材料
读 `material/NN.*.pdf`,再 grep 出它在 `server/` 里的真实用法,以及我在 `training/` / `myim/` 里的版本。

### Step 2 — 选模板

**如果是单个组件/工具**(gflags、spdlog、Redis、MQ…)用 **四角度**:
1. 逻辑(架构/为什么,写成面试话术)
2. 最最重要的语法点(**保持极简**,只留最高价值的面试考点,"语法丢给 AI 都能完成")
3. 在项目里是怎么用的(查真实代码)
4. 面试官会怎么问

**如果是一个完整微服务**(file、user、message…)用 **五角度**(2026-07-26 确立,FileServer 是模板):
1. **职责与边界** —— 负责什么/**不**负责什么、为什么单独拆、在拓扑里谁调它、它调谁
2. **接口契约(proto)** —— 有哪几个 RPC,**以及每个设计决策的「为什么」**(单/批为什么各一套、`bytes` 为什么不用 `string`、id 谁生成、`request_id` 干什么、`map` vs `repeated` 怎么选、proto 演进兼容)
3. **数据模型设计** —— 数据存哪、有无状态,**以及每个决策的理由**(为什么不进 DB、UUID vs 自增、逻辑 id 与物理路径的关系、表 schema 为什么这么设计)
4. **组装与启动** —— Builder + 依赖注入 + gflags + etcd,**十几个零件怎么 wire 起来**;顺带做「零件→整机」回顾
5. **一次请求的完整调用链** —— happy path **+ 失败路径**(部分失败、重试幂等、失败怎么向上传播)

**面试点融进每一节**,不单独列一章。安全(如目录穿越)和可观测性(`request_id` 串日志)也融进对应角度。

### Step 3 — 深挖
我会挑其中几点说「这个进一步解释一下」或「从零解释一下」。这时:
- 从**痛点**讲起(没有这个东西会有多难受),再讲机制
- 给**具体的、能跑的例子**和真实代码片段
- 讲完给一句 **▎面试话术**

### Step 4 — 确认理解(★ 我常忘,你要主动推)
生成笔记**之前**,先出 5–8 道题让我口头答,你点评。答不上来的地方回到 Step 3 重讲。**别跳过这步直接写笔记**,否则笔记是写完就忘。

★ **出题必须用「面试官的语言」,不能用项目内部黑话。**

| ❌ 不要这样问 | ✅ 要这样问 |
|---|---|
| 「用 `cntl->SetFailed()` 还是业务错误码?」 | 「你的服务过载了怎么办?」 |
| 「起 5 个实例对不对?」 | 「多实例怎么对共享的上游资源限流?」 |

项目细节(源码行号、第三方错误码)是**答案里的证据**,不是**问题本身**。
理由:面试里那些细节是我**主动抛出来**的加分项,不是面试官问出来的;把细节直接当问题问,等于替我走完了那段路,反而没练到最该练的部分。

### Step 5 — 生成笔记
见第五节规范。**复习完再写**,不要边讲边写。

---

## 流程 B:自己从零实现一个模块

我说「我们自己实现 XX」时走这个。**默认由你写代码 + 你自己跑测试,我 review。**

### 开工前先拍板(你提方案,我确认)
proto 是否自包含、要不要 DB/表怎么设计、存储布局、失败语义、大小上限、命名空间/端口。

### 分阶段推进(★ 核心思想:先让核心链路跑通,再叠加分布式设施)

| Phase | 内容 | 里程碑(必须验证) |
|---|---|---|
| 0 | 环境校验 + 目录结构 + CMake 骨架 | 能编译空 main |
| 1 | **契约先行**:写 proto | protoc 生成成功、`.pb.h` 能编译 |
| 2 | 基础设施:`utils.hpp` / `logger.hpp` | **纯本地单元测试通过**(不要网络) |
| 3 | **业务实现 + 直连客户端(先不接 etcd)** | 上传/下载往返、内容逐字节相等 |
| 4 | etcd 注册 + 三层类(Impl/Server/Builder) + gflags | `etcdctl get --prefix /service` 看到自己;**杀进程后租约自动摘除** |
| 5 | `channel.hpp`(RR 负载均衡) + 客户端走服务发现 | 客户端代码里**不再出现任何 ip**;多实例请求均分 |
| 6 | gtest 完整测试矩阵 | 全绿 |

> **为什么 Phase 3 要先直连**:把「业务逻辑」和「服务发现」解耦调试。一上来就接 etcd,出错时分不清是文件读写错了还是服务发现没连上。

### 测试矩阵(Phase 6 至少覆盖这些)
- **二进制保真**:载荷必须含 `\0` 和 `0xFF`,逐字节比对(纯文本测不出问题)
- **负面用例**:目录穿越载荷、格式合法但不存在的 id、空内容、超上限 —— 断言**失败是响应而不是崩溃**
- **安全断言**:把设计防御变成可执行测试(如「生成的 id 永不含 `/` 和 `.`」)
- **回滚/原子性**:批量部分失败后不留孤儿(可用数磁盘文件数验证)
- **边界**:接近上限的大文件、空批量
- **并发**:多线程并发调用,验证无 id 碰撞、无崩溃
- ⚠️ **测试之间不共享状态** —— 每个 case 自己造数据自己读回。用全局变量在 `TEST` 之间传 id 会造成隐藏的顺序依赖,`--gtest_filter` 单跑就崩。

### 三套测试分层
`unit_test`(无网络) → `direct_client`(仅 brpc) → `file_client`(etcd + 服务发现 + 完整矩阵)

### 收尾
1. README.md(英文)、.gitignore
2. ★ **写实现差异笔记** `notes/microservices/NN-服务名-diff.md` —— 见第五节 (2)。**先去读一遍 `server/` 的对应代码**再写,别凭印象。
3. 汇报改动、**停下来等我发话**。⚠️ 不要自动 commit(见第二节铁律 7)。我说了要提交时:直接提 main、分开提 notes 和代码、message 用英文、带 `Co-Authored-By` trailer。

---

## 四、已知的坑(别再踩)

> ⚠️ 每条坑都注明**验证时的环境版本** —— 坑是有有效期的,环境升级后要复查,别守着一条已经不存在的规矩。

- `pkill -f <模式>` / `pgrep -f <模式>` **会匹配到你自己的 Bash 命令行并杀掉 shell**(exit 144)。用 `pkill -x <进程名>`,或用 `ss -ltnp` 按端口反查 PID。
- 测试里 `fork` 出来的辅助进程(桩服务之类)**要加 `prctl(PR_SET_PDEATHSIG, SIGKILL)`**。否则测试被 Ctrl-C / timeout / 断言中断时子进程成了孤儿并占着端口,**下一次跑挂在 "failed to listen on port",错误信息完全不指向真正的原因**。
- Ubuntu 的 spdlog 包定义了 `SPDLOG_FMT_EXTERNAL`,**必须链接 `-lfmt`**,否则一堆 `fmt::v8` 未定义符号。
- (**protoc 3.12.4**)proto3 `optional` 是实验特性,需要 `--experimental_allow_proto3_optional`。自己写 proto 时**别用 `optional`**(message 字段本身就有 `has_xxx()`;标量想表达「未设置」用哨兵值 + 注释约定)。3.15 起转正,升级后可复查。
- (**brpc,2026-07-28 实测**)`ServerOptions::num_threads`(即 conf 里的 `rpc_threads`)**只能往上抬,抬不下来** —— 底层 `bthread_setconcurrency` 只增不减,默认实际跑 **9 个 worker**(`8 + BTHREAD_EPOLL_THREAD_NUM`)。要真改得用 `-bthread_concurrency`,**硬下限 4**(`BTHREAD_MIN_CONCURRENCY`)。验证方法:启动后遍历 `/proc/self/task` 数 `brpc_wkr` 开头的线程。
- (**brpc**)信道默认 `max_retry=3` 且**退避为 0**(立刻重发),而 `ELIMIT`(brpc 内建 `max_concurrency` 的返回值)**在重试白名单里**。所以**限流必须用业务错误码返回**,否则框架会把请求重试到别的节点 —— 若各节点共享同一份上游配额,限流就变成流量放大器。调用方最保险:`cntl.set_max_retry(0)`。
  - ★ 配套坑(**2026-08-04 查 `retry_policy.cpp:25-43` 确认**):白名单是 `EFAILEDSOCKET / EEOF / EHOSTDOWN / ELOGOFF / ETIMEDOUT / ELIMIT / ENOENT / EPIPE / ECONNREFUSED / ECONNRESET / ENODATA / EOVERCROWDED / EH2RUNOUTSTREAMS`。**`ERPCTIMEDOUT`(RPC 超时)不在里面** —— 源码那行注释 `// This is not timeout of RPC.` 就是在澄清这个。**但连接重置和对端进程退出在里面**,而那恰好是「服务端很可能已经把活干完了,只是响应没送回来」的场景。⇒ **任何有副作用的 RPC 都不能依赖框架默认重试**;要么 `set_max_retry(0)`,要么让操作幂等,而**幂等键必须来自重试边界之外**(在被重试的代码里 `uuid()` 一个新 id = 幂等永不生效)。
- (**libcurl 7.81**)`curl_global_init` **不是线程安全的**(7.84 起才是)。多线程用 curl 前必须在 `main` 里显式调一次,别依赖 `curl_easy_init` 的隐式初始化,否则首批并发请求会踩初始化竞态。
- etcd-cpp-apiv3 在进程退出时会打 `watcher does't exit normally`,是库内部的无害消息,`Cancel()+Wait()` 也消不掉。
- 生成的 `.pb.h/.pb.cc` 放构建目录,不进源码树。ODB 生成的 `*-odb.{hxx,ixx,cxx}` / `*.sql` 同理。
- (**Ubuntu 22.04 的 libmysqlclient-dev 8.0.46,2026-07-31 实测**)`<mysql/mysql.h>` 声明了一堆返回 `enum net_async_status` 的函数,却**没有 include 定义它的 `<mysql/plugin_auth_common.h>`** → 任何碰到 mysql.h 的 TU 都报 `use of enum 'net_async_status' without previous declaration`。而 `odb/mysql/query.hxx` 会拉进 mysql.h,所以每个 ODB 生成的 `.cxx` 都编不过。这是**发行版打包 bug**,唯一的外部修法是强制预包含:CMake 里 `target_compile_options(<tgt> PUBLIC -include mysql/plugin_auth_common.h)`。升级 libmysqlclient 后复查。
- (**AMQP-CPP,2026-07-31 实测**)`Channel::reject(uint64_t tag, int flags)` 第二个参数是 **flags 不是 bool**,实测 `AMQP::multiple=16384 / AMQP::requeue=32768`。写 `reject(tag, true)` 会隐式转成 `1`,**不是任何一个 flag**,等价于 `requeue=false` —— **行为和"重回队列"完全相反,消息会被丢弃/进死信**。编译器不报警。必须写 `reject(tag, AMQP::requeue)`。
- ★ (**AMQP-CPP,2026-08-04 实测**)**队列和交换机默认不是 durable,消息默认不是 persistent** —— 两个都要显式开,而且**只开一个等于没开**。
  - `declareQueue(name, const Table &args)` 这个重载(`channel.h:302`)内部是 `declareQueue(name, 0, args)`,**`flags = 0` 就是 transient**;`declareExchange(name, type)` 同理。`AMQP::durable` 在 `flags.h:23` 摆着,不写就没有。**broker 一重启,队列本身消失,里面所有消息随它一起消失。**
  - 消息要用 `AMQP::Envelope` + `setPersistent()`(= `delivery_mode=2`,`metadata.h:328`);裸 `publish(exchange, key, std::string)` 不带这个。**durable 队列装 transient 消息 → 重启后队列还在、消息没了;persistent 消息在 transient 队列 → 队列都没了。**
  - ⚠️ `AMQP::Envelope` **不拷贝 body**,只存裸指针(`envelope.h:50` 原文要求 body 在 Envelope 生命周期内有效)。别拿临时对象构造它。
  - ⚠️ **durable 和死信参数一样,是声明时固化、事后改不了的**:重新声明属性不同的已存在实体 → `PRECONDITION_FAILED`。如果声明失败的处理是 `abort()`(我的封装就是),**沿用旧名字不是「升级失败」,是新版本二进制启动时崩溃循环**。⇒ 给已有部署加持久化 = **换实体名**(我加了 `_v2` 后缀)。
  - 验证方法(别靠测试推断):`rabbitmqctl list_queues name durable`;消息的 `delivery_mode` 用管理 API `POST /api/queues/%2F/<queue>/get` 看 `properties`。
- ★★ (**AMQP-CPP,2026-08-04 实测**)**AMQP-CPP 是单线程设计:所有信道操作必须在跑事件循环的那个线程上做。** 从多个线程并发调 `Channel::publish`,交错写出的 AMQP 帧流是畸形的 → broker 关掉信道 → `_state` 离开 `state_ready` → **之后每一次 publish 都返回 false**(`channelimpl.h:268` 的 `usable()`)。
  - ⚠️ **故障形状很坏**:不崩溃、不报错、消息不损坏,只是**服务在第一波并发之后悄悄不再产出**,而且**永久不恢复**。实测 4 线程 × 15 条,只有 4 条成功。
  - **消费端天然安全,生产端不安全**:消费回调本来就是事件循环线程调起来的;而 RPC handler 跑在 brpc 的多个 worker 线程上。**同一个封装换一端用,线程模型的假设就变了。**
  - 修法:`publish()` 只把消息推进加锁队列 + `ev_async_send` 唤醒;真正的 `_channel->publish` 在循环线程的回调里做。队列**必须有上限**,否则 broker 一挂就把「broker 故障」变成「OOM 被杀」。
- ★ (**libev + AMQP-CPP,2026-08-04 实测**)`EV_DEFAULT` 是**进程级全局单例**。如果一个类在构造时 `_loop = EV_DEFAULT` 然后起线程跑 `ev_run(_loop, 0)`,那么**同一进程里存在两个该类的实例 = 两个线程在同一个 loop 上跑 `ev_run`**,libev 直接断言退出:
  ```
  ev.c:4027: ev_run: Assertion `("libev: ev_loop recursion during release detected", loop_done != EVBREAK_RECURSE)' failed.
  ```
  - 修法:`ev_loop_new(EVFLAG_AUTO)` 给每个实例一个私有 loop;析构时**先 reset 持有 loop 的对象(handler/connection/channel),再 `ev_loop_destroy`** —— 隐式成员析构发生在析构函数体**之后**,不显式 reset 就会在 loop 已销毁后才拆连接。
  - ⚠️ **为什么会一直躺着不暴露**:只要「同时只有一个实例」这个偶然事实成立就没事。老师的 `server/common/rabbitmq.hpp:19` 也是 `EV_DEFAULT`,我照抄时继承了。**是转发服务的测试逼出来的** —— 它是生产者,每个用例都得自己起一个私有队列的消费者去读回发出去的字节,于是第一次跑就崩。
  - 一般规律:**一个自己起事件循环的类型,必须自己拥有那个循环。** 拿进程级单例当私有资源,是在让「现在只有一个实例」替代码撑着。
- (**MySQL 8.0**)MySQL 的 `utf8` 是 `utf8mb3` 别名,每字符最多 3 字节,**存不了 emoji**(4 字节)。**连接字符集**设成 `utf8` 时,即使列是 utf8mb4 也会在客户端→服务端这一步失败(errno 1366)。IM 项目必须用 `utf8mb4`。
- (**Elasticsearch**)`ESSearch` 不显式设 `size` 时 ES **默认只返 10 条**,不报错、不告警 —— 静默截断。任何搜索封装都必须强制传 size。
- (**Elasticsearch 7.17,2026-07-31 实测**)想把字段设成「存但不可搜」要写 `index: false`,**不是 `enabled: false`** —— `enabled` 只对 `object` 字段和 `_source` 有效,写在 keyword 上 ES 会**整份 mapping 拒绝**:`unknown parameter [enabled] on mapper [...] of type [keyword]`。同理 `analyzer` 只能给 `text`,给 keyword 也会被拒。
- ★ (**brpc,2026-08-01 实测**)**`--graceful_quit_on_sigterm` 默认是 `false`** —— brpc 只接管 SIGINT(Ctrl-C),**SIGTERM 走系统默认动作,进程当场终止**。而 `docker stop` / `kubectl delete` / `systemctl stop` 发的全是 SIGTERM,所以**辛苦写的有序关停在真实部署里一次都不会执行**:etcd key 不摘、在途 RPC 被截断、MQ 消费者被硬杀。修法:`main` 里 `google::SetCommandLineOptionWithMode("graceful_quit_on_sigterm", "true", google::SET_FLAG_IF_DEFAULT)`。
  - 配套坑:`brpc::IsAskedToQuit()` 自己会用 `pthread_once` 装信号处理器,所以**不用 `RunUntilAskedToQuit()` 也能收到信号**;但它读的就是上面那个 flag,得在第一次调用**之前**设好。
  - 这个 bug 是**被测试逼出来的**:集成测试测「主动摘除应该比租约到期快」,结果测到 2275ms —— 数字卡在 3s TTL 底下,松一点的断言就放过去了。查日志发现桩进程**根本没打摘除日志**,才发现是被 SIGTERM 直接杀了,那个「offline 事件」其实是租约过期。修完 48ms。

- ★★ (**部署 / 动态链接,2026-09-01 实测**)**`ldd | awk | cp` 收集运行时依赖会漏库** —— 课件 23 给的就是这一句。`ldd` 本质是 `LD_TRACE_LOADED_OBJECTS=1`,列的是**加载了哪些对象**、按**文件**去重;而依赖图要的是**名字**。`libcpr.so.1` 的 `DT_NEEDED` 是无版本号的 **`libcurl.so`**(dev 包的符号链接),其余都是 `libcurl.so.4` —— 两个名字在开发机上是同一个文件,所以 **`libcurl.so` 在 ldd 输出里一次都不出现**。运行时包只装 `libcurl.so.4`,于是干净容器里 user / message **启动即死**(`exit 127`)。
  - 修法:用 `objdump -p` **递归走 `DT_NEEDED`,按名字去重**,不要解析 ldd。
  - ⚠️ 配套坑一:给别名建的符号链接**必须是绝对路径**。`/im/lib/libcurl.so -> libcurl.so.4` 相对 `/im/lib` 解析,真库在 `/lib/x86_64-linux-gnu` → **悬空,报错和原报错一字不差**。
  - ⚠️ 配套坑二:**`ldconfig` 救不了 —— ld.so.cache 按 SONAME 建索引。** ldconfig 打开 `/im/lib/libcurl.so`,读出 `SONAME=libcurl.so.4`,登记在**那个**名字下;别名在 cache 里**无法表达**(符号链接还是真拷贝都一样)。必须靠 `LD_LIBRARY_PATH` 按文件名搜目录。
  - ⚠️ 配套坑三:**`dpkg -S` 要问多种路径形式。** dpkg 的文件库记 `/lib/x86_64-linux-gnu/libc.so.6`,而 `readlink -f` 给 `/usr/lib/...`(`/lib` 是符号链接)→ 只问解析后的路径会得到「没有包拥有 libc.so.6」,于是脚本**把宿主机的 libc 拷进镜像**。现象上的提示只是「私有库数量变多了」,在日志里长得像成功。
- ★ (**容器就绪探测,2026-09-01 实测**)**「端口开了」≠「能用了」,而且这不是一条能套用的规则,是必须对每个依赖单独回答一次的问题。**
  - MySQL 官方镜像先起一个**临时服务器**跑 `/docker-entrypoint-initdb.d` —— 那时 3306 已经开了,`mysqladmin ping` 也答应。探测要用「**应用账号登录应用库** `SELECT 1`」。
  - ES 的 9200 开着但 cluster 可能还是 red;而**单节点集群按定义永远是 yellow**(副本无处安放),所以要收 `green|yellow`,等 green 会挂死。
  - RabbitMQ 的 `rabbitmq-diagnostics ping` **只证明 Erlang 节点活着**,不证明 5672 在收 AMQP 连接。用 `check_port_connectivity`。⚠️ 踩过:transmit / message 起来 declare 拿到 `Connection refused`,而 MQ 封装把 declare 失败当致命 → **崩溃循环**。
  - 自己的 brpc 服务:用 **bash 的 `/dev/tcp`**,不必往镜像里装 nc 或 curl。
- ★ (**Elasticsearch 容器化,2026-09-01 实测**)**手装的插件是隐藏依赖。** 用户索引用 `ik_max_word`(IK 中文分词),而 `analysis-ik` 是插件,几个月前手装在开发机上,**仓库里没有任何文件记录过**。干净容器里报 `Custom Analyzer [ik] failed to find tokenizer under name [ik_max_word]`。**插件版本必须和 ES 版本相等到 patch 位。**
  - ⚠️ 另一半:ES 容器还需要宿主机 `sysctl -w vm.max_map_count=262144`,课件没提。
  - ⚠️ **`mem_limit` 和 `-Xmx` 两个都要设。** ES 7 按「**物理内存**的一半」自动取 heap —— 它读宿主机的内存,不是容器的 limit。只设 limit 依然会被 OOM 杀。
- (**Docker 命名卷,2026-09-01 实测**)Docker 用**镜像里那个目录**初始化命名卷,**并继承它的属主**。所以容器跑非 root 用户时,`chown` 必须在 **Dockerfile 里**做;镜像里 `/im/data` 是 root 的 → 服务写不了数据卷,而**错误在第一次写入时才出现,不是启动时**。

- ★★ (**etcd-cpp-apiv3 / 服务注册,2026-09-01 线上实测**)**`Client::leasekeepalive(ttl)` 返回的 KeepAlive 没有错误回调,续租失败会被静默吞掉** —— 于是 etcd 在一个 TTL 后删掉 key,而**进程完好、端口在听、容器健康检查绿、日志一个字都不打**。实测:message 服务 15:43:28 注册成功,16:28:55 key 消失,**所有调用方 503 持续 45 分钟**(容器 `Restarts=0 OOMKilled=false`)。
  - **故障形状是最坏的那种**:健康的服务从服务发现里消失,而现有一切监控手段都看不见它 —— TCP 健康检查探的是端口,端口一直是好的。
  - ⚠️ **唯一的痕迹很讽刺**:进程自己的 Discovery watcher 打了一行 `service offline`,**是它自己的 key** —— 信息就在手上,代码什么都没做。
  - 修法(`common/etcd.hpp` 的 `Registry`)**两条都要**:
    1. 用带 `std::function<void(std::exception_ptr)>` 的 `KeepAlive` 构造函数(库里有,共 5 个重载),失败至少打日志 + 触发重注册;`KeepAlive::Check()` 也能重抛已存的异步异常。
    2. ★ **但只靠回调不够** —— 出事那次根本没装 handler,所以**没有任何证据表明库会报错**。必须有个后台线程**周期性去问 etcd「我的 key 还在吗」**,不是清楚的「在」就重新 put。「拿不准就重新宣告」是对的偏向:多写一次是一个小 write,漏写一次是一次静默停服。
  - **验证方法(别靠推断)**:`etcdctl del /service/<svc>/instance-1` 手动删键,复现事故的终态,看它多久回来。实测 **9438 ms 自动恢复**并打出 error 日志;修之前是永久不恢复。
- ★ (**契约漂移,2026-09-01 实测**)**proto 声明了 RPC、网关也路由了,但服务没实现** —— brpc 回 `[E2001] Method PrepareUpload() not implemented.`,网关归类为传输失败 → **对所有人永久 503**。file 服务是最早写的(2026-07-26),`prepare_upload` 是跟网关一起加的(2026-09-01),**没跟上**。
  - **为什么测试没抓到**:集成层的桩把 5 个方法**都**实现了;端到端只走了 `put_single_file`。和「speech 路由只在桩上验过」是同一类漏洞。⇒ **加一条网关路由时,要确认被调方真的实现了那个方法**,别只看 proto 声明。
  - ⚠️ 配套发现:`FileUploadData.file_id` 的注释写着「空 = 自动生成」,而 `_saveOne` **总是** `uuid()`,完全无视传入值 —— 所以就算把 `PrepareUpload` 加上,发出去的 id 也会被丢掉,**200 会是个谎**。修的时候必须一起让写路径认这个 id,并且**用和下载路径同一个 `validFileId` 白名单校验**(调用方给的 id 要拼进文件路径,和下载侧一样危险)。

---

## 五、笔记规范

**语言中文。每个服务两份笔记,职责不同,不要混写。**

### (1) 五角度笔记 —— 复习完写(流程 A Step 5)

- **位置**:`notes/NN-服务名.md`(根目录,和旧的组件笔记 1–11 并列)
- **写什么**:这个服务**本身**怎么设计
- **结构**:
  ```
  顶部导语(这篇讲什么、和前面的关系)
  零、一句话定位 + 心智图表
  一~五、五角度(每节内融入面试点)
  ── 深挖专栏 ──(本次 session 真正花力气搞懂的点,独立成节,角度里只留指针)
  六、面试高频题(★ 按面试轮次分层,每题标注「用哪条素材答」)
      - 第 1 层 简历筛:关键词是否扫得懂
      - 第 2 层 HR 初筛:30 秒 pitch
      - 第 3 层 Hiring Manager:架构图 / 技术选型 / 怎么测的 / 最难的 bug / 重做会改什么
      - 第 4 层 懂后端的深挖:限流 / 超时 / 幂等 / 换厂商
  七、本次 Session 我问过的问题(复盘)
  八、项目未实现 / 改进方向(★ 与已实现内容严格分开)
  九、小结自测清单(勾选式)
  ```

### (2) 实现差异笔记 —— 自己实现完写(流程 B 收尾)

- **位置**:`notes/microservices/NN-服务名-diff.md`
- **写什么**:我的 `myim/` 实现 **vs** 老师的 `server/` 原版,**差异**在哪、为什么这么改
- **结构**:
  ```
  零、一句话总结
  一、★ 我修掉的原版缺陷        ← 最有价值,面试主打;必须给出原版代码片段 + 后果 + 我的修法 + 哪个测试守着它
  二、我补的健壮性增强(表格:项 / 原版 / 我的做法 / 为什么)
  三、测试的重写(对比表)
  四、有意保持一致的地方(以及为什么不改)
  五、工程约定上的替换(无优劣)
  六、面试怎么讲这些差异(▎话术)
  七、自测
  ```
- ★ **第四节不能省**:只列「我改了什么」像在挑刺;把「哪些我判断原版是对的、所以保留」写清楚,才体现这是**有判断的取舍**而非无脑改。
- 写之前**必须实际读一遍 `server/` 的对应代码**(含它用到的 `server/common/*.hpp`)再对比,不要凭印象写差异。
- 参考范例:[`notes/microservices/12-fileserver-diff.md`](notes/microservices/12-fileserver-diff.md)

### (3) 面试素材 —— ★ 复习 + 实现都做完之后产出

> **笔记的终点不是知识,是简历和话术。** (1)(2) 是写给自己看的,这一类是写给面试官看的。

- **位置**:`notes/interview/`
- **写什么**(五样):
  1. **30 秒 pitch + 2 分钟 pitch** —— 背到脱口而出。用得最多、最容易被忽视
  2. **架构图** —— 60 秒内能手绘出来的简化版
  3. **技术选型一页纸** —— 为什么 brpc / protobuf / etcd / 为什么某个服务不用 DB
  4. **3~4 个 STAR 故事** —— 最难的 bug / 一次技术取舍 / 一次判断失误
  5. **英文简历 bullet** —— 动词开头、带量化,每个服务 1~2 行
- ⚠️ **红线**:素材里只能写**已实现并验证过**的东西(见第二节铁律 3)。

### 通用约定

- **命名**:`NN-服务名.md` / `NN-服务名-diff.md`。
  ⚠️ 编号**按完成顺序**,不按拓扑顺序。`notes/microservices/README.md` 的索引里 13–17 已预留给 User/Friend/Message/Transmite/Gateway,所以 **SpeechServer = 18**;后续插入的服务继续往后排,**不要去挤占预留号**。
- **标记**:`★` 重点 / `⚠️` 坑或缺陷 / `▎面试话术` 可直接背的答法
- **只留正确结论**:讲解过程中如果我纠正了你、或你举错了例子,笔记里**只写正确结论**,不要记录犯错过程。
- ★ **三档分级(2026-07-31 确立)** —— 讲解和笔记里的每一条发现都要标档,否则我会被一堆等价权重的细节淹掉:

  | 档 | 数量 | 含义 |
  |---|---|---|
  | **A 档** | **每服务 2~3 条,不能更多** | 面试**主动抛**的素材,背到脱口而出。必须同时具备:有量化 / 有反差 / 有修法 |
  | **B 档** | 不限 | 被问到能答就行,理解即可,**不背** |
  | **C 档** | 不限 | 只是读代码时别困惑,**面试永远用不到,可以直接忘** |

  ⚠️ **自测题只能从 A 档出。** 拿 C 档的细节出题 = 讲义测验,不是面试练习(见 Step 4)。

---

## 深度分级(2026-07-28 确立)

目标是**大厂新毕业生岗**,刷题权重压倒项目,所以项目按「**够用 + 完整**」来做,不是每个服务都精雕。

| 服务 | 深度 | 理由 |
|---|---|---|
| **user / message / gateway** | **深挖**(五角度 + 深挖专栏) | 简历主力;面试高频(DB schema 设计、跨服务一致性、鉴权与协议转换) |
| file / speech / friend / transmite | **快速过**(五角度 + 实现 + 笔记,**不做深挖专栏**) | 简历上占不到独立篇幅 |

**「项目够用」的可操作标准 —— 五条全满足即可停:**

1. 能 30 秒说清这个项目是什么
2. 能 60 秒手绘架构图
3. 能答出 5 个「为什么选 X」
4. 有 1 个像样的「最难的 bug」故事
5. 简历上有 2~3 行能打的英文 bullet

★ 真实的 ROI 排序是 **刷题 ≫ 简历 > 项目完整度 > 项目深度**。不要在最后一项上超额投入。

---

## 六、进度

**已完成复习**:1 gflags / 2 gtest / 3 spdlog / 4 etcd / 5 brpc / 6 ES / 7 cpp-httplib / 8 websocketpp / 9 Redis / 10 ODB / 11 RabbitMQ / 12 **FileServer(第一个完整微服务,五角度模板)** / 15 **MessageStoreServer** / 16 **TransmiteServer(2026-08-04,第一个「先复习、实现留后」的服务)** / 18 **SpeechServer(2026-07-28,第一个「依赖外部付费 API」的服务)**;另有 13 短信、14 语音识别已讲解但未出笔记。

⚠️ **13 User / 14 Friend / 17 Gateway 是「先实现、复习留后」** —— 差异笔记都写了,五角度笔记只有 13、14 有,**17 号还欠着**。19 号(部署)不是微服务,按约定不写五角度笔记。

**已完成实现**:`myim/` FileServer(2026-07-26)—— 9 + 20 + 12 项测试全绿;`myim/` SpeechServer(2026-07-28)—— 51 项测试全绿;`myim/` **MessageStoreServer(2026-08-01,2026-08-04 复审补 3 处)—— 41 + 33 + 8 = 82 项全绿**,另有 ASan 关停验证;`myim/` **TransmitServer(2026-08-04)—— 18(单测)+ 11(直连集成)+ 8(端到端)= 37 项全绿**。第一个 **MQ 生产者**,也是第一个「测试必须自己起消费者才能验证产出」的服务。

**★ 七个服务已全部实现,加上部署 —— `myim/` 现在是一个能一条命令起来的完整系统。** 后面三个是 2026-08 之后补的:

| 服务 | 完成 | 测试 | 这个服务第一次带来的东西 |
|---|---|---|---|
| `myim/user` | 2026-08 | 36 + 37 + 9 = **82** + 契约交接检查 | 唯一持有身份的服务;PBKDF2、会话、三档启动门禁 |
| `myim/friend` | 2026-08 | 24 + 38 + 7 = **69** | 第一个有两个被调方的服务;`pair_key` 把「一对好友一个会话」变成数据库不变量 |
| `myim/gateway` | 2026-09-01 提交 | 22 + 38 + 13 = **73** | 唯一对外、唯一有状态的进程;30 条路由一个泛型实现;身份注入在编译期 |
| **`myim/deploy`** | **2026-09-01** | 12 容器全 healthy + **13 项端到端对着容器全绿** | 12 个容器一条命令;**查出 3 个只有从零重建环境才暴露的缺陷**(见「已知的坑」新增 4 条 + [`19-deploy-diff.md`](notes/microservices/19-deploy-diff.md)) |

★ **部署那一步的教训值得单独记住:做完一个服务不等于审完它,而「把环境从零重建一遍」是和「设计它的调用方」并列的第二个最好的复审时机。** 开发机上跑了几个月的绿色测试,一个都没抓到那三个缺陷。

**待办(按顺序)**:

> ⚠️ **顺序跟课件走,不按架构依赖排。** 之前排的「user 优先」是错的 —— `material/` 里的服务课件顺序是 file → speech → message store → **`19.MessageTransmitServer设计与实现.pdf`**,**始终没有 user 的课件**。

1. ~~实现 `myim/message`~~ —— 2026-08-01 完成(Phase 1–6 全部走完)。第一个「全家桶」服务
2. ~~写 MessageServer 的两份笔记~~ —— 完成
3. ~~复习 TransmiteServer + 写 `notes/16-transmite.md`~~ —— 2026-08-04 完成(五角度 + A1 深挖 + `receipt-spec.md` 评审)
4. ~~实现 `myim/transmit`~~ —— 2026-08-04 完成(Phase 0–6 全部走完)
5. ~~实现 `myim/user` / `myim/friend` / `myim/gateway`~~ —— 2026-08 至 2026-09-01 完成
6. ~~部署(课件 23)~~ —— 2026-09-01 完成,Phase 0–6 全部走完
7. **英文简历项目段 + `myim/README.md` 升级成项目级** —— 唯一还没做的一件事。★ 现在有材料了:七个服务 + 一条命令起来的 12 容器 stack、总计 400+ 项测试
8. 补 `notes/17-gateway.md`(网关的五角度笔记,当时「先实现、复习留后」欠下的)
9. ⬜ 可选:让镜像**可从零复现**(多阶段构建)。现在二进制在宿主机构建、`ldd` 收依赖,换台机器就无从下手 —— 也是 arm64(Mac)跑不起来的根本原因。见 [`19-deploy-diff.md`](notes/microservices/19-deploy-diff.md) §七.2

**实现 message 时新做出来、笔记里要写的东西**(都是自己写的、跑过测试的,不是分析出来的):

- `common/breaker.hpp` —— 上游熔断器。注入时钟,8 项状态机单测;**只对传输层失败计数,业务错误不计**。集成测试用桩的 `calls()` 计数器证明:开路后 6 次读请求一次网络调用都没发出。
- **启动门禁按依赖性质分三档**:MySQL 探测失败 → 拒绝启动;ES 索引验不了 → 照常启动但暂停索引(写进 backlog,每 30s 自愈重试),因为**直接写会让 ES 自动建一个猜出来的 mapping,而 mapping 事后改不了**;user 服务 → 完全不设门禁。
- **有序关停** + `Registry::unregister()`(主动摘除,实测 23–94ms,对比租约 TTL 3s)。
- ⚠️ 这一条是**实现时才发现的真 bug**,见下面「已知的坑」新增项:brpc 的 SIGTERM 默认不接管。

**2026-08-04 复审 `myim/message` 查出并已修的 3 处**(设计转发服务时回头审自己的代码,当时它已 80 项测试全绿、已提交):

- **队列/交换机不是 durable、消息不是 persistent** —— broker 重启就全没。已修(四个实体加 `AMQP::durable`,`publish` 走 `Envelope + setPersistent()`,实体名加 `_v2`)。详见「已知的坑」新增项。
- **`validateEnvelope` 给三个 id 都查了长度,`file_id` 漏了一个** —— 超长 → MySQL 1406 → 归 `Reject` → 进死信,而客户端早已收到「发送成功」。已修。
- **文本正文没有长度上限**(`_content` 是 `TEXT`,65,535 字节)—— 同一个静默丢失路径。已修,上限 **8 KiB**。
- ★ **共同点:三条都是「客户端收到成功、消息却进死信或随 broker 消失」。** 测试没抓到是有原因的:**测试覆盖逻辑,不覆盖「broker 重启」这类运维事件,也不会去试超长输入。** 教训 → **做完一个服务不等于审完它,最好的复审时机是设计它的调用方/被调方的时候。**
- 顺带落地:**时间戳改毫秒**(`common/utils.hpp` 的 `nowMs()` 一处决定单位),顺序保证边界写进 `message.proto`。

**回补项**:

- 12 号笔记应补上、同样适用于 FileServer 的三条 —— 实际跑 9 个 worker、峰值内存要 ×9、批量请求串行处理会独占一个 worker。
- 15 号笔记正文尚未逐处回填上面这 3 处改动(顶部已加指针,以 16 号 §四.3 和 15-diff §一.7 为准)。
- 15 号笔记 §A.4 的修复示意代码 **`_channel->reject(tag, true)` 是错的**。AMQP-CPP 的签名是 `reject(uint64_t, int flags)`,实测 `AMQP::multiple=16384 / AMQP::requeue=32768`,所以 `true`(=1)不是任何一个 flag,等于 `requeue=false` —— **行为和注释完全相反,它会丢消息而不是重回队列**。正确写法 `_channel->reject(tag, AMQP::requeue)`。
- ★ **`chat_session_member` 表是借放在 `myim/message` 里的。** 这张表(会话成员)架构上**归属 friend 服务**,message 服务只读它来做授权校验(判断请求者是不是该会话的成员)。因为 friend 服务还没实现,先由 message 服务建表并只读。**等 `myim/friend` 实现后,要把这里换成调用 friend 服务的 RPC,并把建表职责移过去。** 代码里对应位置要留 `TODO(friend-service)` 注释。
