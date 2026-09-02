// Direct-connect client: hardcoded ip:port, bypasses etcd service discovery.
// Walks the full upload -> download -> byte-for-byte comparison round trip and
// checks a handful of negative cases.
//   ./direct_client --server=127.0.0.1:10002
#include <brpc/channel.h>
#include <gflags/gflags.h>
#include <iostream>
#include <string>
#include "logger.hpp"
#include "utils.hpp"
#include "file.pb.h"

DEFINE_string(server, "127.0.0.1:10002", "server address, ip:port");

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const std::string &what) {
    if (ok) { ++g_pass; std::cout << "[ OK ] " << what << std::endl; }
    else    { ++g_fail; std::cout << "[FAIL] " << what << std::endl; }
}

// Builds a payload containing '\0' and 0xFF bytes: required to actually prove
// binary fidelity over the wire.
static std::string makeBinaryPayload(int repeat) {
    std::string data;
    for (int i = 0; i < 256; ++i) data.push_back(static_cast<char>(i));
    data += std::string("\0\0head\0tail\0", 12);
    std::string out;
    for (int i = 0; i < repeat; ++i) out += data;
    return out;
}

int main(int argc, char *argv[]) {
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(false, "", 0);

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.connect_timeout_ms = 1000;
    options.timeout_ms = 10000;
    options.max_retry = 3;
    options.protocol = "baidu_std";
    if (channel.Init(FLAGS_server.c_str(), &options) != 0) {
        std::cout << "failed to connect to " << FLAGS_server << std::endl;
        return -1;
    }
    chat_im::FileService_Stub stub(&channel);

    // ------------------------------------- 1. single file upload/download trip
    const std::string payload = makeBinaryPayload(4);  // ~1KB, contains '\0'
    std::string single_fid;
    {
        chat_im::PutSingleFileReq req;
        chat_im::PutSingleFileRsp rsp;
        brpc::Controller cntl;
        req.set_request_id(chat_im::uuid());
        req.mutable_file_data()->set_file_name("binary.dat");
        req.mutable_file_data()->set_file_size(payload.size());
        req.mutable_file_data()->set_file_content(payload);

        stub.PutSingleFile(&cntl, &req, &rsp, nullptr);
        check(!cntl.Failed(), "PutSingleFile is reachable");
        if (cntl.Failed()) { std::cout << cntl.ErrorText() << std::endl; return -1; }
        check(rsp.success(), "PutSingleFile succeeds");
        check(chat_im::validFileId(rsp.file_info().file_id()), "returned file_id is well formed");
        check(rsp.file_info().file_size() == (int64_t)payload.size(),
              "returned file_size matches the actual content size");
        check(rsp.file_info().file_name() == "binary.dat", "original file name is echoed back");
        single_fid = rsp.file_info().file_id();
        std::cout << "       file_id = " << single_fid << std::endl;
    }
    {
        chat_im::GetSingleFileReq req;
        chat_im::GetSingleFileRsp rsp;
        brpc::Controller cntl;
        req.set_request_id(chat_im::uuid());
        req.set_file_id(single_fid);

        stub.GetSingleFile(&cntl, &req, &rsp, nullptr);
        check(!cntl.Failed() && rsp.success(), "GetSingleFile succeeds");
        check(rsp.file_data().file_id() == single_fid, "downloaded file_id matches");
        // The key assertion: byte-for-byte equality proves the bytes channel is
        // binary safe end to end.
        check(rsp.file_data().file_content() == payload,
              "downloaded content equals the uploaded content byte for byte");
    }

    // --------------------------------------- 2. batch upload / batch download
    const std::string p1 = makeBinaryPayload(2), p2 = makeBinaryPayload(6);
    std::string fid1, fid2;
    {
        chat_im::PutMultiFileReq req;
        chat_im::PutMultiFileRsp rsp;
        brpc::Controller cntl;
        req.set_request_id(chat_im::uuid());
        auto *d1 = req.add_file_data();
        d1->set_file_name("a.bin"); d1->set_file_size(p1.size()); d1->set_file_content(p1);
        auto *d2 = req.add_file_data();
        d2->set_file_name("b.bin"); d2->set_file_size(p2.size()); d2->set_file_content(p2);

        stub.PutMultiFile(&cntl, &req, &rsp, nullptr);
        check(!cntl.Failed() && rsp.success(), "PutMultiFile succeeds");
        check(rsp.file_info_size() == 2, "batch upload returns two metadata entries");
        if (rsp.file_info_size() == 2) {
            // repeated: results correspond to the request by ORDER
            fid1 = rsp.file_info(0).file_id();
            fid2 = rsp.file_info(1).file_id();
            check(rsp.file_info(0).file_name() == "a.bin" &&
                  rsp.file_info(1).file_name() == "b.bin",
                  "batch results preserve request ordering");
        }
    }
    {
        chat_im::GetMultiFileReq req;
        chat_im::GetMultiFileRsp rsp;
        brpc::Controller cntl;
        req.set_request_id(chat_im::uuid());
        req.add_file_id_list(fid1);
        req.add_file_id_list(fid2);

        stub.GetMultiFile(&cntl, &req, &rsp, nullptr);
        check(!cntl.Failed() && rsp.success(), "GetMultiFile succeeds");
        const auto &m = rsp.file_data();
        check(m.find(fid1) != m.end() && m.find(fid2) != m.end(),
              "both file_ids are present in the returned map");
        if (m.find(fid1) != m.end()) check(m.at(fid1).file_content() == p1,
                                           "batch download entry #1 matches");
        if (m.find(fid2) != m.end()) check(m.at(fid2).file_content() == p2,
                                           "batch download entry #2 matches");
    }

    // ---------------------------------------------------- 3. negative cases
    {   // A traversal payload must be rejected without taking the server down.
        chat_im::GetSingleFileReq req;
        chat_im::GetSingleFileRsp rsp;
        brpc::Controller cntl;
        req.set_request_id(chat_im::uuid());
        req.set_file_id("../../etc/passwd");
        stub.GetSingleFile(&cntl, &req, &rsp, nullptr);
        check(!cntl.Failed(), "traversal payload: RPC still completes (server survived)");
        check(!rsp.success(), "traversal payload: rejected (success = false)");
        std::cout << "       errmsg = " << rsp.errmsg() << std::endl;
    }
    {   // A well-formed but nonexistent id.
        chat_im::GetSingleFileReq req;
        chat_im::GetSingleFileRsp rsp;
        brpc::Controller cntl;
        req.set_request_id(chat_im::uuid());
        req.set_file_id("00000000-00000000-ffff");
        stub.GetSingleFile(&cntl, &req, &rsp, nullptr);
        check(!cntl.Failed() && !rsp.success(),
              "unknown file_id: failure arrives as a response, not a crash");
    }
    {   // Empty content must be rejected.
        chat_im::PutSingleFileReq req;
        chat_im::PutSingleFileRsp rsp;
        brpc::Controller cntl;
        req.set_request_id(chat_im::uuid());
        req.mutable_file_data()->set_file_name("empty.bin");
        req.mutable_file_data()->set_file_size(0);
        req.mutable_file_data()->set_file_content("");
        stub.PutSingleFile(&cntl, &req, &rsp, nullptr);
        check(!cntl.Failed() && !rsp.success(), "empty content: rejected");
    }
    {   // Anything past the 10MB cap must be rejected.
        chat_im::PutSingleFileReq req;
        chat_im::PutSingleFileRsp rsp;
        brpc::Controller cntl;
        req.set_request_id(chat_im::uuid());
        req.mutable_file_data()->set_file_name("toobig.bin");
        std::string big(11 * 1024 * 1024, 'x');
        req.mutable_file_data()->set_file_size(big.size());
        req.mutable_file_data()->set_file_content(big);
        stub.PutSingleFile(&cntl, &req, &rsp, nullptr);
        check(!cntl.Failed() && !rsp.success(), "over the 10MB cap: rejected");
        std::cout << "       errmsg = " << rsp.errmsg() << std::endl;
    }

    std::cout << "\n===== direct test result: " << g_pass << " passed, " << g_fail
              << " failed =====" << std::endl;
    return g_fail == 0 ? 0 : 1;
}
