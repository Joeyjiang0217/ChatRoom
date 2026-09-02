#pragma once
// Logging: a thin wrapper over spdlog.
//   - Global singleton logger plus LOG_XXX macros that prepend file:line.
//   - Debug mode logs to stdout at trace level; release mode logs to a file at
//     a configurable level.
// Note: the Ubuntu spdlog package defines SPDLOG_FMT_EXTERNAL, so builds must
// link against -lfmt.
#include <spdlog/spdlog.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <memory>
#include <string>

namespace chat_im {

// C++17 inline variable: defines the global singleton right in the header, so
// no separate .cc translation unit is needed to hold the definition.
inline std::shared_ptr<spdlog::logger> g_logger;

// release_mode = false -> debug: log to stdout, trace level fully enabled.
// release_mode = true  -> release: log to `file` at the given level.
// Safe to call more than once (drop_all first, otherwise re-registering a
// logger with the same name throws).
inline void init_logger(bool release_mode, const std::string &file, int level) {
    spdlog::drop_all();
    if (release_mode == false) {
        g_logger = spdlog::stdout_color_mt("myim");
        g_logger->set_level(spdlog::level::trace);
        g_logger->flush_on(spdlog::level::trace);
    } else {
        g_logger = spdlog::basic_logger_mt("myim", file);
        g_logger->set_level(static_cast<spdlog::level::level_enum>(level));
        g_logger->flush_on(static_cast<spdlog::level::level_enum>(level));
    }
    g_logger->set_pattern("[%H:%M:%S.%e][%t][%-5l] %v");
}

}  // namespace chat_im

// __FILE__/__LINE__ expand at the call site, so the logged location is the
// caller's, not this header's.
#define LOG_TRACE(fmt, ...) \
    chat_im::g_logger->trace(std::string("[{}:{}] ") + (fmt), __FILE__, __LINE__, ##__VA_ARGS__)
#define LOG_DEBUG(fmt, ...) \
    chat_im::g_logger->debug(std::string("[{}:{}] ") + (fmt), __FILE__, __LINE__, ##__VA_ARGS__)
#define LOG_INFO(fmt, ...) \
    chat_im::g_logger->info(std::string("[{}:{}] ") + (fmt), __FILE__, __LINE__, ##__VA_ARGS__)
#define LOG_WARN(fmt, ...) \
    chat_im::g_logger->warn(std::string("[{}:{}] ") + (fmt), __FILE__, __LINE__, ##__VA_ARGS__)
#define LOG_ERROR(fmt, ...) \
    chat_im::g_logger->error(std::string("[{}:{}] ") + (fmt), __FILE__, __LINE__, ##__VA_ARGS__)
#define LOG_FATAL(fmt, ...) \
    chat_im::g_logger->critical(std::string("[{}:{}] ") + (fmt), __FILE__, __LINE__, ##__VA_ARGS__)
