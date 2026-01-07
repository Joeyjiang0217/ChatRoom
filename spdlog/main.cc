#include "logger.hpp"
#include <gflags/gflags.h>

DEFINE_bool(run_mode, false, "Program operating mode: false-Debug Mode, true-Release Mode");
DEFINE_string(log_file, "", "In Release mode, used to specify the output file for logs.");
DEFINE_int32(log_level, 0, "In Release mode, used to specify the output level for logs.");

int main(int argc, char* argv[])
{
    gflags::ParseCommandLineFlags(&argc, &argv, true);
    init_logger(FLAGS_run_mode, FLAGS_log_file, FLAGS_log_level);
    LOG_DEBUG("This is a debug message with value: {}", 42);
    LOG_INFO("This is an info message.");
    LOG_WARN("This is a warning message.");
    LOG_ERROR("This is an error message.");
    LOG_CRITICAL("This is a critical message.");

    return 0;
}