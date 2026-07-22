# spdlog —— 高性能日志组件

---
## 一、逻辑设计（面试怎么答）

### spdlog 是什么？解决什么问题？

- spdlog 是一个**高性能 C++ 日志库**。核心能力：分级别打日志、可输出到控制台/文件、支持同步和异步、格式可定制。
- 日志的作用：分布式系统排查问题**几乎全靠日志**。没有好的日志，线上出问题只能干瞪眼。
- spdlog 的三层结构（面试骨架）：

```
Logger（记录器，你直接调它打日志）
  └── Sink（输出目的地：控制台 / 文件 / rotating 文件…，一个 logger 可挂多个）
        └── Formatter（格式化：时间、级别、线程号、消息……）
```

### 同步 vs 异步日志（高频）

- **同步**：打日志的**业务线程自己**把日志写到 sink（写盘）。简单，但**写盘会阻塞业务线程**。
- **异步**：业务线程只把日志**丢进一个队列**就返回，由**后台线程**慢慢取出写盘。这是**生产者-消费者模型**——业务不被 IO 阻塞。
- 代价：异步在程序崩溃时，队列里没来得及刷盘的**尾部日志可能丢失**。

### 面试话术：

▎ "spdlog 是高性能日志库，结构上是 Logger→Sink→Formatter：一个 Logger 可以挂多个 Sink（控制台、文件），Formatter 控制输出格式。它支持同步和异步两种模式：同步是业务线程直接写盘，简单但会阻塞；异步是生产者-消费者模型，业务线程只入队、后台线程落盘，不阻塞业务，代价是崩溃时可能丢尾部日志。日志用 `{}` 占位符做类型安全格式化，比 printf 的 `%d` 更安全。"

---
## 二、语法/技术点（只挑关键）

### ★ 1. 创建 logger + 打日志（{} 占位符）

```cpp
#include <spdlog/spdlog.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/basic_file_sink.h>

// _mt = multi-thread 线程安全；_st = single-thread 单线程（更快但不安全）
auto logger = spdlog::stdout_color_mt("console");            // 输出到控制台(带颜色)
auto flog   = spdlog::basic_logger_mt("file", "app.log");    // 输出到文件

// 打日志：{} 占位符，类型安全（不是 printf 的 %d/%s）
logger->info ("user {} login, age={}", name, age);
logger->warn ("disk {}% used", 91);
logger->error("connect {} failed: {}", host, err);
```

### ★ 2. 级别与刷新

```cpp
logger->set_level(spdlog::level::debug);       // 低于此级别的日志不输出
logger->flush_on(spdlog::level::warn);          // warn 及以上立即落盘（防丢失）
// 级别: trace < debug < info < warn < error < critical
```

### ★ 3. 格式 pattern

```cpp
logger->set_pattern("[%n][%H:%M:%S][%t][%-8l]%v");
// %n=logger名 %H:%M:%S=时间 %t=线程id %l=级别 %-8l=级别左对齐8宽 %v=消息正文
```

### ★ 4. 二次封装宏必用的语法（最重要！）

```cpp
#define LOG_INFO(format, ...) \
    logger->info(std::string("[{}:{}] ") + format, __FILE__, __LINE__, ##__VA_ARGS__)
```

- **`__FILE__` / `__LINE__`**：编译器内置宏，展开成"当前文件名 / 当前行号" → 日志能定位到具体代码位置。
- **`__VA_ARGS__`**：可变参数宏，代表 `...` 传进来的所有参数。
- **`##__VA_ARGS__`** 里的 `##`（关键）：当可变参数为**空**时，自动**吃掉前面多余的逗号**。否则 `LOG_INFO("hello")`（没有额外参数）会展开出 `,` 结尾导致编译错误。
- `_mt`(线程安全) vs `_st`(单线程)：多线程环境必须用 `_mt`。

---
## 三、项目使用（重度使用！412 处 LOG_*）

`server/common/logger.hpp` —— 把 spdlog 封装成**全局单例 + 一组宏**：

```cpp
namespace bite_im {
std::shared_ptr<spdlog::logger> g_default_logger;   // ★ 全局单例（注意：没加 inline/extern）

void init_logger(bool mode, const std::string &file, int32_t level) {
    if (mode == false) {   // 调试模式 → 输出到控制台
        g_default_logger = spdlog::stdout_color_mt("default-logger");
    } else {               // 发布模式 → 输出到文件
        g_default_logger = spdlog::basic_logger_mt("default-logger", file);
    }
    g_default_logger->set_level((spdlog::level::level_enum)level);
    g_default_logger->flush_on((spdlog::level::level_enum)level);
    g_default_logger->set_pattern("[%n][%H:%M:%S][%t][%-8l]%v");
}

#define LOG_TRACE(format, ...) bite_im::g_default_logger->trace(std::string("[{}:{}] ")+format, __FILE__, __LINE__, ##__VA_ARGS__)
#define LOG_INFO(format, ...)  bite_im::g_default_logger->info (std::string("[{}:{}] ")+format, __FILE__, __LINE__, ##__VA_ARGS__)
#define LOG_ERROR(format, ...) bite_im::g_default_logger->error(std::string("[{}:{}] ")+format, __FILE__, __LINE__, ##__VA_ARGS__)
// 同理 LOG_DEBUG / LOG_WARN / LOG_FATAL
}
```

- 每个服务启动时调 `init_logger(FLAGS_run_mode, FLAGS_log_file, FLAGS_log_level)` —— **gflags 喂参数给它**（gflags→spdlog 联动）。
- 业务代码里 **412 处** `LOG_INFO/ERROR(...)` 直接用，自动带文件名+行号。

### ★ 为什么二次封装？（面试必答，三个理由）

1. **带文件名 + 行号**：宏里用 `__FILE__/__LINE__`，一眼定位日志是哪行代码打的。
2. **全局单例**：一个全局 `g_default_logger`，任何 `.cc` include 头文件就能打日志，不用到处传 logger 对象。
3. **模式切换**：一个 `mode` 开关切"控制台/文件"、一个 `level` 切级别，**业务代码零改动**。

### ★ 全局单例的调用链（你上次追问的点）

- **"全局"怎么做到的**：`g_default_logger` 是命名空间里的全局变量。头文件被哪个 `.cc` include，那个 `.cc` 就引用同一个符号 → 全程序共用**同一个 logger 对象**。`init_logger` 在启动时给它赋值一次，之后所有 `LOG_*` 都用它。
- **为什么只需要一个**：日志是**无状态的共享服务**（就是往同一个目的地写文本），一个实例足够；多个反而会**争抢同一个文件、格式不统一**，得不偿失。

### ⚠️ ODR 隐患（加分点，面试可主动点出）

- `g_default_logger` 定义在 `.hpp` 里，**没加 `inline` 也没用 `extern`+单独定义**。按理说，多个 `.cc` include 这个头文件，会各自生成一份定义 → **链接期 ODR 违规**（multiple definition）。
- **它能编译过，是因为每个微服务的 `source/` 目录只有一个 `.cc`（单一编译单元）** —— 只被包含进一个 translation unit，就不会触发多重定义。
- 这是个"**看似能用、其实埋了坑**"的写法：一旦某个服务加第二个 `.cc` 且都 include 它，立刻链接报错。正确做法是加 `inline`（C++17）或 `extern` 声明 + 单独 `.cc` 定义。

---
## 四、面试可能问到的（延伸）

- **Q：同步日志 vs 异步日志？** → 同步=业务线程直接写盘，简单但阻塞；异步=生产者消费者，业务线程只入队、后台线程落盘，不阻塞，代价是崩溃可能丢尾部日志。
- **Q：为什么要二次封装日志？** → 文件行号 + 全局单例 + 模式切换（见上三点）。
- **Q：`{}` 占位符对比 printf 的 `%d`？** → 类型安全，不会因格式符与参数类型不匹配而崩溃或输出乱码。
- **Q：`##__VA_ARGS__` 的 `##` 干嘛的？** → 可变参数为空时吃掉多余逗号，保证宏能正确展开。
- **Q：全局单例 vs 真正的单例模式？** → 这里是"穷人的单例"（全局变量 + init 赋值），初始化非线程安全；真单例常用 Meyers 单例（函数内 `static` 局部变量，C++11 起初始化线程安全），或加锁的懒汉式。
- **Q：`_mt` 和 `_st` 区别？** → multi-thread（内部加锁，线程安全）vs single-thread（无锁，更快但多线程不安全）。

---
## 小结 / 自测

1. spdlog 三层结构？→ Logger → Sink → Formatter。
2. 同步 vs 异步日志？→ 直接写盘(阻塞) vs 入队+后台线程落盘(不阻塞，可能丢尾部)。
3. 为什么二次封装？→ 文件行号 + 全局单例 + 模式切换。
4. 全局单例怎么"全局"的？→ 命名空间全局变量，各 .cc 共用同一符号；日志无状态所以一个够用。
5. ODR 隐患在哪？→ 头文件里定义全局变量没加 inline/extern，靠"每个服务单一 .cc"才没炸。
6. `##__VA_ARGS__` 的作用？→ 可变参为空时吃掉多余逗号。
7. `{}` vs `%d`？→ 类型安全。
