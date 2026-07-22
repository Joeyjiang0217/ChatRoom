# gflags —— 命令行参数解析 / 配置管理

---
## 一、逻辑设计（面试怎么答）

### gflags 是什么？解决什么问题？

- gflags 是 Google 开源的**命令行参数解析 + 配置管理库**。核心思想：把程序运行需要的配置（IP、端口、依赖地址、运行模式、日志级别……）从**代码里写死**变成**启动时外部传入**。
- 没有它的痛点：微服务要部署很多份、跑在不同机器上，每份的端口/依赖地址/环境都不一样。如果配置写死在代码里，**每换一个环境就要改代码重新编译**——完全不可维护。
- 有了 gflags：默认值写在代码里，运行时可被**命令行 `--flag=value`** 或**配置文件 `-flagfile=xxx.conf`** 覆盖。**一份可执行文件 + 不同的 conf = 跑不同实例**。

### 面试话术：

▎ "微服务需要部署多份、跑在不同机器上，端口和依赖地址各不相同。我们用 gflags 做配置管理——参数的默认值写在代码里，但可以通过命令行或配置文件在启动时覆盖，做到**配置与代码解耦**。这样一份可执行文件配不同的 conf 就能跑不同实例，不用为每个环境重新编译。gflags 还自带类型转换、参数校验和 `--help`，比自己手撸 argv 健壮得多。"

### gflags 在启动链里的位置（重要）

gflags 是每个微服务 `main()` 的**第一环**——先解析参数，解析出的值再喂给后面所有组件：

```
main()
  → ParseCommandLineFlags   ← gflags 解析 conf/命令行
  → init_logger(FLAGS_run_mode, FLAGS_log_file, FLAGS_log_level)   ← 喂给 spdlog
  → Registry/Discovery(FLAGS_registry_host)                        ← 喂给 etcd
  → Server.listen(FLAGS_listen_port)                               ← 喂给 brpc
```

一句话：**gflags 是配置的源头，logger / etcd / brpc 的参数全从它来。**

---
## 二、语法/技术点（只挑关键）

### ★ 1. 核心三件套：DEFINE / FLAGS / ParseCommandLineFlags

```cpp
#include <gflags/gflags.h>

// 1. 定义 flag：DEFINE_类型(名字, 默认值, 说明文字)
DEFINE_string(ip,   "127.0.0.1", "服务器监听IP");
DEFINE_int32 (port, 8080,        "监听端口");
DEFINE_bool  (run_mode, false,   "运行模式: false=调试, true=发布");

int main(int argc, char* argv[]) {
    // 2. 解析（必须调！否则命令行/conf 传的值不生效，只有默认值）
    google::ParseCommandLineFlags(&argc, &argv, true);
    //                                          ↑ true=解析后从argv移除已识别的flag

    // 3. 使用：自动生成的全局变量 FLAGS_<名字>
    std::cout << FLAGS_ip << ":" << FLAGS_port << std::endl;
    return 0;
}
```

- `DEFINE_string/int32/int64/uint64/double/bool` —— 六种类型。
- 定义 `DEFINE_string(ip, ...)` 后，自动生成一个全局变量 `FLAGS_ip`，直接读写它就行。
- **`ParseCommandLineFlags` 必须调用**，否则外部传参无效。

### ★ 2. 跨文件使用：DECLARE（= extern）

一个 flag 在 A 文件 `DEFINE`，B 文件想用同一个，用 `DECLARE`：

```cpp
// a.cc
DEFINE_string(ip, "127.0.0.1", "IP");   // 定义（分配变量，全程序只能一次）

// b.cc
DECLARE_string(ip);   // 声明 = extern，告诉编译器"这个变量别处定义了"
void f() { std::cout << FLAGS_ip; }      // 直接用
```

**必须记住的对立关系：**
- `DEFINE_*` = **定义**，分配那个 `FLAGS_xxx` 变量，**全程序只能定义一次**（定义两次 → ODR 违规 → 链接报错 "multiple definition"）。
- `DECLARE_*` = **声明**，本质就是 `extern`，只是告诉编译器"这个 flag 在别处定义了"，**可以出现在多个文件**。

### ★ 3. 配置文件 -flagfile（项目真正用的方式）

命令行传参多了很麻烦，gflags 支持把参数写进文件：

```conf
# user_server.conf —— 每行一个 -key=value
-run_mode=true
-listen_port=10003
-registry_host=http://10.0.0.235:2379
```

```bash
./user_server -flagfile=user_server.conf   # 一次性加载所有配置
```

### ★ 4.（了解）宏底层：## token paste 与 ODR

- `DEFINE_string(ip, ...)` 宏内部用 **`##` 连接符**把 `FLAGS_` 和 `ip` 拼成变量名 `FLAGS_ip`（token paste）。
- 同名 flag 定义两次会 **ODR（One Definition Rule）违规**，链接期报重复定义。面试被问到"宏怎么生成变量名"能说出 `##` 即可。

---
## 三、项目使用（你老师的真实用法）

### 每个服务启动都先解析 gflags

`server/user/source/user_server.cc` 里定义了一堆 flag：

```cpp
DEFINE_bool  (run_mode,      false,                    "运行模式");
DEFINE_string(log_file,      "",                       "日志输出文件");
DEFINE_int32 (log_level,     0,                        "日志等级");
DEFINE_string(registry_host, "http://127.0.0.1:2379",  "注册中心地址");
DEFINE_string(instance_name, "/user_service/instance", "当前实例名称");
DEFINE_string(access_host,   "127.0.0.1:10003",        "当前实例外部访问地址");
DEFINE_int32 (listen_port,   10003,                    "RPC监听端口");
// ... mysql/redis/es 地址等
```

对应的 `server/conf/user_server.conf`：

```conf
-run_mode=true
-registry_host=http://10.0.0.235:2379
-instance_name=/user_service/instance
-access_host=10.0.0.235:10003
-listen_port=10003
# mysql/redis/es host 都是 10.0.0.235
```

### 关键观察

1. **每个服务一个 conf**，`entrypoint.sh` 里用 `-flagfile=xxx.conf` 启动 → 一份可执行文件跑出不同角色/端口。
2. **etcd 地址 `registry_host` 写死在 conf** —— 这就是服务发现的"引导地址(bootstrap)"（微服务先靠这个固定地址找到 etcd，再从 etcd 找别的服务）。
3. gflags 解析出的值**贯穿全流程**：`FLAGS_run_mode/log_file/log_level` → `init_logger`；`FLAGS_registry_host` → etcd；`FLAGS_listen_port` → brpc Server。

### 面试话术：

▎ "项目里每个微服务用 gflags 定义自己的端口、注册中心地址、日志配置等，默认值写在代码里，实际值放在各自的 `.conf` 里，启动时用 `-flagfile` 加载。这样同一份代码部署多个实例只需换配置文件。特别地，etcd 的地址是写死在配置里的引导地址，服务靠它先找到注册中心，再动态发现其它服务。"

---
## 四、面试可能问到的（延伸）

- **Q：为什么用 gflags 而不自己解析 argv / 写死配置？**
  → 配置与代码解耦（一份可执行跑多环境）；自动类型转换与校验；自带 `--help`；支持配置文件；比手撸 argv 健壮。
- **Q：DEFINE 和 DECLARE 区别？**
  → DEFINE 是定义（分配 `FLAGS_xxx` 变量，全程序仅一次）；DECLARE 是声明（=extern，跨文件共享同一 flag，可多处）。
- **Q：配置文件怎么用？**
  → `-flagfile=xxx.conf`，文件里每行 `-key=value`。
- **Q：flag 的值从哪些来源来，优先级？**
  → 代码默认值 < 配置文件 < 命令行（后者覆盖前者）。
- **Q：（偏底层）`FLAGS_xxx` 变量名怎么来的？同名定义两次会怎样？**
  → 宏用 `##` 把 `FLAGS_` 与名字拼接；同名定义两次触发 ODR 违规、链接报重复定义。

---
## 小结 / 自测

1. gflags 解决什么问题？→ 配置与代码解耦，一份可执行文件配不同 conf 跑不同实例。
2. 核心三件套？→ `DEFINE_*`(定义) / `FLAGS_*`(使用) / `ParseCommandLineFlags`(解析)。
3. 跨文件用同一个 flag？→ `DECLARE_*`（= extern）。
4. 配置文件怎么加载？→ `-flagfile=xxx.conf`，每行 `-key=value`。
5. gflags 在启动链的位置？→ 第一环，解析出的参数喂给 logger / etcd / brpc。
6. 项目里 etcd 地址为什么写死在 conf？→ 引导地址(bootstrap)，服务靠它先找到注册中心。
