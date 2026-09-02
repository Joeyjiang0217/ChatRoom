// Integration test client for the file storage service.
//   - Reaches the service through etcd service discovery: this file contains no
//     hardcoded ip:port anywhere.
//   - gtest matrix covering happy paths, negative paths, binary fidelity,
//     near-limit sizes, batch rollback and concurrency.
//
// Requires a running etcd plus at least one file_server instance:
//   ./file_server --listen_port=10002 --storage_path=./data/
//   ./file_client --storage_path=./data/
//
// Test design note: no state is shared between test cases. Each case uploads
// the data it needs and then reads it back, so cases can run individually or in
// any order. Passing a file_id from one TEST to another through a global would
// create a hidden ordering dependency and break `--gtest_filter` runs.
#include <brpc/channel.h>
#include <gflags/gflags.h>
#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "channel.hpp"
#include "etcd.hpp"
#include "file.pb.h"
#include "logger.hpp"
#include "utils.hpp"

DEFINE_bool(run_mode, false, "run mode: false = debug (log to terminal), true = release");
DEFINE_string(log_file, "", "log output file, used in release mode");
DEFINE_int32(log_level, 0, "log level, used in release mode");

DEFINE_string(etcd_host, "http://127.0.0.1:2379", "service registry address");
DEFINE_string(base_service, "/service", "root directory for service registration");
DEFINE_string(file_service, "/service/file_service", "name of the service under test");
DEFINE_string(storage_path, "./data/", "server storage root, used by the rollback test");

// Discovery infrastructure is process-wide and set up once in main(); only the
// channel is shared, never any test data.
static chat_im::ServiceManager::ptr g_sm;
static chat_im::Discovery::ptr g_discovery;

// Every test resolves the service through discovery on demand, which also
// exercises round-robin selection.
static chat_im::ServiceChannel::ChannelPtr channel() {
    auto ch = g_sm->choose(FLAGS_file_service);
    EXPECT_TRUE(ch != nullptr) << "no available instance of " << FLAGS_file_service;
    return ch;
}

// Payload containing '\0' and 0xFF bytes: required to prove binary fidelity.
static std::string makeBinaryPayload(int repeat) {
    std::string unit;
    for (int i = 0; i < 256; ++i) unit.push_back(static_cast<char>(i));
    unit += std::string("\0\0head\0tail\0", 12);
    std::string out;
    for (int i = 0; i < repeat; ++i) out += unit;
    return out;
}

// Uploads one payload and returns its file_id ("" on failure).
static std::string uploadOne(const std::string &content, const std::string &name) {
    auto ch = channel();
    if (!ch) return "";
    chat_im::FileService_Stub stub(ch.get());
    chat_im::PutSingleFileReq req;
    chat_im::PutSingleFileRsp rsp;
    brpc::Controller cntl;
    req.set_request_id(chat_im::uuid());
    req.mutable_file_data()->set_file_name(name);
    req.mutable_file_data()->set_file_size(content.size());
    req.mutable_file_data()->set_file_content(content);
    stub.PutSingleFile(&cntl, &req, &rsp, nullptr);
    if (cntl.Failed() || !rsp.success()) return "";
    return rsp.file_info().file_id();
}

static size_t countStoredFiles() {
    size_t n = 0;
    std::error_code ec;
    if (!std::filesystem::exists(FLAGS_storage_path, ec)) return 0;
    for (auto it = std::filesystem::recursive_directory_iterator(FLAGS_storage_path, ec);
         it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        if (it->is_regular_file(ec)) ++n;
    }
    return n;
}

// =============================================================== happy paths
TEST(PutGetSingle, RoundTripPreservesBytesExactly) {
    const std::string payload = makeBinaryPayload(8);  // ~2KB with embedded NULs
    const std::string fid = uploadOne(payload, "binary.dat");
    ASSERT_FALSE(fid.empty());
    ASSERT_TRUE(chat_im::validFileId(fid)) << fid;

    auto ch = channel();
    ASSERT_TRUE(ch != nullptr);
    chat_im::FileService_Stub stub(ch.get());
    chat_im::GetSingleFileReq req;
    chat_im::GetSingleFileRsp rsp;
    brpc::Controller cntl;
    req.set_request_id(chat_im::uuid());
    req.set_file_id(fid);
    stub.GetSingleFile(&cntl, &req, &rsp, nullptr);

    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    ASSERT_EQ(rsp.file_data().file_id(), fid);
    ASSERT_EQ(rsp.file_data().file_content().size(), payload.size());
    ASSERT_TRUE(rsp.file_data().file_content() == payload) << "content differs byte-wise";
}

TEST(PutGetSingle, EchoesRequestIdBack) {
    auto ch = channel();
    ASSERT_TRUE(ch != nullptr);
    chat_im::FileService_Stub stub(ch.get());
    chat_im::PutSingleFileReq req;
    chat_im::PutSingleFileRsp rsp;
    brpc::Controller cntl;
    const std::string rid = chat_im::uuid();
    req.set_request_id(rid);
    req.mutable_file_data()->set_file_name("echo.bin");
    req.mutable_file_data()->set_file_content("hello");
    req.mutable_file_data()->set_file_size(5);
    stub.PutSingleFile(&cntl, &req, &rsp, nullptr);

    ASSERT_FALSE(cntl.Failed());
    // The server must echo request_id verbatim: that is what lets a caller
    // correlate a response with its request and stitch logs across services.
    ASSERT_EQ(rsp.request_id(), rid);
}

TEST(PutGetSingle, ReportsActualSizeNotTheDeclaredOne) {
    auto ch = channel();
    ASSERT_TRUE(ch != nullptr);
    chat_im::FileService_Stub stub(ch.get());
    chat_im::PutSingleFileReq req;
    chat_im::PutSingleFileRsp rsp;
    brpc::Controller cntl;
    req.set_request_id(chat_im::uuid());
    req.mutable_file_data()->set_file_name("liar.bin");
    req.mutable_file_data()->set_file_content("1234567890");  // 10 real bytes
    req.mutable_file_data()->set_file_size(999999);           // caller lies
    stub.PutSingleFile(&cntl, &req, &rsp, nullptr);

    ASSERT_FALSE(cntl.Failed());
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    // Caller-declared metadata is untrusted; the server reports what it stored.
    ASSERT_EQ(rsp.file_info().file_size(), 10);
}

TEST(PutGetMulti, BatchRoundTripAndMapLookup) {
    const std::string p1 = makeBinaryPayload(2);
    const std::string p2 = makeBinaryPayload(6);

    auto ch = channel();
    ASSERT_TRUE(ch != nullptr);
    chat_im::FileService_Stub stub(ch.get());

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

        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_TRUE(rsp.success()) << rsp.errmsg();
        ASSERT_EQ(rsp.file_info_size(), 2);
        // repeated: entries correspond to the request by position
        ASSERT_EQ(rsp.file_info(0).file_name(), "a.bin");
        ASSERT_EQ(rsp.file_info(1).file_name(), "b.bin");
        fid1 = rsp.file_info(0).file_id();
        fid2 = rsp.file_info(1).file_id();
        ASSERT_NE(fid1, fid2);
    }
    {
        chat_im::GetMultiFileReq req;
        chat_im::GetMultiFileRsp rsp;
        brpc::Controller cntl;
        req.set_request_id(chat_im::uuid());
        req.add_file_id_list(fid1);
        req.add_file_id_list(fid2);
        stub.GetMultiFile(&cntl, &req, &rsp, nullptr);

        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_TRUE(rsp.success()) << rsp.errmsg();
        const auto &m = rsp.file_data();
        ASSERT_EQ(m.size(), 2u);
        // map keyed by file_id: look each entry up directly, no scanning
        ASSERT_TRUE(m.find(fid1) != m.end());
        ASSERT_TRUE(m.find(fid2) != m.end());
        ASSERT_TRUE(m.at(fid1).file_content() == p1);
        ASSERT_TRUE(m.at(fid2).file_content() == p2);
    }
}

TEST(PutGetMulti, EmptyBatchIsNotAnError) {
    auto ch = channel();
    ASSERT_TRUE(ch != nullptr);
    chat_im::FileService_Stub stub(ch.get());
    {
        chat_im::PutMultiFileReq req;
        chat_im::PutMultiFileRsp rsp;
        brpc::Controller cntl;
        req.set_request_id(chat_im::uuid());
        stub.PutMultiFile(&cntl, &req, &rsp, nullptr);
        ASSERT_FALSE(cntl.Failed());
        ASSERT_TRUE(rsp.success());
        ASSERT_EQ(rsp.file_info_size(), 0);
    }
    {
        chat_im::GetMultiFileReq req;
        chat_im::GetMultiFileRsp rsp;
        brpc::Controller cntl;
        req.set_request_id(chat_im::uuid());
        stub.GetMultiFile(&cntl, &req, &rsp, nullptr);
        ASSERT_FALSE(cntl.Failed());
        ASSERT_TRUE(rsp.success());
        ASSERT_EQ(rsp.file_data().size(), 0u);
    }
}

// ============================================================ negative paths
TEST(Negative, PathTraversalPayloadsAreRejected) {
    auto ch = channel();
    ASSERT_TRUE(ch != nullptr);
    chat_im::FileService_Stub stub(ch.get());

    const char *payloads[] = {
        "../../etc/passwd", "..", ".", "/etc/passwd", "a/b",
        "....//....//etc/passwd", "1234567/-12345678-1234",
    };
    for (const char *p : payloads) {
        chat_im::GetSingleFileReq req;
        chat_im::GetSingleFileRsp rsp;
        brpc::Controller cntl;
        req.set_request_id(chat_im::uuid());
        req.set_file_id(p);
        stub.GetSingleFile(&cntl, &req, &rsp, nullptr);

        // The RPC itself must still complete: a hostile id is a business-level
        // rejection, never a crash or a dropped connection.
        ASSERT_FALSE(cntl.Failed()) << "payload took down the RPC: " << p;
        ASSERT_FALSE(rsp.success()) << "payload was NOT rejected: " << p;
        ASSERT_FALSE(rsp.has_file_data()) << "payload leaked data: " << p;
    }
}

TEST(Negative, WellFormedButUnknownIdFails) {
    auto ch = channel();
    ASSERT_TRUE(ch != nullptr);
    chat_im::FileService_Stub stub(ch.get());
    chat_im::GetSingleFileReq req;
    chat_im::GetSingleFileRsp rsp;
    brpc::Controller cntl;
    req.set_request_id(chat_im::uuid());
    req.set_file_id("00000000-00000000-ffff");  // valid shape, never stored
    stub.GetSingleFile(&cntl, &req, &rsp, nullptr);

    ASSERT_FALSE(cntl.Failed());
    ASSERT_FALSE(rsp.success());
    ASSERT_FALSE(rsp.errmsg().empty()) << "a failure must carry a reason";
}

TEST(Negative, EmptyContentIsRejected) {
    auto ch = channel();
    ASSERT_TRUE(ch != nullptr);
    chat_im::FileService_Stub stub(ch.get());
    chat_im::PutSingleFileReq req;
    chat_im::PutSingleFileRsp rsp;
    brpc::Controller cntl;
    req.set_request_id(chat_im::uuid());
    req.mutable_file_data()->set_file_name("empty.bin");
    req.mutable_file_data()->set_file_size(0);
    req.mutable_file_data()->set_file_content("");
    stub.PutSingleFile(&cntl, &req, &rsp, nullptr);

    ASSERT_FALSE(cntl.Failed());
    ASSERT_FALSE(rsp.success());
}

TEST(Negative, OverTheSizeCapIsRejected) {
    auto ch = channel();
    ASSERT_TRUE(ch != nullptr);
    chat_im::FileService_Stub stub(ch.get());
    chat_im::PutSingleFileReq req;
    chat_im::PutSingleFileRsp rsp;
    brpc::Controller cntl;
    req.set_request_id(chat_im::uuid());
    req.mutable_file_data()->set_file_name("toobig.bin");
    const std::string big(11 * 1024 * 1024, 'x');  // 11MB, cap is 10MB
    req.mutable_file_data()->set_file_size(big.size());
    req.mutable_file_data()->set_file_content(big);
    stub.PutSingleFile(&cntl, &req, &rsp, nullptr);

    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_FALSE(rsp.success());
    ASSERT_NE(rsp.errmsg().find("size limit"), std::string::npos) << rsp.errmsg();
}

// ================================================== batch failure atomicity
// A batch that fails partway must not leave the files it already wrote behind.
// Those files would be unreachable forever (the caller got a failure and never
// learned their ids), so they are pure leakage.
TEST(Batch, PartialFailureRollsBackAlreadyWrittenFiles) {
    const size_t before = countStoredFiles();

    auto ch = channel();
    ASSERT_TRUE(ch != nullptr);
    chat_im::FileService_Stub stub(ch.get());
    chat_im::PutMultiFileReq req;
    chat_im::PutMultiFileRsp rsp;
    brpc::Controller cntl;
    req.set_request_id(chat_im::uuid());

    const std::string good = makeBinaryPayload(2);
    auto *d1 = req.add_file_data();  // this one will be written
    d1->set_file_name("good.bin"); d1->set_file_size(good.size()); d1->set_file_content(good);
    const std::string big(11 * 1024 * 1024, 'x');
    auto *d2 = req.add_file_data();  // this one trips the size cap
    d2->set_file_name("bad.bin"); d2->set_file_size(big.size()); d2->set_file_content(big);

    stub.PutMultiFile(&cntl, &req, &rsp, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_FALSE(rsp.success());
    ASSERT_EQ(rsp.file_info_size(), 0) << "a failed batch must not report any ids";

    const size_t after = countStoredFiles();
    ASSERT_EQ(after, before) << "rollback failed: the batch leaked " << (after - before)
                            << " orphan file(s)";
}

// ============================================================== size limits
TEST(LargeFile, JustUnderTheCapRoundTrips) {
    // 9MB: under the 10MB service cap and well under brpc's default 64MB body
    // limit, so this proves the transport handles multi-megabyte payloads.
    const std::string payload(9 * 1024 * 1024, '\xA5');
    const std::string fid = uploadOne(payload, "large.bin");
    ASSERT_FALSE(fid.empty()) << "9MB upload should succeed";

    auto ch = channel();
    ASSERT_TRUE(ch != nullptr);
    chat_im::FileService_Stub stub(ch.get());
    chat_im::GetSingleFileReq req;
    chat_im::GetSingleFileRsp rsp;
    brpc::Controller cntl;
    req.set_request_id(chat_im::uuid());
    req.set_file_id(fid);
    stub.GetSingleFile(&cntl, &req, &rsp, nullptr);

    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    ASSERT_EQ(rsp.file_data().file_content().size(), payload.size());
    ASSERT_TRUE(rsp.file_data().file_content() == payload);
}

// =============================================================== concurrency
// brpc serves requests on multiple worker threads, so the handler and the id
// generator must be safe under real concurrency. This also proves that ids
// minted from different threads never collide.
TEST(Concurrency, ParallelUploadsAllSucceedWithUniqueIds) {
    constexpr int kThreads = 8;
    constexpr int kPerThread = 10;
    std::vector<std::vector<std::string>> results(kThreads);
    std::atomic<int> failures{0};

    std::vector<std::thread> pool;
    for (int t = 0; t < kThreads; ++t) {
        pool.emplace_back([t, &results, &failures]() {
            const std::string payload = makeBinaryPayload(1 + t);
            for (int i = 0; i < kPerThread; ++i) {
                const std::string fid = uploadOne(payload, "conc.bin");
                if (fid.empty()) { ++failures; continue; }
                results[t].push_back(fid);
            }
        });
    }
    for (auto &th : pool) th.join();

    ASSERT_EQ(failures.load(), 0) << "some concurrent uploads failed";
    std::set<std::string> unique;
    size_t total = 0;
    for (const auto &v : results) {
        total += v.size();
        for (const auto &id : v) unique.insert(id);
    }
    ASSERT_EQ(total, static_cast<size_t>(kThreads * kPerThread));
    ASSERT_EQ(unique.size(), total) << "duplicate file_id generated under concurrency";
}

int main(int argc, char *argv[]) {
    testing::InitGoogleTest(&argc, argv);
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(FLAGS_run_mode, FLAGS_log_file, FLAGS_log_level);

    // Wire discovery to channel management: etcd events drive channel
    // creation and teardown. Note there is no ip:port literal anywhere here --
    // the address comes entirely from the registry.
    g_sm = std::make_shared<chat_im::ServiceManager>();
    g_sm->declared(FLAGS_file_service);
    auto put_cb = std::bind(&chat_im::ServiceManager::onServiceOnline, g_sm.get(),
                            std::placeholders::_1, std::placeholders::_2);
    auto del_cb = std::bind(&chat_im::ServiceManager::onServiceOffline, g_sm.get(),
                            std::placeholders::_1, std::placeholders::_2);
    g_discovery = std::make_shared<chat_im::Discovery>(FLAGS_etcd_host, FLAGS_base_service,
                                                       put_cb, del_cb);

    // Discovery's initial pull happens asynchronously, so poll briefly instead
    // of sleeping a fixed amount of time.
    for (int i = 0; i < 50; ++i) {
        if (g_sm->choose(FLAGS_file_service) != nullptr) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (g_sm->choose(FLAGS_file_service) == nullptr) {
        LOG_FATAL("no instance of {} was discovered; is file_server running?",
                  FLAGS_file_service);
        return -1;
    }
    LOG_INFO("discovered {}, starting tests", FLAGS_file_service);

    const int rc = RUN_ALL_TESTS();
    // Tear discovery down explicitly, while its etcd client is still alive.
    // Leaving it to static destruction cancels the watcher too late and the
    // library complains that it "does not exit normally".
    g_discovery.reset();
    g_sm.reset();
    return rc;
}
