#include <gflags/gflags.h>
#include <butil/logging.h>
#include <brpc/server.h>
#include <json2pb/pb_to_json.h>
#include "main.pb.h"
#include "../spdlog/logger.hpp"   // ← 你那个 spdlog 封装的头文件,文件名按实际改

// ============ 命令行参数定义 ============
DEFINE_int32(listen_port, 8000, "服务器监听端口");
DEFINE_int32(idle_timeout_s, -1, "空闲连接超时关闭时间(-1 表示不关闭)");
DEFINE_int32(thread_count, 3, "工作线程数量");

// 顺便把 logger 的配置也做成 gflags,方便启动时调
DEFINE_string(log_file, "stdout", "日志输出位置(stdout 或文件路径)");
DEFINE_int32(log_level, 0, "日志等级(0=trace, 1=debug, 2=info, 3=warn, 4=err)");

namespace example {

class EchoServiceImpl : public EchoService {
public:
    EchoServiceImpl() {}
    virtual ~EchoServiceImpl() {}

    virtual void Echo(google::protobuf::RpcController* cntl_base,
                      const EchoRequest* request,
                      EchoResponse* response,
                      google::protobuf::Closure* done) {
        // 【关键 1】ClosureGuard:函数结束自动调 done->Run() 发回 response
        brpc::ClosureGuard done_guard(done);

        brpc::Controller* cntl = static_cast<brpc::Controller*>(cntl_base);

        // 【可选】注册响应发送后的回调
        cntl->set_after_rpc_resp_fn(
            std::bind(&EchoServiceImpl::CallAfterRpc,
                      std::placeholders::_1,
                      std::placeholders::_2,
                      std::placeholders::_3));

        // 用 spdlog 替换原来的 std::cout
        INF("请求内容: {}", request->message());

        // 【关键 2】填充 response,真正"上菜"在函数结束 ClosureGuard 析构时
        response->set_message(request->message() + " Hello");
    }

    static void CallAfterRpc(brpc::Controller* cntl,
                             const google::protobuf::Message* req,
                             const google::protobuf::Message* res) {
        std::string req_str, res_str;
        json2pb::ProtoMessageToJson(*req, &req_str, NULL);
        json2pb::ProtoMessageToJson(*res, &res_str, NULL);
        DBG("req: {}", req_str);
        DBG("res: {}", res_str);
    }
};

}  // namespace example

int main(int argc, char* argv[]) {
    // ============ 关闭 brpc 自己那套日志 ============
    // 这只关 brpc 内部的 butil/logging,不影响我们自己的 spdlog
    logging::LoggingSettings log_setting;
    log_setting.logging_dest = logging::LoggingDestination::LOG_TO_NONE;
    logging::InitLogging(log_setting);

    // 解析命令行参数
    google::ParseCommandLineFlags(&argc, &argv, true);

    // ============ 初始化我们自己的 spdlog ============
    bite::init_logger("echo_server",
                      FLAGS_log_file,
                      static_cast<spdlog::level::level_enum>(FLAGS_log_level));

    // ============ 构建并启动服务器 ============
    brpc::Server server;
    example::EchoServiceImpl echo_service_impl;

    if (server.AddService(&echo_service_impl,
                          brpc::SERVER_DOESNT_OWN_SERVICE) != 0) {
        ERR("添加服务失败!");
        return -1;
    }

    brpc::ServerOptions options;
    options.idle_timeout_sec = FLAGS_idle_timeout_s;
    options.num_threads = FLAGS_thread_count;

    if (server.Start(FLAGS_listen_port, &options) != 0) {
        ERR("启动 EchoServer 失败!");
        return -1;
    }

    INF("EchoServer 已在端口 {} 启动,线程数: {}",
        FLAGS_listen_port, FLAGS_thread_count);

    server.RunUntilAskedToQuit();
    return 0;
}