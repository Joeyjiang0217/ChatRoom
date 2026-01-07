#ifndef D0CBEE36_9390_4BE4_ACB2_FF28AC983E95
#define D0CBEE36_9390_4BE4_ACB2_FF28AC983E95

#include <spdlog/spdlog.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/async.h>
#include <iostream>
#include <cstdint>
// mode - operating mode: true-Release Mode, false-Debug Mode

std::shared_ptr<spdlog::logger> g_default_logger;
void init_logger(bool mode, const std::string& file, int32_t level)
{
    if (mode == false)
    {
        // If in debug mode, create a standard output logger with 
        // the lowest output level.
        g_default_logger = spdlog::stdout_color_mt("default_logger");
        g_default_logger->set_level(spdlog::level::trace);
        g_default_logger->flush_on(spdlog::level::trace);
    }
    else
    {
        // Otherwise, in release mode, create a file output logger with
        // the output level determined by the parameters.
        g_default_logger = spdlog::basic_logger_mt("file_logger", file);
        g_default_logger->set_level(static_cast<spdlog::level::level_enum>(level));
        g_default_logger->flush_on(static_cast<spdlog::level::level_enum>(level));
    }
    g_default_logger->set_pattern("[%Y-%m-%d %H:%M:%S][%t][%-8l][%n] %v");
    
}

#define LOG_TRACE(format, ...) g_default_logger->trace(std::string("[{}:{}] ") + \
        format, __FILE__, __LINE__, ##__VA_ARGS__)
#define LOG_DEBUG(format, ...) g_default_logger->debug(std::string("[{}:{}] ") + \
        format, __FILE__, __LINE__, ##__VA_ARGS__)
#define LOG_INFO(format, ...) g_default_logger->info(std::string("[{}:{}] ") + \
        format, __FILE__, __LINE__, ##__VA_ARGS__)
#define LOG_WARN(format, ...) g_default_logger->warn(std::string("[{}:{}] ") + \
        format, __FILE__, __LINE__, ##__VA_ARGS__)
#define LOG_ERROR(format, ...) g_default_logger->error(std::string("[{}:{}] ") + \
        format, __FILE__, __LINE__, ##__VA_ARGS__)
#define LOG_CRITICAL(format, ...) g_default_logger->critical(std::string("[{}:{}] ") + \
        format, __FILE__, __LINE__, ##__VA_ARGS__)


#endif /* D0CBEE36_9390_4BE4_ACB2_FF28AC983E95 */
