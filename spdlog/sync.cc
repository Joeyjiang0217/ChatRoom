#include <spdlog/spdlog.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <iostream>

int main()
{
    // Configure Global Refresh Strategy
    spdlog::flush_every(std::chrono::seconds(1)); // Flush logs every second
    spdlog::flush_on(spdlog::level::level_enum::debug); // Flush on debug level and above

    // Set the global log output level
    spdlog::set_level(spdlog::level::level_enum::debug); // Set global log level to debug

    // Create a synchronous logger
    // auto logger = spdlog::stdout_color_mt("default_logger");
    auto logger = spdlog::basic_logger_mt("file_logger", "logs/sync_log.txt");

    // Set the logger's refresh policy and configure its output level
    // logger->flush_on(spdlog::level::level_enum::info); // Flush on info level and above
    // logger->set_level(spdlog::level::level_enum::trace); // Set logger level to trace

    // Configure log output format
    logger->set_pattern("[%Y-%m-%d %H:%M:%S.%e][%t][%-8l] [%n] %v");

    // Perform basic log output
    logger->trace("This is a trace message.");
    logger->debug("Hello! {}", "spdlog");
    logger->info("This is an info message.");
    logger->warn("This is a warning message.");
    logger->error("This is an error message.");
    logger->critical("This is a critical message.");
    std::cout << "Logging completed." << std::endl;
    return 0;
}