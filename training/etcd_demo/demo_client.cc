#include <gflags/gflags.h>
#include <thread>
#include <chrono>
#include <signal.h>
#include <atomic>
#include "logger.hpp"
#include "channel.hpp"
#include "etcd.hpp"

// ============ 命令行参数 ============
DEFINE_string(etcd_host,    "http://127.0.0.1:2379", "etcd 服务地址");
DEFINE_string(base_service, "/service",              "服务发现的根目录");
DEFINE_string(watch_service, "/service/user",        "我关心的服务名");

DEFINE_string(log_file,  "stdout", "日志输出位置");
DEFINE_int32(log_level,  2,        "日志等级(2=info)");

// ============ 信号处理 ============
std::atomic<bool> g_quit(false);
void SignalHandler(int) { g_quit.store(true); }

int main(int argc, char* argv[]) {
    std::cerr << "[trace] 1. main 进入" << std::endl;
    
    google::ParseCommandLineFlags(&argc, &argv, true);
    std::cerr << "[trace] 2. gflags 解析完成" << std::endl;

    bite_im::init_logger(FLAGS_log_file != "stdout",   // 文件名是 stdout 就走调试模式
                     FLAGS_log_file,
                     FLAGS_log_level);
    std::cerr << "[trace] 3a. logger 文件参数 = [" << FLAGS_log_file << "]" << std::endl;
    std::cerr << "[trace] 3b. logger 等级参数 = " << FLAGS_log_level << std::endl;
    std::cerr << "[trace] 3. logger 初始化完成" << std::endl;

    signal(SIGINT,  SignalHandler);
    signal(SIGTERM, SignalHandler);
    std::cerr << "[trace] 4. signal 注册完成" << std::endl;

    auto sm = std::make_shared<bite_im::ServiceManager>();
    sm->declared(FLAGS_watch_service);
    std::cerr << "[trace] 5. ServiceManager 创建完成" << std::endl;
    LOG_INFO("已声明关心服务: {}", FLAGS_watch_service);
    std::cerr << "[trace] 6. LOG_INFO 第一次调用完成" << std::endl;

    auto put_cb = [sm](std::string key, std::string val)
    {
        LOG_INFO("========== 服务上线 ==========");
        LOG_INFO("[etcd 通知] PUT: {} -> {}", key, val);
        sm->onServiceOnline(key, val);
    };
    auto del_cb = [sm](std::string key, std::string val)
    {
        LOG_INFO("========== 服务下线 ==========");
        LOG_INFO("[etcd 通知] DEL: {} -> {}", key, val);
        sm->onServiceOffline(key, val);
    };
    std::cerr << "[trace] 7. lambda 定义完成,即将创建 Discovery" << std::endl;

    bite_im::Discovery discovery(FLAGS_etcd_host,
                                 FLAGS_base_service,
                                 put_cb,
                                 del_cb);
    std::cerr << "[trace] 8. Discovery 构造完成" << std::endl;

    LOG_INFO("Discovery 已启动,监听 {}", FLAGS_base_service);
    std::cerr << "[trace] 9. 即将进入主循环" << std::endl;

    while (!g_quit.load())
    {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    return 0;
}