// 精简版 FileServer：只依赖 brpc + protobuf，不用 etcd/spdlog
// 业务逻辑和真实工程的 file_server.hpp 完全一致：上传生成ID写盘、下载凭ID读盘
#include <brpc/server.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <fstream>
#include <random>
#include <sstream>
#include <iomanip>
#include <atomic>
#include <iostream>
#include "mini.pb.h"

// ---------- 工具函数：生成唯一 ID（既是文件名也是文件ID）----------
std::string uuid() {
    std::random_device rd;
    std::mt19937 generator(rd());
    std::uniform_int_distribution<int> distribution(0, 255);
    std::stringstream ss;
    for (int i = 0; i < 6; i++) {
        if (i == 2) ss << "-";
        ss << std::setw(2) << std::setfill('0') << std::hex << distribution(generator);
    }
    ss << "-";
    static std::atomic<short> idx(0);
    ss << std::setw(4) << std::setfill('0') << std::hex << idx.fetch_add(1);
    return ss.str();
}

// ---------- 工具函数：写文件（二进制）----------
bool writeFile(const std::string &filename, const std::string &body) {
    std::ofstream ofs(filename, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) { std::cerr << "打开文件失败:" << filename << std::endl; return false; }
    ofs.write(body.c_str(), body.size());
    bool ok = ofs.good();
    ofs.close();
    return ok;
}

// ---------- 工具函数：读文件（二进制）----------
bool readFile(const std::string &filename, std::string &body) {
    std::ifstream ifs(filename, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) { std::cerr << "打开文件失败:" << filename << std::endl; return false; }
    ifs.seekg(0, std::ios::end);
    size_t flen = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    body.resize(flen);
    ifs.read(&body[0], flen);
    bool ok = ifs.good();
    ifs.close();
    return ok;
}

// ---------- RPC 业务实现 ----------
class FileServiceImpl : public mini::FileService {
public:
    FileServiceImpl(const std::string &storage_path) : _storage_path(storage_path) {
        umask(0);
        mkdir(storage_path.c_str(), 0775);            // 启动时建好存储目录
        if (_storage_path.back() != '/') _storage_path.push_back('/');
    }

    void PutSingleFile(google::protobuf::RpcController*,
                       const mini::PutSingleFileReq* request,
                       mini::PutSingleFileRsp* response,
                       google::protobuf::Closure* done) override {
        brpc::ClosureGuard guard(done);               // 自动收尾：函数返回时调 done->Run()
        response->set_request_id(request->request_id());

        std::string fid = uuid();                     // 1. 生成唯一ID
        std::string filename = _storage_path + fid;   // 2. 拼路径 ./data/<ID>
        if (!writeFile(filename, request->file_data().file_content())) { // 3. 落盘
            response->set_success(false);
            response->set_errmsg("写入文件失败");
            return;
        }
        response->set_success(true);                  // 4. 返回ID和元信息
        response->mutable_file_info()->set_file_id(fid);
        response->mutable_file_info()->set_file_size(request->file_data().file_size());
        response->mutable_file_info()->set_file_name(request->file_data().file_name());
        std::cout << "[上传] " << request->file_data().file_name()
                  << " -> " << filename << std::endl;
    }

    void GetSingleFile(google::protobuf::RpcController*,
                       const mini::GetSingleFileReq* request,
                       mini::GetSingleFileRsp* response,
                       google::protobuf::Closure* done) override {
        brpc::ClosureGuard guard(done);
        response->set_request_id(request->request_id());

        std::string fid = request->file_id();
        std::string filename = _storage_path + fid;
        std::string body;
        if (!readFile(filename, body)) {
            response->set_success(false);
            response->set_errmsg("读取文件失败");
            return;
        }
        response->set_success(true);
        response->mutable_file_data()->set_file_id(fid);
        response->mutable_file_data()->set_file_content(body);
        std::cout << "[下载] " << filename << " (" << body.size() << " 字节)" << std::endl;
    }

private:
    std::string _storage_path;
};

int main(int argc, char* argv[]) {
    brpc::Server server;
    FileServiceImpl service("./data/");               // 文件存到 ./data/
    if (server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE) != 0) {
        std::cerr << "添加服务失败" << std::endl; return -1;
    }
    brpc::ServerOptions options;
    options.idle_timeout_sec = -1;
    if (server.Start(10002, &options) != 0) {         // 监听 10002 端口
        std::cerr << "启动失败" << std::endl; return -1;
    }
    std::cout << "FileServer 已启动, 监听 10002, 存储目录 ./data/" << std::endl;
    server.RunUntilAskedToQuit();                     // 阻塞等待请求（Ctrl+C 退出）
    return 0;
}
