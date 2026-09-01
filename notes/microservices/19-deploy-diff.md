# 19. 后台服务部署 —— 我的实现 vs 原版

> 对比对象:`myim/deploy/`(我的)vs `server/docker-compose.yml` + `server/*/dockerfile` + `server/entrypoint.sh` + `server/depends.sh` + `server/conf/*.conf`(老师的),以及课件 [`23.后台服务器部署.pdf`](../../material/23.后台服务器部署.pdf)。
>
> ⚠️ **这篇没有对应的五角度笔记,而且不该有。** 部署不是一个微服务,它是一层工具 —— 没有 proto、没有数据模型、没有调用链。所以本篇是纯差异笔记,加一节「验证做了什么」。
>
> ★ 这一步**没有写一行业务代码**,却查出了三个缺陷,而三个都有同一个性质:**只有把环境从零重建一遍才会暴露。** 开发机上跑了几个月的绿色测试,一个都没抓到。这是本篇最值钱的一句话。

---

## 零、一句话总结

**12 个容器(5 中间件 + 7 服务),一条命令起来,宿主机上只开 2 个端口。** 13 项端到端测试从宿主机、只经网关的 9000/9001 全绿;容器里的 MySQL 收下 20 个新账号的同时,宿主机原生 MySQL 的 416 行一个没动。

三个 A 档发现:**`ldd | cp` 会漏依赖**、**一个从没被任何文件记录过的 ES 插件**、**「端口开了」不等于「能用了」—— 而这条我自己犯了第二遍**。

---

## 一、★ 我修掉的原版缺陷

### 1.1 ★★ A1:`ldd | cp` 会漏依赖 —— ldd 报告的是「文件」,依赖图要的是「名字」

课件给的收集依赖的方法就是这一句:

```bash
deplist=$( ldd $1 | awk '{if (match($3,"/")){ print $3}}' )
cp -Lr $deplist $2
```

我照这个思路写了第一版,7 个镜像建好,**5 个跑起来,2 个启动即死**:

```
/im/bin/user_server: error while loading shared libraries:
    libcurl.so: cannot open shared object file: No such file or directory
```

`exit 127`,`restart: unless-stopped` 于是变成一秒一次的崩溃循环。

**原因**:`libcpr.so.1`(从源码构建的 HTTP 客户端库,elasticlient 依赖它)的 `DT_NEEDED` 写的是 **`libcurl.so`** —— 无版本号的那个名字,也就是**只有 `-dev` 包才会安装的开发符号链接**。而系统里其他所有东西要的是 `libcurl.so.4`。

```
$ objdump -p libcpr.so.1 | grep NEEDED
   NEEDED    libcurl.so          ← 无版本号
   NEEDED    libstdc++.so.6
```

**为什么 ldd 看不见它**:两个名字在开发机上解析到同一个文件(`libcurl.so.4.7.0`)。`ldd` 本质是 `LD_TRACE_LOADED_OBJECTS=1`,它列的是**加载了哪些对象**,按文件去重 —— 所以 `libcurl.so` 这个名字**在它的输出里根本不出现**:

```
$ ldd user_server | grep curl
    libcurl.so.4 => /lib/x86_64-linux-gnu/libcurl.so.4   ← 只有这一行
```

于是脚本记下了「需要 libcurl4 这个包」,镜像里 apt 装上 `libcurl.so.4`,而**没有人提供 `libcurl.so` 这个名字**。

⚠️ **原版为什么没炸**:因为它不做区分 —— `COPY ./depends/ /lib/x86_64-linux-gnu/` 把宿主机库目录整体倒进镜像,顺手把 dev 符号链接也带上了。**它靠的是「拷得足够粗」,不是「拷得对」。** 一旦哪天有人把这个脚本改得精确一点,这个洞立刻出现。

**我的修法**:不解析 `ldd`,自己用 `objdump -p` **递归走 `DT_NEEDED`,按名字去重**([`deploy/scripts/stage.sh`](../../myim/deploy/scripts/stage.sh))。每一个「加载器将会被问到的名字」都会被访问一次,即使两个名字是一个文件。对 apt 有主的库,记下**包名**交给基础镜像装;对无主的(11 个从源码构建的),按**被要求的那个名字**拷进 `/im/lib`;对「名字 ≠ 文件里的 SONAME」的,生成一条别名记录。

**★ 修完之后连踩两个配套坑,各花一次镜像重建**,都值得单独记住,因为**报错和原报错一字不差**:

| 坑 | 现象 | 原因 |
|---|---|---|
| 符号链接写了**相对**目标 | `libcurl.so: cannot open shared object file`,而文件明明在 | `/im/lib/libcurl.so -> libcurl.so.4` 相对 `/im/lib` 解析,而真库在 `/lib/x86_64-linux-gnu`,**链接是悬空的** |
| 以为 `ldconfig` 能救 | 同上,`ls -l` 看得见链接,`ldconfig -p` 里没有 | **ld.so.cache 按 SONAME 建索引**。ldconfig 打开 `/im/lib/libcurl.so`,从文件里读出 `SONAME=libcurl.so.4`,把条目登记在**那个**名字下 —— 别名在 cache 里**无法表达**,是符号链接还是真拷贝都一样 |

所以最终形态是两条腿:`ldconfig` 管私有库,`LD_LIBRARY_PATH=/im/lib` 管别名 —— **按文件名搜目录是唯一能找到「cache 表达不出来的名字」的查找方式。**

▎面试话术:「课件给的收依赖的办法是 `ldd | awk | cp`。我照着写,7 个服务 5 个能跑、2 个启动就报 `libcurl.so` 找不到。原因是 `ldd` 列的是**加载了哪些文件**,而依赖图要的是**名字**:有个从源码构建的库 DT_NEEDED 写的是无版本号的 `libcurl.so`,那是 dev 包的符号链接;它和 `libcurl.so.4` 在开发机上是同一个文件,所以 ldd 按文件去重,那个名字一次都没出现过。修法是自己用 objdump 递归走 DT_NEEDED、**按名字**去重。有意思的是**原版没炸,但不是因为它对** —— 它把整个 `/lib/x86_64-linux-gnu` 倒进镜像,顺手带上了 dev 链接。它靠的是拷得够粗。」

### 1.2 ★★ A2:一个从没被任何文件记录过的依赖 —— ES 的 IK 中文分词插件

用户索引把 `nickname` 和 `description` 声明成 `text` + `ik_max_word`([`user/source/user_index.hpp:35`](../../myim/user/source/user_index.hpp))。IK 是中文分词器,而中文正是「按空格切词」完全没用的场合。

**`analysis-ik` 是一个插件。** 它几个月前被手装在开发机的 ES 上,**仓库里没有任何一个文件提到过这件事** —— 不在 README、不在 conf、不在 CMake、不在任何笔记里。所以针对那台机器跑的每一次测试都是绿的。

干净容器里:

```
failed to create index chat_im_user: 400 {"error":{...
  "reason":"Custom Analyzer [ik] failed to find tokenizer under name [ik_max_word]"}}
elasticsearch index chat_im_user could not be prepared;
  starting with indexing paused, search will be unavailable until it recovers
```

★ **而这条的下半段是好消息:启动门禁完全按设计工作了。** 当初给 ES 定的档是「索引验不了 → 照常启动,但暂停索引,写 backlog,每 30s 自愈重试」,理由是「一个搜不到的账号比一个不存在的账号好」。这是那个论证**第一次被真实故障检验**:

| | 实测 |
|---|---|
| 服务是否启动 | ✅ 起来了,7 个服务全 healthy |
| 端到端测试 | ✅ 13 项全绿 —— **唯一坏掉的东西是搜索** |
| 20 个新账号 | 全部落进 `user_index_backlog`,一个没丢 |
| 装上插件后 | **20 秒内自愈**:索引建好、backlog 清零、`docs.count=20` |

**我的修法**:[`deploy/Dockerfile.elasticsearch`](../../myim/deploy/Dockerfile.elasticsearch) —— ES 镜像自己构建,把插件装进去。

⚠️ **插件版本必须和 ES 版本严格相等,到 patch 位。** 所以我的 tag 是 **7.17.21**(开发机上跑的版本),不是课件的 7.17.18 —— 因为能配开发机的那个插件版本就是 7.17.21。

⚠️ 原版的做法是 compose 里挂 `./middleware/es/plugins:/usr/share/elasticsearch/plugins`,把插件目录从宿主机挂进去。那是同一个想法的脆弱版:插件成了宿主机上一份没人管的状态,而不是镜像的一部分。

▎面试话术:「容器化的时候发现搜索起不来:用户索引用了 IK 中文分词器,而 IK 是个插件,几个月前手装在我开发机上,**仓库里没有一个文件记录过这件事**。这是那类只有把环境从零重建才会暴露的依赖。让我比较满意的是它的失败形状:用户服务当初的启动门禁分了三档,ES 这一档是『照常启动、暂停索引、写 backlog、30 秒重试』。这次是那个设计第一次被真实故障检验 —— 服务起来了,端到端 13 项全绿,20 个账号一个没丢,**唯一坏掉的是搜索**;插件装上之后 20 秒自愈,backlog 清零。当时那个决定的理由是『搜不到的账号比不存在的账号好』,现在有数据了。」

### 1.3 ★★ A3:`nc -z` 的就绪探测是假的 —— 而我自己犯了同一个错的第二遍

原版用一个挂进容器的 `entrypoint.sh` 轮询端口:

```bash
wait_for() { while ! nc -z $1 $2; do echo "waiting for $1:$2"; sleep 1; done }
```

**问题:端口开了 ≠ 服务能用了。**

- MySQL 官方镜像会先起一个**临时服务器**跑 `/docker-entrypoint-initdb.d` 里的建表脚本 —— 那个临时服务器**端口是开的**。探测通过 → 服务连上一个**还没有表**的库。
- ES 的 9200 开着,但 cluster status 可能还是 `red`,索引一个都建不了。

**我的修法**:compose `healthcheck` + `depends_on: condition: service_healthy`,**每个依赖问一个真正的就绪问题**:

| 依赖 | 我的探测 | 为什么不用更简单的 |
|---|---|---|
| mysql | 用**应用账号**登录**应用库**执行 `SELECT 1` | `mysqladmin ping` 会在 init 脚本跑完之前就返回成功 |
| elasticsearch | `_cluster/health` 是 `green` **或 `yellow`** | 单节点集群按定义永远是 yellow(副本无处安放),等 green 等到死 |
| etcd | `etcdctl endpoint health`(exec 形式) | 这个镜像里没有 shell 可以跑 shell 形式 |
| rabbitmq | `rabbitmq-diagnostics check_port_connectivity` | 见下面 ⚠️ |
| 7 个自己的服务 | **bash 的 `/dev/tcp`** | 镜像里不用装 nc、不用装 curl,一个字节都不加 |

**这一条最有意思的地方不是我改对了,是我第一版也改错了。**

⚠️ 我的 rabbitmq healthcheck 第一版写的是 `rabbitmq-diagnostics -q ping`。**它只证明 Erlang 节点活着,不证明 5672 在收 AMQP 连接。** 完整 `down` 之后重新 `up`,rabbitmq 报 healthy,transmit 和 message 起来去 declare:

```
failed to declare dlx exchange chat_im_msg_dlx_v2: Connection refused
```

而 MQ 封装把 declare 失败当致命错误(这是[`15-message-diff`](15-message-diff.md) 里记过的设计:声明失败 = `abort()`)。于是两个服务**崩溃循环**,`docker compose up --wait` 直接判失败。

★ **教训不是「rabbitmq 要用哪个命令」,是这个**:我在同一个文件里,一边写注释批评别人的 `nc -z` 太弱,一边写了一个一样弱的探测。**「端口开了 ≠ 能用了」不是一条可以套用的规则,它是一个必须对每个依赖分别回答一次的问题。** 五个中间件,五个不同的答案。

▎面试话术:「课件用 `nc -z` 轮询端口来控制启动顺序,这个探测是假的:MySQL 会先起一个临时服务器跑建表脚本,那个临时服务器端口是开的,所以探测通过时库里还没有表。我改成 compose healthcheck,每个依赖问一个真正的就绪问题 —— MySQL 是用应用账号登录应用库、ES 是 cluster health 收 green 或 yellow(单节点永远 yellow,等 green 会挂死)。**但我第一版的 RabbitMQ 探测用了 `diagnostics ping`,犯的是同一个错** —— 它只证明 Erlang 节点活着,5672 还没在收连接,两个服务 declare 拿到 Connection refused 就崩溃循环了。所以真正的教训是:『端口开了不等于能用』不是一条规则,是一个**对每个依赖都要单独回答一次**的问题。」

### 1.4 ★ 31 处硬编码的宿主机 IP

原版把部署机的 LAN 地址 `10.0.0.235` 写死在:

| 位置 | 处数 |
|---|---|
| `docker-compose.yml` 的 7 条 entrypoint | 7 |
| `conf/*.conf`(registry / mysql / redis / es / mq / access_host) | 24 |
| **合计** | **31** |

**四个后果**,前两个是设计问题,后两个是使用问题:

1. **12 个中间件端口必须全部 publish 到宿主机** —— 否则容器按宿主机 IP 访问不到它们。
2. **容器之间的流量绕出网桥、经过宿主机、再回来** —— 明明有 compose 内置 DNS 不用。
3. 换一台机器部署要改 31 处。
4. **和宿主机上原生装的中间件抢端口** —— 我这台机器上 MySQL / Redis / RabbitMQ / etcd / ES 全是原生装的,按原版的做法这个 stack 根本起不来。

**我的修法**:容器间一律用 compose 服务名(`mysql` / `etcd` / `user`),**只 publish 网关的 9000 和 9001**。

**守着它的证据**(这条特别好验证):端到端测试跑完之后

```
容器 mysql:  users 20   messages 1   sessions 7      ← 这次 e2e 造的
宿主机 mysql: users 416                              ← 一行没动
```

同一台机器上两个 MySQL、两个 ES 同时在跑,互相看不见。**「开发环境照常用」不是附带好处,它就是这个决定要买的东西。**

### 1.5 ★ 配置是手抄七份,不是生成的

原版:7 个 conf 文件手工维护,部署地址各自写。**两个成本**:换部署要编辑 7 个文件;哪天改了 6 个漏了 1 个,**差异是看不出来的** —— 直到某个服务悄悄连上了错的机器。

**我的修法**:[`deploy/scripts/make-conf.sh`](../../myim/deploy/scripts/make-conf.sh) —— 开发机上我自己的 `myim/<svc>/<svc>.conf` **是唯一真相**(口令、超时、上限全在里面),脚本只重写**地址**那几行。所以:

- 开发时调好的一个上限,就是上线的那个上限 —— 不存在「两份配置漂移」。
- `.env`(compose 用的建库凭据)是**从生成出来的 conf 里读回来的**,所以「MySQL 用什么凭据建库」和「服务用什么凭据登录」**构造上不可能不一致**。
- `file` / `speech` 两个服务开发时根本没有 conf(跑默认值),它们的容器 conf 由脚本内联的模板生成 —— 仍然是生成的,而不是手工多出来两个文件。

### 1.6 ★ 把宿主机的系统库倒进镜像的系统库目录

原版 dockerfile:

```dockerfile
COPY ./depends/ /lib/x86_64-linux-gnu/
```

`depends/` 是 `ldd` 收集来的**全部**依赖,包括 `libc.so.6`、`libstdc++.so.6`、`libssl.so.3`。**直接覆盖基础镜像自带的版本。** 这套做法能work,靠的是「宿主机和镜像恰好是同一个 Ubuntu 版本」这个偶然事实;版本一分开,失败方式非常难查(动态链接器加载了宿主机的 libc,但 `ld.so` 是镜像的)。

**我的修法**:两类分开 ——

- **apt 有主的**(44 个包)交给基础镜像 `apt-get install`。包列表由同一次 `DT_NEEDED` 走查生成,写进 [`runtime-packages.txt`](../../myim/deploy/runtime-packages.txt),**不可能和二进制真正需要的东西漂移**。
- **apt 无主的**(11 个,从源码构建:etcd-cpp-apiv3 / elasticlient / cpr / AMQP-CPP / redis-plus-plus / ODB 运行时,以及和发行版 OpenSSL 3 并存的 OpenSSL 1.1、和 jsoncpp 25 并存的 jsoncpp 1.8.4)进 **`/im/lib`** —— 私有目录**不可能意外遮蔽系统库**。

⚠️ **自己踩的坑,而且后果正好是这条要防的事**:`dpkg` 的文件数据库记的路径是 `/lib/x86_64-linux-gnu/libc.so.6`,而 `readlink -f` 给出的是 `/usr/lib/x86_64-linux-gnu/libc.so.6`(这个发行版上 `/lib` 是指向 `/usr/lib` 的符号链接)。只拿解析后的路径去问 dpkg → **「没有任何包拥有 libc.so.6」** → 于是脚本高高兴兴地**把宿主机的 libc 拷进了镜像**,正是这一节要避免的事。要查 4 种路径形式(原路径 / 解析后 / 各去掉 `/usr` 前缀)才对。

现象上的提示是数字:`file` 服务的私有库从 1 个变成 7 个。**「多拷了几个库」在日志里长得像成功。**

### 1.7 ★ 七份几乎相同的 dockerfile

原版每个服务一个 dockerfile。我 md5 了一遍:**7 份互不相同** —— 不只是二进制名字不同。

这和网关那 28 份 HTTP handler 是同一个问题([`17-gateway-diff.md`](17-gateway-diff.md) §1.1):拷贝之间一致的时候是一致地对(或错),不一致的时候差异是隐形的,而「改了 6 个」和「改了 7 个」在 review 里长得一模一样。

**我的修法**:一份 [`Dockerfile.service`](../../myim/deploy/Dockerfile.service) 管全部 7 个。per-service 的东西只剩两样,而且都在别处:**二进制**是构建上下文目录(`stage/<svc>/`),**命令行**在 compose 里 —— 和它的端口、依赖写在一起,而不是埋在某个镜像层里。

### 1.8 ★ 一条资源限制都没有

原版 compose:`mem_limit` / `cpus` / `deploy.resources` **零处**。

而这台机器上有现成的证据:开始做这件事之前查环境,发现**原生 ES 在 2026-08-31 16:24 被 OOM killer 杀掉了**:

```
elasticsearch.service: Active: failed (Result: oom-kill)
Out of memory: Killed process 1139 (java) total-vm:5838768kB
```

原因就是 **ES 7 不显式设 heap 时按「物理内存的一半」自动取**,当时机器 3.8 GB → 它要 1.9 GB。

**我的修法**:每个容器一个 `mem_limit`;ES 额外 `ES_JAVA_OPTS=-Xms512m -Xmx512m`。

★ **两者都要,而且分工不同**:`mem_limit` 是天花板,`-Xmx` 是**别去撞天花板**。只设 `mem_limit` 不设 `-Xmx` 依然会死 —— **ES 读的是宿主机的物理内存,不是容器的 limit**,所以它照样会去申请一半。

实测 12 个容器空载合计 **~530 MB**(ES 193 / rabbitmq 113 / mysql 44 / 7 个服务合计 ~148 / etcd 25 / redis 3)。

### 1.9 ★ 把宿主机的 nc 二进制搬进容器

课件是 compose 挂载 `./nc:/bin/nc`;repo 里的 dockerfile 是 `COPY ./nc /bin/`,而 `depends.sh` 还额外把 nc 自己的依赖库也收了一遍。两种都是「把宿主机的一个可执行文件搬进容器」,而它存在的唯一理由是那个轮询端口的 wrapper 脚本要用它。

**我的修法**:探测用 **bash 的 `/dev/tcp`**,镜像里不加任何东西。而且既然启动顺序交给了 healthcheck,**那个 wrapper 脚本连带 nc 一起不需要了** —— 这是这次改动里删掉东西最多的一处。

### 1.10 release 模式把日志写进容器内的文件

原版 `conf/*.conf` 是 `-run_mode=true` + `-log_file=/im/logs/xxx.log`,即**release 模式写文件**。在容器里的后果:`docker logs` **什么都看不到**,查日志得靠那个 bind mount 或者 exec 进去。

**我的修法**:容器里一律 `--run_mode=false` → 写 stdout → `docker logs` 直接可读。这也是容器的惯例做法(日志交给运行时收集,而不是进程自己管文件)。

⚠️ 顺带一处**课件和它自己的代码不一致**:课件正文那份配置示例写的是 `-run_mode=false`,**同时**给了 `-log_file=/im/logs/file.log` —— 而 debug 模式根本不看 `log_file`,所以那个挂出来的 logs 目录会是空的。repo 里的 conf 是 `true`。**两处对不上。**

### 1.11 ★ etcd 的 advertise 地址是 `0.0.0.0`

原版:`ETCD_ADVERTISE_CLIENT_URLS=http://0.0.0.0:2379`。

advertise 是 etcd **告诉别人「来这里找我」的地址**,通配符不是任何东西能拨的地址。单节点侥幸不炸(没人需要被告知),但这是个一加节点就出事的写法。我的:`http://etcd:2379`。

### 1.12 ★ 密钥的位置

语音厂商的密钥是全项目唯一一个没有 conf 文件承载的凭据。我把它 **mount** 进容器(`secrets/speech/secret.txt`,只读),**不 COPY** —— 写进镜像层的密钥,即使后面一层删掉它,**它还在那一层里**,`docker save` 一导出就在。

### 1.13 `-mysql_cset=utf8`

课件配置里的连接字符集是 `utf8`,也就是 `utf8mb3`,**每字符最多 3 字节,存不了 emoji**。而且失败发生在**连接**层(errno 1366),所以列是 utf8mb4 也救不了。IM 项目里昵称和签名正是用户放 emoji 的地方。我的建库脚本显式 `utf8mb4` + `utf8mb4_0900_ai_ci`,conf 里 `--mysql_cset=utf8mb4`;实测 8 张表的 `TABLE_COLLATION` 全是 `utf8mb4_0900_ai_ci`。

---

## 二、我补的健壮性增强

| 项 | 原版 | 我的做法 | 为什么 |
|---|---|---|---|
| 容器用户 | root | 非 root(`im`,uid 1000) | 最低绑定端口是 9000,不需要 root。⚠️ `chown` 必须在**镜像里**做:Docker 用镜像目录**初始化命名卷并继承其属主**,`/im/data` 在镜像里是 root 的 → 服务写不了数据卷,而错误在第一次上传时才出现,不是启动时 |
| ES 镜像 | 挂宿主机 plugins 目录 | 自建镜像装插件 | 插件是镜像的一部分,不是宿主机上一份没人管的状态 |
| 关停宽限 | 默认 10s | `stop_grace_period: 30s` | 服务在 SIGTERM 上要摘 etcd、排空在途 RPC、关 MQ 信道。10s 砍掉的正是**辛苦做出来的有序关停** |
| schema | 6 个手写 `.sql` | 从 ODB 生成的 8 个文件拼装([`make-sql.sh`](../../myim/deploy/scripts/make-sql.sh)) | schema 的真相在 `myim/odb/*.hxx`。手抄一份到部署目录 = 加一列就漂移 |
| 数据卷 | bind mount 到 `./middle/...` | 命名卷 | 属主/权限不跟宿主机 uid 纠缠;`docker compose down` 不会误删 |
| 重启策略 | `restart: always` | `restart: unless-stopped` | `always` 会在 `docker stop` 之后也把容器拉回来 |
| 构建上下文 | 服务目录(含 `build/`) | `stage/<svc>/`,只有 bin + lib + 别名清单 | 否则每次构建都把整个构建目录(`.o`、生成的 `.pb.cc`)发给 daemon |
| 一键起 | 手工按顺序 | [`up.sh`](../../myim/deploy/scripts/up.sh):生成配置 → 拼 schema → 暂存 → 构建 → `up --wait` | 顺带把宿主机的 `vm.max_map_count` 抬上去 —— **ES 容器起不来的必要条件,课件完全没提** |
| e2e 覆盖层 | — | [`docker-compose.e2e.yml`](../../myim/deploy/docker-compose.e2e.yml) | 测试要 2 秒的会话复检,生产要 5 分钟。**测试用的松配置不能进生产 compose** |

---

## 三、验证做了什么

原版这一层**没有任何验证**(`server/` 下没有部署相关的测试或检查脚本)。这里逐条列我实际跑出来的证据 —— 部署的「测试」不是单元测试,是可复现的观察:

| 里程碑 | 实测 |
|---|---|
| `docker compose config` | ✅ 通过 |
| 单服务镜像 | ✅ `file`:33 个动态库全解析,0 缺失 |
| 5 个中间件 healthy | ✅ 约 30s |
| **宿主机端口** | ✅ 只有 9000 / 9001 是这个 stack 的;3306 / 6379 / 5672 / 9200 / 2379 仍属宿主机原生进程 |
| 建库 | ✅ 8 张表,`TABLE_COLLATION` 全 `utf8mb4_0900_ai_ci` |
| 服务注册 | ✅ 6 个服务在**容器 etcd** 里,地址是容器名(`user:10005`…);**网关不在里面**(它从不注册) |
| **端到端** | ✅ **13/13 全绿**,从宿主机跑 `gateway_client`,只知道 `127.0.0.1:9000/9001` |
| 数据隔离 | ✅ 容器 MySQL 20 用户 / 宿主机 MySQL 416 用户,后者一行没动 |
| MQ 持久化 | ✅ `rabbitmqctl list_queues name durable` → `chat_im_msg_queue_v2 true`、`chat_im_msg_dlq_v2 true` |
| IK 分词器 | ✅ `_analyze` 实测「中文分词测试」切成 中文 / 分词 / 测试 |
| ES 自愈 | ✅ 装上插件后 20s 内建索引、backlog 20 → 0、`docs.count=20` |
| **SIGTERM 有序关停** | ✅ `docker stop friend` → etcd key **1685 ms** 消失(租约 TTL 是 3s),日志有完整序列:`shutdown requested` → `service withdrawn` → 1s 宽限 → `Server is going to quit` → `friend service stopped` |
| 完整重来 | ✅ `down` → `up.sh` 一条命令,12 个容器全 healthy,约 2 分钟 |
| 内存 | ✅ 12 容器空载 ~530 MB |

★ **「SIGTERM 有序关停」这一条是补上了一笔旧账。** [`WORKFLOW.md`](../../WORKFLOW.md) 的已知坑里记着:brpc 的 `--graceful_quit_on_sigterm` 默认是 `false`,而 `docker stop` 发的就是 SIGTERM,所以「辛苦写的有序关停在真实部署里一次都不会执行」。那条当时是在集成测试里发现的、靠 `SetCommandLineOptionWithMode` 修的 —— **今天是它第一次在真正的 `docker stop` 下被验证。** 1685 ms 摘除 vs 3s 租约,数字对得上。

---

## 四、有意保持一致的地方(以及为什么不改)

| 项 | 原版怎么做 | 我为什么保留 |
|---|---|---|
| **基础镜像 `ubuntu:22.04`** | 一致 | 和开发机同一个发行版,是「apt 装运行时包 + 拷私有库」能成立的**前提**。换基础镜像 = 44 个包名重新对一遍 |
| **宿主机构建、二进制拷进镜像** | 一致(不做多阶段构建) | 构建环境要 brpc(源码编译,很久)、protobuf、ODB、AMQP-CPP、etcd-cpp-apiv3、elasticlient。做成 builder 镜像是另一个项目的工作量,而且这台机器上的构建环境本来就是一次性搭好的。★ **代价我认:别人 clone 下来跑不了 —— 见 §六.2** |
| **一个服务一个容器,一份 compose 管全部** | 一致 | 这就是对的粒度 |
| **conf 挂载,不烤进镜像** | 一致 | 换配置不用重建镜像;而且口令不进镜像层 |
| **端口号沿用**(9000/9001/10001–10006) | 一致 | 换掉对已有客户端是破坏性变更,换不来任何东西 |
| **数据目录挂出容器** | 一致(我换成命名卷) | 文件服务的字节、MySQL 的数据必须比容器活得久 |
| **`/im` 作为容器内根目录** | 一致 | 是个清楚的约定,没有更好的理由去换 |
| **中间件用官方镜像 + 环境变量配置** | 一致 | 除了 ES 必须自建(插件) |

---

## 五、工程约定上的替换(无优劣)

| 项 | 原版 | 我的 |
|---|---|---|
| 目录 | `server/`(compose 和服务目录混在一起) | `myim/deploy/`(部署自成一个目录) |
| compose 版本 | `version: "3.8"` | 省略(compose v2 已忽略该字段),用 `name: myim` |
| 容器名 | 显式 `container_name` | 默认 `myim-<svc>-1`,不占用全局名字空间 |
| 服务名 | `file_server` / `transmite_server` | `file` / `transmit`(服务名同时是 DNS 名,`file:10002` 比 `file_server:10002` 短且不冗余) |
| 依赖收集 | `depends.sh`(7 个服务写 7 遍) | `stage.sh`(一个循环) |
| compose 工具 | 单独下载的 `docker-compose` v2.13 二进制 | `docker-compose-plugin`(`docker compose` 子命令) |
| 安装 docker | `apt-key add`(22.04 已废弃) | `/etc/apt/keyrings` + `signed-by=` |
| 注释语言 | 中文 | 英文 |

---

## 六、面试怎么讲这些差异

▎**30 秒版**
> 「整套系统是 12 个容器 —— 5 个中间件加 7 个服务 —— 一条命令起来,宿主机上只开网关的两个端口,其余全走 compose 内网的 DNS 名。这一步没写业务代码,但查出了三个只有把环境从零重建才会暴露的缺陷:课件给的 `ldd | cp` 收依赖漏了一个库、一个从没被任何文件记录过的 ES 中文分词插件、以及 `nc -z` 那种就绪探测是假的。13 项端到端测试对着容器跑全绿,而且跑的时候宿主机上原生装的 MySQL 一行数据都没动。」

▎**「你觉得容器化最有价值的地方是什么」**(A1 + A2 合起来讲)
> 「不是部署方便,是**它会替你审一遍你以为自己知道的依赖**。我这个项目在开发机上所有测试都是绿的,搬进干净容器立刻死两个服务:一个是 `ldd` 收依赖时漏了个名字 —— 有个从源码构建的库 DT_NEEDED 写的是无版本号的 `libcurl.so`,那是 dev 包的符号链接,它和 `libcurl.so.4` 在开发机上是同一个文件,所以 ldd 按文件去重,那个名字一次都没出现;另一个是 ES 的中文分词插件,几个月前手装在开发机上,**仓库里没有一个文件提到过它**。这两个都不是新写的 bug,是**一直存在但被开发机掩盖的事实**。」

▎**「讲一个你自己犯的错」**(A3,这条最好用)
> 「我在改课件那个 `nc -z` 端口轮询的时候。它是假的就绪探测 —— MySQL 官方镜像会先起一个临时服务器跑建表脚本,那时端口已经开了,所以探测通过时库里还没有表。我改成 compose healthcheck,给 MySQL 写的是『用应用账号登录应用库执行 SELECT 1』,给 ES 写的是『cluster health 收 green 或 yellow』—— 单节点永远是 yellow,等 green 会挂死。**然后我给 RabbitMQ 写了 `diagnostics ping`,犯了完全一样的错。** 它只证明 Erlang 节点活着,5672 还没开始收连接,两个服务 declare 拿到 Connection refused,而我的 MQ 封装把 declare 失败当致命错误,于是崩溃循环。所以真正的教训是:『端口开了不等于能用』**不是一条能套用的规则,是一个必须对每个依赖单独回答的问题** —— 五个中间件,五个不同的答案。」

▎**「你的启动门禁怎么设计的」**(A2 的延伸,含量化)
> 「按依赖的性质分三档,不是一刀切:MySQL 探测失败拒绝启动;ES 索引验不了照常启动但暂停索引、写 backlog、每 30 秒重试;用户服务完全不设门禁。ES 那一档当时的理由是『一个搜不到的账号比一个不存在的账号好』—— 而容器化那次是它第一次被真实故障检验:插件缺失,服务全起来了,端到端 13 项全绿,20 个账号全落进 backlog 一个没丢,**唯一坏掉的是搜索**;插件补上之后 20 秒自愈,backlog 清零。网关是唯一**完全不该有**门禁的:它是每个客户端都依赖的那个进程,让它『六个依赖缺一个就起不来』完全反了。」

▎**「这个部署能上生产吗」**(必须诚实)
> 「不能,缺三样硬的:**没有 TLS**,网关是 HTTP,会话 id 明文过网;**没有 CI**,镜像是我本机构建的,没有多阶段构建,别人 clone 下来跑不起来;**单副本**,而且网关**结构上**不能多副本 —— 连接表在进程内存里,一条通知只有持有那个 socket 的实例能投递。前两个是工作量,第三个是设计问题,要么加广播频道要么一致性哈希把用户钉到固定网关。**这三条我分析出来了,都没有实现。**」

---

## 七、★ 已知的缺口(我分析出来的,不是我修掉的)

> ⚠️ 铁律 3:这一节里的东西**一件都没做**。

1. ⬜ **没有 TLS。** 网关是 HTTP + `asio_no_tls`,会话 id 明文过网。这是这套东西离生产最远的一条。
2. 🔶 ~~没有 CI,镜像不可从零复现。~~ —— **2026-09-01 已写(见附录 A)**,但 **arm64 那一半尚未被任何东西验证过**。两条路径现在并存:`Dockerfile.service`(宿主机构建,快,架构锁死)和 `Dockerfile.build`(镜像内构建,慢,任意架构)。
3. ⬜ **单副本。** 7 个服务都是 1 个实例。file 服务**结构上**不能加副本(第二个副本没有第一个的文件),网关也不能(连接表在内存里)。剩下 5 个可以,但没配。
4. ⬜ **没有指标、没有日志收集、网关没有 `/health`。** 唯一对外的进程,却没有给负载均衡用的健康端点。日志现在只是 `docker logs`,没有轮转、没有集中。
5. ⬜ **`restart: unless-stopped` 会掩盖崩溃循环。** 一个反复起不来的服务会一直被拉起来,没有任何东西报警 —— 我自己就是靠 `docker compose ps` 里的 `Restarting (127)` 才看见的。
6. ⬜ **没有密钥管理。** `.env` 和 `conf/*.conf` 是宿主机上的明文文件(gitignored)。真做法是 docker secrets 或外部 KMS。
7. ⬜ **没有备份和恢复演练。** 命名卷里有 MySQL 的数据,没有任何备份路径,更没验证过恢复。
8. ⬜ **单机,没碰编排。** 没有 k8s、没有滚动发布、没有多机。
9. ⬜ **`docker-compose.e2e.yml` 的存在本身是个信号。** 端到端测试需要 2 秒的会话复检、需要 speech 缺席,这两件事都要手工摆布。没做成一个 `make e2e` 那样一键可复现的东西。
10. ⬜ **ES 的 mapping 仍然是事后改不了的。** 这次是插件缺失导致索引建不出来,所以「改 mapping」的问题没暴露 —— 但它还在:mapping 一旦建立就不能改,而 `Dockerfile.elasticsearch` 里那个插件版本和 mapping 是绑死的。

---

---

## ★ 附录 A:一个镜像,任何架构(2026-09-01 追加)

> 起因是一个很自然的问题:「镜像已经生成好了,是不是再生成一个 arm 版本就能在 Mac 上跑?」
> 答案是**不能**,而弄清为什么不能,把 §七.2 那条缺口从「知道欠着」变成「已经补了」。

### A.1 ★★ 「重新 build 一个 arm64 版本」是做不到的,而且原因不在 buildx

`Dockerfile.service` 不编译任何东西 —— 它 `COPY` 的是这台 x86 机器上编出来的 ELF,加上 `stage.sh` 从这台 x86 宿主机收来的 11 个 `.so`。

所以 `docker buildx build --platform linux/arm64` 会**老老实实打一个标着 arm64、里面装着 x86-64 二进制的镜像**,跑起来 `exec format error`。

▎**一句话**:**交叉构建镜像 ≠ 交叉编译二进制。** 只要 `COPY` 的是宿主机产物,加多少 `--platform` 都没用。

修法只有一个方向:**让编译发生在镜像里**([`Dockerfile.build`](../../myim/deploy/Dockerfile.build))。这也正好把「镜像不可从零复现」一起修掉 —— 两个问题其实是同一个。

### A.2 ★ 交付形态:七个服务合成**一个**镜像

镜像里放全部七个二进制,compose 给每个容器同样的 `image:`、不同的 `command:`。

| | registry 占用 | 交付 |
|---|---|---|
| 七个镜像(每个一个服务) | 共享基础层 + 各带 ~180 MB ≈ **1.4 GB** | 七个 tag |
| **一个镜像装七个二进制** | **≈ 950 MB**,存一次拉一次 | **一个 tag** |

一个 tag 更小**而且**更好交付,这种情况不多。

★ **schema 也在镜像里。** 一个一次性容器把 `/im/sql` 拷进卷,MySQL 把那个卷当 initdb 目录读 —— 所以 [`docker-compose.published.yml`](../../myim/deploy/docker-compose.published.yml) 不需要仓库里的任何 `.sql`,而且 schema 和二进制出自同一次 ODB 编译,**构造上不可能对不上**。

### A.3 ★★ 让「多架构」成立的那一个设计:依赖走查搬进镜像

`stage.sh` 的 DT_NEEDED 走查(§1.1)有一个隐含前提:**它问的是宿主机的 dpkg**。所以它天生锁死在宿主机架构上。

[`collect-runtime.sh`](../../myim/deploy/collect-runtime.sh) 是同一套逻辑,但**跑在 build 阶段内部** —— 那里 dpkg 和二进制的架构**由构造保证一致**。运行时包列表、私有库、别名清单三样全是当场算出来的,不是记下来的。

★ 这是整件事的枢纽:**同一份 Dockerfile 在 amd64 上算出 amd64 的答案,在 arm64 上算出 arm64 的答案,没有一处写着架构。**

### A.4 ★★ 三个「从源码编」顺手消掉的东西

| | 原来 | 之后 | 为什么非改不可 |
|---|---|---|---|
| **OpenSSL** | 手装的 `libmysqlclient-21.so`(无主、非标准 SONAME)要 1.1,发行版的要 3 —— **一个进程两个 OpenSSL** | 用发行版 `libmysqlclient21`(链 OpenSSL 3),1.1 整个不需要 | **22.04 的 arm64 仓库里没有 `libssl1.1`** |
| **jsoncpp** | 1.8.4(SONAME `.19`)和 1.9.5(SONAME `.25`)并存 | 只有发行版的 1.9.5 | 见下 |
| **ODB** | 手装 2.5.0,编译器是 GCC 插件 | **apt 的 2.4.0**,编译器和运行时都有,两个架构都有 | 不改就得为两个架构各编一次 GCC 插件 |

★ **jsoncpp 那条查出了病因,不只是症状。** elasticlient 默认 `add_subdirectory` 它**自带的 cpr 和 jsoncpp 子模块** —— 这极可能就是开发机上那个「`libelasticlient.so` 的 DT_NEEDED 写着 `libjsoncpp.so.19`,却引用只有 `.25` 导出的符号」的来源(那条记在 13 号笔记的用户服务里,当时只知道现象)。加上 `USE_ALL_SYSTEM_LIBS=ON` 之后,cpr 一份、jsoncpp 一份。

★ **ODB 那条是最大的简化,而且是**试**出来的**:我不是假设 2.4 能用,是起一个干净容器装 apt 的 odb 2.4、拿 `myim/odb/*.hxx` 真跑一遍 —— **32 个文件全部生成,零报错**;又逐个查了代码用到的 `odb::recoverable` / `object_changed` / `object_already_persistent` / `mysql::*` 在 2.4 头文件里都在。**先做那个五分钟的实验,省掉了给两个架构各编一次 GCC 插件。**

⚠️ 代价要写清楚:**镜像里的 ODB 是 2.4.0,开发机上是 2.5.0。** 生成的代码和运行时在镜像内自洽,但那不是同一个版本 —— 这是有意接受的差异,不是没注意到。

### A.4.1 ★★ 第四样:源码树一直靠一个手装库的头文件布局活着

`common/es.hpp` 写的是 `#include <json/json.h>`。在这台机器上它能解析,因为 `/usr/include/json/json.h` 存在 —— 而 `dpkg -S` 说**没有任何包拥有它**:那是手装的 jsoncpp 1.8.4 留下的。

发行版的 `libjsoncpp-dev` 把头文件装在 **`/usr/include/jsoncpp/json/`**,所以它还附了个 pkg-config 文件说 `-I/usr/include/jsoncpp`。干净容器里:

```
/myim/common/es.hpp:11:10: fatal error: json/json.h: No such file or directory
```

**修法**:build 阶段 `-DCMAKE_CXX_FLAGS="$(pkg-config --cflags jsoncpp)"` —— **问 pkg-config,不写死路径**,布局再变一次也还是对的。

★ **这条和 A.2(ES 的 IK 插件)是同一类,而且更隐蔽。** 插件缺失至少会在运行时喊出来;这个是**编译期**才暴露,而在开发机上永远不会暴露 —— 因为那台机器上恰好有个没人记得装过的库,把头文件放在了源码期待的位置。⇒ **「它在我机器上能编」和「它的依赖被记录下来了」是两件事。**

### A.5 CI:两个原生 runner,而不是一次 `--platform amd64,arm64`

一条 `--platform linux/amd64,linux/arm64` 命令会让其中一个架构在 QEMU 下编 —— brpc 和 gRPC 在模拟下是**十小时级**。

[`.github/workflows/images.yml`](../../.github/workflows/images.yml):`ubuntu-24.04` 和 `ubuntu-24.04-arm` 各**原生**建一个架构、按 digest 推上去,再用 `docker buildx imagetools create` 把两个 digest 合成**一个 manifest list**。ES + IK 那个镜像反过来用一次多平台构建就够 —— 那里**没有编译**,插件是个 jar,基础镜像本身就是多架构的,没有模拟成本要躲。

⚠️ 顺带修了 workflow 自己的一个 bug:`on.push` 同时写 `paths` 和 `tags` 时,**`paths` 也作用于 tag push** —— 而 tag 通常指向一个什么都没改的 commit,于是 `paths` 会**恰好跳过最该构建的那一次**。已去掉 `paths`。

### A.6 ★ 四个我猜错、靠失败改对的地方(每个都值一次构建)

| 猜的 | 实际 | 教训 |
|---|---|---|
| cpr tag `1.5.1` | **不存在**(只有 1.5.0 / 1.5.2)。`libcpr.so.1.5.1` 是文件名 | ★ **SONAME 不是 release 号** |
| elasticlient tag `v2.1.0` | 最新 tag 是 **`version-0.2`**;`2.1.0` 是它 CMake 里的 `SOVERSION` 默认值 | 同上,而且更极端 —— 差了整整两个大版本 |
| `-DUSE_ALL_DYNAMIC_LIBS=ON` | **这个 flag 我编的**,真名 `USE_ALL_SYSTEM_LIBS`。而且不加它、又是浅克隆 → 配置阶段死在 `add_subdirectory(cpr)` 的空目录上,**报错长得像缺依赖,其实是 flag 写错** | 别猜 flag,去读它的 CMakeLists |
| 系统 jsoncpp 直接能链 | `cannot find -ljsoncpp_lib` —— find 模块返回的是**导入目标名**,而**导入目标是目录作用域的**,传到 `src/` 就只是个字符串。修法 `-DCMAKE_DISABLE_FIND_PACKAGE_jsoncpp=ON`,让它退回 `find_library` 拿绝对路径 | 「库明明在那儿却链不上」几乎总是名字问题,不是路径问题 |
| `libprotobuf-dev` 就够 | brpc 要 **`libprotoc-dev`** —— 它 build 期要生成代码,链的是 protoc **库**。报错是 `Fail to find protoc lib`,**不点名任何包** | protobuf 有三个包:运行时 / 编译器二进制 / 编译器库 |
| apt 的 `odb` 装上就能用 | 还要 **`g++-10`** —— odb 是 GCC 插件,打包的那个是对着 GCC 10 编的。不装就每次调用都报 `g++-10: error: No such file or directory` | 一个「编译器」的依赖可能是另一个编译器的**特定版本** |
| cpr 用 1.5.x(跟着 SONAME) | ★★ **1.5.0 和 1.5.2 都只在头文件里*声明*了 `Session::SetSslOptions`,谁都没*定义*它**;`1.6.0` 是第一个真的编译它的 tag。而 elasticlient 调它 | 见下 |

★ 这一栏和 §1.1 那条是同一个主题的两面:**动态链接里,「名字」和「文件」是两件不同的事** —— ldd 按文件去重会漏名字,SONAME 不等于 release 号,导入目标名不等于库文件名。

**cpr 那条的失败形状特别值得记住:** 共享库**允许**带未解析符号(不加 `-Wl,--no-undefined` 就不检查)。所以 `libelasticlient.so` 链得干干净净、deps 阶段一路绿灯,**错误在十几分钟后、第一个可执行文件链接时才出现**:

```
/usr/local/lib/libelasticlient.so: undefined reference to
    `cpr::Session::SetSslOptions(cpr::SslOptions const&)'
```

⇒ **一个库「构建成功」不代表它的依赖满足了。** 验证方法:`nm -DC` 列出它引用的未定义符号,逐个在目标库里找 —— 我最后就是这么确认 1.6.2 可用的(17 个 cpr 符号,17 个都在)。

而开发机上那份 cpr **SONAME 也是 1.5.1,却导出了这个符号** —— 说明它是从 1.5.2 之后某个**没打过 tag 的 master 提交**编出来的。⇒ 「照着 SONAME 找版本」在从源码装的库上根本不成立。

### A.6.1 ⚠️ 我自己写错的一条:Docker 层顺序

我第一版把 brpc(最慢,约 10 分钟)放在 deps 阶段的**最后**,注释还理直气壮地写着「这样迭代那些难搞的小库时就不会重建 brpc」。

**这是反的。Docker 失效的是被改动层*之后*的所有层,不是之前的。** 所以「慢的放最后」= 每次改 cpr 两行都要重建 brpc;正确做法是**慢而稳的放最前面**,一次编完再也不碰 —— 而 brpc 恰好也是全程唯一一个没出过问题的库。

★ 这条比它本身更值得记的地方:**我把一个错误的推理写成了注释,而注释读起来完全合理。** 是被「改一次 cpr 等十分钟」逼出来的,不是被读出来的。

### A.7 供分发的配置:`conf.demo/`

`conf/` 是从开发机自己的配置生成的,含真密钥,gitignored —— 别人机器上不可能有。所以另有一套 [`conf.demo/`](../../myim/deploy/conf.demo/):**入库、无密钥、能直接跑**,由 [`make-demo-conf.sh`](../../myim/deploy/scripts/make-demo-conf.sh) 从 `conf/` 生成(**不是手写**,否则加一个 flag 就会漏)。脚本末尾自带一条断言:扫一遍输出,发现任何像凭据的东西就退出非零。

⚠️ demo 的 MySQL / RabbitMQ 口令是公开仓库里的固定字符串。**这只在一个前提下成立**:published compose 除了网关**一个端口都不 publish**,所以 compose 网络之外碰不到它们。**有人加一条端口映射,这个前提就没了。**

speech 服务放在 `--profile speech` 后面 —— 它是唯一一个没有第三方凭据就起不来的服务(而且它**应该**起不来)。其余全部照常工作,speech 那条路由答 503,和网关对任何缺席服务的处理一致。

### A.8 ⚠️ 一个没解决的设计问题:用户服务把短信凭据当成硬依赖

demo 配置**不能**是「所有密钥留空」,因为用户服务的启动门禁是:

```cpp
// user/source/user_server.hpp:191
if (ak_id.empty() || ak_secret.empty()) {
    LOG_FATAL("sms credentials are not configured; set them in the flagfile");
    abort();
}
```

留空 → **全系统最核心的那个服务起不来**,demo 栈直接没意义。

★ **而这个门禁和它自己下面三行的注释是矛盾的**:

> `// ... so login and registration -- which need no SMS at all -- keep working.`

**代码已经论证过登录和注册不需要短信**,却在启动时把短信当成必需品。

**严重程度在这里**:14 个 RPC 里只有 4 个用短信(`GetPhoneVerifyCode` / `PhoneRegister` / `PhoneLogin` / `SetUserPhoneNumber`),另外 10 个不用 —— 其中包括 **`AuthenticateSession`**,那是网关每个已认证请求、以及 friend / message / transmit 每次解析身份都要调的那一个。所以**「短信密钥没填」= 全系统没人能登录、没人能发消息**,起因是一个第三方付费 API 的可选功能。

**现在的做法是权宜之计**:demo 配置填 `DEMO_NOT_CONFIGURED`(非空,过门禁)。

★ ⓘ **一处我先写错、核实后更正的判断**:我原本写「代价是手机号路由会报阿里云鉴权错误,而不是干净的『短信不可用』,正是本项目批评的失败形状」。**读了 `common/sms.hpp` 之后发现这是错的** —— 那里把「不是调用方的错」的 provider 错误明确归成 `SmsResult::Unavailable`,注释里直接点名了 `credentials expired`:

```cpp
// Quota exhausted, throttled, credentials expired: ... Treated as an
// outage so the breaker sees it and callers get an honest message.
return SmsResult::Unavailable;
```

**所以运行时行为本来就是对的**:手机号路由答「短信不可用」,熔断器几次之后不再外呼。⇒ **教训:别在没读错误分类代码之前判断失败形状。**

**去掉那条之后,权宜之计真正的代价是三个**(都比原先说的轻):
1. **配置文件在撒谎** —— 那两行长得像配好了,启动日志也不提一句。
2. **每次手机号请求白打一个 HTTPS 往返**到付费 API,直到熔断开路。
3. **它靠一个巧合成立** —— 恰好「密钥错」被归成 `Unavailable`。哪天有人把它重归类成 `Rejected`,这个占位符就开始向用户谎报「你的验证码不对」。

⬜ **修法**(分析出来了,没做):把短信按 ES 那一档分级 —— 凭据缺失就带着「短信禁用」启动,只拒绝那 4 条路由。★ **机制已经全在了**:`setIndexReady()` + 请求路径上 `if (!_index_ready.load()) return fail("... temporarily unavailable")`(三处)。**这是对 `myim/user` 的改动,不是部署的改动。**

⚠️ **而且这不是 bug 修复,是一致性取舍 —— 两种立场都站得住**:保留 `abort()` = 「配错就要大声炸」,部署时立刻发现比半夜发现手机注册从来没 work 过好。真正的缺陷不是「选错了档」,而是**同一个文件里 ES 分了档、短信没分,而且没写为什么不同**。

### A.9 验证状态(★ 严格区分)

| | 状态 |
|---|---|
| 6 个库从源码构建(brpc / cpr / elasticlient / redis++ / AMQP-CPP / etcd-cpp-apiv3) | ✅ 全部成功 |
| ODB 2.4 生成 32 个文件 + 头文件覆盖代码用到的全部 API | ✅ 干净容器实测 + 逐个查过 |
| 七个服务在镜像内编译 | ✅ 597 MB 镜像,46 个运行时包,5 个私有库,1 个别名 |
| 七个二进制都能加载 | ✅ **0 个未解析动态库** |
| **amd64 端到端(真配置)** | ✅ **13/13 全绿** |
| **amd64 端到端(`conf.demo`,零密钥)** | ✅ **13/13 全绿** |
| 一个镜像服务七个容器 | ✅ 六个业务容器 + schema 任务都是 `ghcr.io/…/myim:latest` |
| schema 来自镜像而非仓库 | ✅ `myim_schema` 卷里是镜像带出来的两个 `.sql`;8 张表建好,全 `utf8mb4_0900_ai_ci` |
| IK 分词器在 published ES 镜像里 | ✅ `_analyze` 实测「中文分词」正确切分 |
| 只 publish 网关两个端口 | ✅ 只有 `0.0.0.0:9000-9001` |
| ⬜ **arm64,任何验证** | **没做,而且这台机器做不了** —— 没装 arm64 binfmt(`exec format error`),QEMU 下编 brpc 是十小时级。arm64 只能在 CI 的原生 runner 上第一次被证明 |
| ⬜ CI 实际跑过 | **没有** —— 需要 push,而且需要仓库 public 才有免费 arm64 runner 和公开 GHCR 拉取 |

★ **这次替换掉的依赖不是小改动,而它们全都没有破坏行为**:cpr 1.5.1 → **1.6.2**、jsoncpp 1.8.4 → **1.9.5**、OpenSSL 1.1+3 → **只有 3**、ODB 2.5 → **2.4**。13 项端到端测试在替换后仍然全绿 —— 这是「从源码重建」这件事**除了多架构之外**最有价值的副产品:**它证明了那些手装库的具体版本并不是项目正确性的一部分。**

★ 铁律 3:**「我写了一份能产出多架构镜像的构建」和「我产出过多架构镜像」是两句话。** 目前只有前者是真的 —— amd64 那一半已经跑通并测过,arm64 那一半只存在于一份 Dockerfile 和一份 workflow 里。

## 八、自测

- [ ] 能说出 `ldd | cp` 漏依赖的**机制** —— 为什么 `libcurl.so` 在 ldd 输出里一次都不出现
- [ ] 能说出原版为什么没被这个洞坑到(而且那**不是**因为它做对了)
- [ ] 能说出修完之后那两个配套坑:相对符号链接,和 **ld.so.cache 按 SONAME 建索引**
- [ ] 能说出 IK 插件那件事为什么「所有测试都是绿的」
- [ ] 能说出 ES 启动门禁那次真实故障里,**什么坏了、什么没坏**,以及自愈用了多久
- [ ] 能说出 `mysqladmin ping` 为什么不能当 MySQL 的就绪探测
- [ ] 能说出 ES 的 healthcheck 为什么要收 yellow
- [ ] 能说出我自己在 RabbitMQ 探测上犯的第二遍错,以及从中得到的那条一般结论
- [ ] 能说出「只 publish 网关两个端口」买到的是什么(提示:宿主机原生中间件)
- [ ] 能说出 `mem_limit` 和 `-Xmx` 为什么两个都要设
- [ ] 能说出容器里 `chown` 为什么必须在镜像阶段做(命名卷的属主)
- [ ] 能说出 dpkg 的 `/lib` vs `/usr/lib` 那个坑的后果,以及现象上的提示是什么
- [ ] 能分清 §一(修掉的)和 §七(只分析出来的)
- [ ] 能一句话说清为什么「重新 build 一个 arm64 版本」做不到(附录 A.1)
- [ ] 能说出把依赖走查搬进镜像**为什么**是多架构成立的枢纽(A.3)
- [ ] 能说出从源码构建顺手消掉的三样东西,以及**哪一样是 arm64 强制的**(A.4)
- [ ] 能说出 ODB 那个五分钟实验省掉了什么(A.4),以及接受了什么代价
- [ ] 能说出为什么 CI 用两个原生 runner 而不是一次多平台构建(A.5)
- [ ] 能说出「SONAME ≠ release 号」「导入目标名 ≠ 库文件名」各踩在哪儿(A.6)
- [ ] 能说出 demo 口令能进公开仓库的**那一个前提**(A.7)
- [ ] 能说出用户服务的短信门禁为什么让「零密钥 demo 配置」不成立,以及它和自己的注释哪里矛盾(A.8)
- [ ] 能说出「短信密钥没填」为什么等于**全系统没人能登录**(提示:14 个 RPC 里哪一个)
- [ ] ★ 能说出我在这一条上先判断错了什么,以及为什么(A.8:没读 `sms.hpp` 的错误分类就下结论)
- [ ] ★ 能分清「写了多架构构建」和「产出过多架构镜像」(A.9)
- [ ] 能说出替换了哪四样依赖版本、以及「13 项仍全绿」证明了什么(A.9)
