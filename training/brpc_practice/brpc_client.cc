#include <gflags/gflags.h>
#include <butil/logging.h>
#include <butil/time.h>
#include <brpc/channel.h>
#include "main.pb.h"
#include "../spdlog/logger.hpp"

// ============ 命令行参数定义 ============
DEFINE_string(protocol, "baidu_std", "通信协议类型,默认 brpc 自定制协议");
DEFINE_string(server_host, "127.0.0.1:8000", "服务器地址信息");
DEFINE_int32(timeout_ms, 500, "RPC 请求超时时间-毫秒");
DEFINE_int32(max_retry, 3, "请求重试次数");

// logger 配置
DEFINE_string(log_file, "stdout", "日志输出位置");
DEFINE_int32(log_level, 0, "日志等级(0=trace, 2=info, 3=warn)");

int main(int argc, char* argv[]) {
    // ============ 关闭 brpc 自己那套日志 ============
    logging::LoggingSettings log_setting;
    log_setting.logging_dest = logging::LoggingDestination::LOG_TO_NONE;
    logging::InitLogging(log_setting);

    // 解析命令行参数
    google::ParseCommandLineFlags(&argc, &argv, true);

    // 初始化我们自己的 spdlog
    bite::init_logger("echo_client",
                      FLAGS_log_file,
                      static_cast<spdlog::level::level_enum>(FLAGS_log_level));

    // ============ 创建并初始化 Channel ============
    // Channel:客户端到服务端的"通信线路"
    brpc::Channel channel;

    brpc::ChannelOptions options;
    options.protocol    = FLAGS_protocol;    // 用什么协议打包
    options.timeout_ms  = FLAGS_timeout_ms;  // 单次请求最多等多久
    options.max_retry   = FLAGS_max_retry;   // 失败自动重试次数

    if (channel.Init(FLAGS_server_host.c_str(), &options) != 0) {
        ERR("Channel 初始化失败");
        return -1;
    }

    // ============ 通过 Channel 构建 Stub ============
    // Stub:客户端手里的"假函数",调它就等于发起 RPC
    // Stub 自己不实现逻辑,它把调用打包后通过 channel 发出去
    example::EchoService_Stub stub(&channel);

    // ============ 准备请求、响应、控制器对象 ============
    // 同步调用,这三个对象都放栈上即可
    // (回忆:异步才需要 new 到堆上让它们活过函数返回)
    example::EchoRequest  request;
    example::EchoResponse response;
    brpc::Controller      cntl;

    request.set_message("hello world");

    // ============ 发起 RPC 调用 ============
    // 最后一个参数传 NULL —— 同步调用,这行会阻塞直到收到响应或超时
    stub.Echo(&cntl, &request, &response, NULL);

    // ============ 检查结果 ============
    if (cntl.Failed()) {
        ERR("RPC 失败: {}", cntl.ErrorText());
        return -1;
    }

    INF("响应: {}", response.message());
    return 0;
}