#include <spdlog/spdlog.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/async.h>
#include <iostream>

int main()
{
    // Configure Global Refresh Strategy
    spdlog::flush_every(std::chrono::seconds(1)); // Flush logs every second
    spdlog::flush_on(spdlog::level::level_enum::debug); // Flush on debug level and above
    spdlog::set_level(spdlog::level::level_enum::debug); // Set global log level to debug

    // Initialize asynchronous log output thread configuration
    // void init_thread_pool(size_t q_size, size_t n_threads);
    spdlog::init_thread_pool(3072, 1); // Queue with 3072 items and 1 backing thread

    // Create an asynchronous logger
    auto logger = spdlog::stdout_color_mt<spdlog::async_factory>("default_logger");

    // Configure log output format
    logger->set_pattern("[%Y-%m-%d %H:%M:%S.%e][%t][%-8l] [%n] %v");

    // Perform basic log output
    logger->trace(std::string("This is a trace message.") + "TEST");
    logger->debug(std::string("This is a trace message.") + "TEST");
    logger->info("This is an info message.");
    logger->warn("This is a warning message.");
    logger->error("This is an error message.");
    logger->critical("This is a critical message.");
    std::cout << "Logging completed." << std::endl;
    return 0;
    return 0;
}