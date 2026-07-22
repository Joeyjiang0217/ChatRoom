#include <gflags/gflags.h>
#include <thread>
#include <chrono>
#include <signal.h>
#include <atomic>
#include "logger.hpp"
#include "etcd.hpp"

// ============ 命令行参数 ============
// 这些参数让你能启动多个实例,模拟多台 server
DEFINE_string(etcd_host,    "http://127.0.0.1:2379", "etcd 服务地址");
DEFINE_string(base_service, "/service",              "服务根目录");
DEFINE_string(service_name, "/user",                 "本节点提供的服务名(拼在 base_service 后)");
DEFINE_string(instance,     "/instance-A",           "本实例名(拼在 service_name 后,要保证唯一)");
DEFINE_string(access_host,  "127.0.0.1:9000",        "本实例对外提供服务的地址");

DEFINE_string(log_file,  "stdout", "日志输出位置");
DEFINE_int32(log_level,  2,        "日志等级(2=info)");

// ============ 信号处理(用之前学的方案,保证 Ctrl+C 能优雅退出) ============
std::atomic<bool> g_quit(false);
void SignalHandler(int) { g_quit.store(true); }

int main(int argc, char* argv[]) {
    google::ParseCommandLineFlags(&argc, &argv, true);

    bite_im::init_logger(FLAGS_log_file != "stdout", // 文件名是 stdout 就走调试模式
                         FLAGS_log_file,
                         FLAGS_log_level);

    signal(SIGINT,  SignalHandler);
    signal(SIGTERM, SignalHandler);

    // 拼出完整 key:/service + /user + /instance-A = /service/user/instance-A
    std::string full_key = FLAGS_base_service + FLAGS_service_name + FLAGS_instance;

    // 创建 Registry(构造时就建立了保活租约)
    bite_im::Registry registry(FLAGS_etcd_host);

    // 把自己注册上去
    if (!registry.registry(full_key, FLAGS_access_host)) {
        LOG_ERROR("注册失败,退出");
        return -1;
    }

    LOG_INFO("注册成功: {} -> {}", full_key, FLAGS_access_host);
    LOG_INFO("保活进行中(每 3s 续约),Ctrl+C 退出");

    // 主循环:啥也不干,就活着,让 Registry 的后台保活线程持续工作
    while (!g_quit.load()) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    LOG_INFO("收到退出信号,Registry 析构会停掉保活,3s 后 etcd 自动清理 kv");
    return 0;
    // ↑ main 返回 → registry 析构 → _keep_alive->Cancel() → 心跳停 → 租约过期 → kv 删除
    //   → etcd 通知所有 watcher 这个实例下线了
}