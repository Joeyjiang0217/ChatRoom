// 精简版测试客户端：模拟"别的服务"来上传/下载，验证闭环
#include <brpc/channel.h>
#include <fstream>
#include <iostream>
#include "mini.pb.h"

// 读本地文件进内存（准备上传）
bool readFile(const std::string &fn, std::string &body) {
    std::ifstream ifs(fn, std::ios::binary);
    if (!ifs) return false;
    body.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    return true;
}
// 把下载回来的内容写成本地文件（用于验证）
void writeFile(const std::string &fn, const std::string &body) {
    std::ofstream ofs(fn, std::ios::binary);
    ofs.write(body.data(), body.size());
}

int main(int argc, char* argv[]) {
    // 上传哪个文件：默认 mini.proto，也可命令行指定 ./file_client 某文件
    std::string src = (argc >= 2) ? argv[1] : "mini.proto";

    // 1. 建立到服务端的信道（网线）
    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = "baidu_std";
    options.timeout_ms = 3000;
    if (channel.Init("127.0.0.1:10002", &options) != 0) {
        std::cerr << "连接服务端失败" << std::endl; return -1;
    }
    mini::FileService_Stub stub(&channel);            // 遥控器

    // 2. 上传
    std::string body;
    if (!readFile(src, body)) { std::cerr << "本地文件读取失败: " << src << std::endl; return -1; }

    mini::PutSingleFileReq put_req;
    put_req.set_request_id("req-1");
    put_req.mutable_file_data()->set_file_name(src);
    put_req.mutable_file_data()->set_file_size(body.size());
    put_req.mutable_file_data()->set_file_content(body);

    brpc::Controller put_cntl;
    mini::PutSingleFileRsp put_rsp;
    stub.PutSingleFile(&put_cntl, &put_req, &put_rsp, nullptr);
    if (put_cntl.Failed() || !put_rsp.success()) {
        std::cerr << "上传失败: "
                  << (put_cntl.Failed() ? put_cntl.ErrorText() : put_rsp.errmsg()) << std::endl;
        return -1;
    }
    std::string fid = put_rsp.file_info().file_id();
    std::cout << "上传成功, 拿到 file_id = " << fid << std::endl;

    // 3. 下载（凭 file_id 取回，存成 downloaded.<原文件名>）
    mini::GetSingleFileReq get_req;
    get_req.set_request_id("req-2");
    get_req.set_file_id(fid);

    brpc::Controller get_cntl;
    mini::GetSingleFileRsp get_rsp;
    stub.GetSingleFile(&get_cntl, &get_req, &get_rsp, nullptr);
    if (get_cntl.Failed() || !get_rsp.success()) {
        std::cerr << "下载失败: "
                  << (get_cntl.Failed() ? get_cntl.ErrorText() : get_rsp.errmsg()) << std::endl;
        return -1;
    }

    std::string out = "downloaded_output";
    writeFile(out, get_rsp.file_data().file_content());
    std::cout << "下载成功, 已写入 " << out << " ("
              << get_rsp.file_data().file_content().size() << " 字节)" << std::endl;
    std::cout << "用 [diff " << src << " " << out << "] 验证内容是否一致" << std::endl;
    return 0;
}
