#include <spdlog/spdlog.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/async.h>

// ===== 例子一：一条日志同时输出到两个地方 =====
void multi_sink_example() {
    // 创建一个"往控制台打印"的 sink
    auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
    console_sink->set_level(spdlog::level::warn);   // 这个 sink 只收 warn 以上
    console_sink->set_pattern("[multi_sink_example] [%^%l%$] %v");

    // 创建一个"往文件写"的 sink
    auto file_sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(
        "logs/multisink.txt", true);
    file_sink->set_level(spdlog::level::trace);     // 这个 sink 收所有等级

    // 把两个 sink 都交给同一个 logger
    spdlog::logger logger("multi_sink", {console_sink, file_sink});
    logger.set_level(spdlog::level::debug);         // logger 自身的初步过滤
    logger.set_pattern("%Y-%m-%d %H:%M:%S [%l] %v");

    logger.warn("this should appear in both console and file");
    logger.info("this message should not appear in the console, only in the file");
}

// ===== 例子二：异步日志 =====
void async_example() {
    spdlog::init_thread_pool(32768, 1);  // 队列容量32768，1个后台线程

    auto async_logger = spdlog::basic_logger_mt<spdlog::async_factory>(
        "async_file_logger", "logs/async_log.txt");
    async_logger->set_pattern("%Y-%m-%d %H:%M:%S [%l] %v");

    for (int i = 1; i < 101; ++i) {
        async_logger->info("Async message #{} {}", i, "hello");
    }
}

int main() {
    // multi_sink_example();
    async_example();
    return 0;
}