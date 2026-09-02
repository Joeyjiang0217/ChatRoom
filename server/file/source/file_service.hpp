#pragma once
// Business logic of the file storage service. Depends only on brpc + utils, not
// on etcd, so the core request path can be exercised without service discovery
// in the picture. When something breaks, that separation immediately tells you
// whether the bug is in the business logic or in discovery.
#include <brpc/server.h>
#include <string>
#include <vector>
#include <filesystem>
#include "utils.hpp"
#include "logger.hpp"
#include "file.pb.h"

namespace chat_im {

// Per-file size cap of 10MB.
// Why cap at all: brpc enforces a maximum message body (64MB by default) and
// protobuf has its own limits, but more importantly an uncapped upload lets a
// single request exhaust memory or disk. An explicit rejection beats failing
// unpredictably deeper in the stack.
static constexpr int64_t kMaxFileSize = 10 * 1024 * 1024;

class FileServiceImpl : public chat_im::FileService {
public:
    explicit FileServiceImpl(const std::string &storage_path) : _storage_path(storage_path) {
        if (_storage_path.empty()) _storage_path = "./data/";
        if (_storage_path.back() != '/') _storage_path.push_back('/');
        if (makeDirs(_storage_path) == false) {
            LOG_FATAL("failed to create storage root: {}", _storage_path);
            abort();  // without storage this service has no reason to exist: fail fast
        }
        LOG_INFO("storage root: {}", _storage_path);
    }
    ~FileServiceImpl() {}

    // --------------------------------------------------- reserve an upload id
    // ★ This RPC was declared in file.proto and routed by the gateway
    // (/service/file/prepare_upload) but never implemented, so brpc answered
    // "[E2001] Method PrepareUpload() not implemented." to every call, the
    // gateway classified that as a transport failure, and the route returned a
    // permanent 503. It is the oldest service here and the route was added with
    // the gateway; nothing failed loudly enough for anyone to notice, because
    // the integration tier tests it against a stub that implements everything.
    //
    // Two jobs, and it is deliberately STATELESS -- it writes nothing and
    // reserves nothing on disk:
    //
    //   1. Refuse an oversized upload BEFORE the caller spends the bandwidth.
    //      The check is against the same kMaxFileSize the write path enforces,
    //      so a declared size that passes here cannot be rejected there for
    //      size. (The write path still checks the ACTUAL bytes: the declared
    //      size is untrusted input, and this is a courtesy, not a gate.)
    //
    //   2. Hand out the id the caller will upload under, which is what makes a
    //      retry idempotent -- a resend writes the same path and the file
    //      exists once. Without a pre-allocated id, a retry after a lost
    //      response stores the same bytes twice under two ids.
    //
    // Statelessness is the point of (2), not a shortcut around it: the id is
    // just a name, and _saveOne validates any id it is given before touching a
    // path, so an unused reservation costs nothing and a forged one buys
    // nothing.
    void PrepareUpload(google::protobuf::RpcController *,
                       const ::chat_im::PrepareUploadReq *request,
                       ::chat_im::PrepareUploadRsp *response,
                       ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard rpc_guard(done);  // RAII: every return path replies
        response->set_request_id(request->request_id());

        const int64_t declared = request->file_size();
        if (declared <= 0) {
            LOG_ERROR("{} prepare-upload rejected: declared size {} is not positive",
                      request->request_id(), declared);
            response->set_success(false);
            response->set_errmsg("declared file size must be positive");
            return;
        }
        if (declared > kMaxFileSize) {
            LOG_ERROR("{} prepare-upload rejected: declared size {} exceeds the limit {}",
                      request->request_id(), declared, kMaxFileSize);
            response->set_success(false);
            response->set_errmsg("file exceeds the size limit of " +
                                 std::to_string(kMaxFileSize) + " bytes");
            return;
        }

        const std::string fid = uuid();
        response->set_success(true);
        response->set_file_id(fid);
        LOG_DEBUG("{} prepare-upload issued id {} for {} bytes", request->request_id(), fid,
                  declared);
    }

    // ------------------------------------------------------- upload one file
    void PutSingleFile(google::protobuf::RpcController *,
                       const ::chat_im::PutSingleFileReq *request,
                       ::chat_im::PutSingleFileRsp *response,
                       ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard rpc_guard(done);  // RAII: every return path replies
        response->set_request_id(request->request_id());

        std::string errmsg;
        if (_saveOne(request->file_data(), response->mutable_file_info(), errmsg) == false) {
            LOG_ERROR("{} single-file upload failed: {}", request->request_id(), errmsg);
            response->clear_file_info();
            response->set_success(false);
            response->set_errmsg(errmsg);
            return;
        }
        response->set_success(true);
        LOG_DEBUG("{} single-file upload succeeded: {}", request->request_id(),
                  response->file_info().file_id());
    }

    // --------------------------------------------------- upload many files
    void PutMultiFile(google::protobuf::RpcController *,
                      const ::chat_im::PutMultiFileReq *request,
                      ::chat_im::PutMultiFileRsp *response,
                      ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard rpc_guard(done);
        response->set_request_id(request->request_id());

        std::vector<std::string> written;  // paths persisted so far, for rollback
        for (int i = 0; i < request->file_data_size(); ++i) {
            ::chat_im::FileMessageInfo info;
            std::string errmsg;
            if (_saveOne(request->file_data(i), &info, errmsg) == false) {
                // Roll back the files already written in this batch. Otherwise
                // "reply failure but some files landed on disk" leaves orphans
                // that nothing will ever reference or clean up.
                size_t rollback = 0;
                for (const std::string &p : written) {
                    std::error_code ec;
                    if (std::filesystem::remove(p, ec)) ++rollback;
                }
                LOG_ERROR("{} batch upload failed at index {}: {}; rolled back {}/{}",
                          request->request_id(), i, errmsg, rollback, written.size());
                response->clear_file_info();
                response->set_success(false);
                response->set_errmsg(errmsg);
                return;
            }
            written.push_back(_pathOf(info.file_id()));
            response->add_file_info()->CopyFrom(info);
        }
        response->set_success(true);
        LOG_DEBUG("{} batch upload succeeded for {} files", request->request_id(),
                  request->file_data_size());
    }

    // ----------------------------------------------------- download one file
    void GetSingleFile(google::protobuf::RpcController *,
                       const ::chat_im::GetSingleFileReq *request,
                       ::chat_im::GetSingleFileRsp *response,
                       ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard rpc_guard(done);
        response->set_request_id(request->request_id());

        std::string errmsg;
        if (_loadOne(request->file_id(), response->mutable_file_data(), errmsg) == false) {
            LOG_ERROR("{} single-file download failed ({}): {}", request->request_id(),
                      request->file_id(), errmsg);
            response->clear_file_data();
            response->set_success(false);
            response->set_errmsg(errmsg);
            return;
        }
        response->set_success(true);
        LOG_DEBUG("{} single-file download succeeded: {}", request->request_id(),
                  request->file_id());
    }

    // --------------------------------------------------- download many files
    void GetMultiFile(google::protobuf::RpcController *,
                      const ::chat_im::GetMultiFileReq *request,
                      ::chat_im::GetMultiFileRsp *response,
                      ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard rpc_guard(done);
        response->set_request_id(request->request_id());

        for (int i = 0; i < request->file_id_list_size(); ++i) {
            const std::string &fid = request->file_id_list(i);
            ::chat_im::FileDownloadData data;
            std::string errmsg;
            if (_loadOne(fid, &data, errmsg) == false) {
                LOG_ERROR("{} batch download failed at index {} ({}): {}",
                          request->request_id(), i, fid, errmsg);
                response->clear_file_data();
                response->set_success(false);
                response->set_errmsg(errmsg);
                return;
            }
            // map<file_id, data>: the caller already holds the ids, so it can
            // look each entry up directly in O(1).
            (*response->mutable_file_data())[fid] = data;
        }
        response->set_success(true);
        LOG_DEBUG("{} batch download succeeded for {} files", request->request_id(),
                  request->file_id_list_size());
    }

private:
    // Maps a file_id to its directory using two levels of hash sharding:
    // root/a3/f2/.
    //
    // Why shard: with every file flat in a single directory, once the count
    // reaches the hundreds of thousands, directory lookups, readdir/ls and
    // backups all degrade noticeably. Splitting on the first four hex chars
    // (similar to git's objects/ layout) yields 256 buckets per level, which
    // thins out per-directory entry counts by two orders of magnitude.
    std::string _dirOf(const std::string &fid) const {
        return _storage_path + fid.substr(0, 2) + "/" + fid.substr(2, 2);
    }
    std::string _pathOf(const std::string &fid) const { return _dirOf(fid) + "/" + fid; }

    // Persists one file, filling file_id/size/name into `out` on success.
    bool _saveOne(const ::chat_im::FileUploadData &in,
                  ::chat_im::FileMessageInfo *out, std::string &errmsg) {
        const std::string &content = in.file_content();
        if (content.empty()) {
            errmsg = "file content is empty";
            return false;
        }
        if (static_cast<int64_t>(content.size()) > kMaxFileSize) {
            errmsg = "file exceeds the size limit of " + std::to_string(kMaxFileSize) + " bytes";
            return false;
        }
        // ★ The id may come from the caller now -- PrepareUpload hands one out
        // precisely so that a retried upload lands on the same path and the
        // file exists once instead of twice. Empty still means "generate one",
        // which is what keeps single-shot uploads working unchanged.
        //
        // ⚠️ A caller-supplied id is interpolated into a filesystem path, so it
        // is exactly as dangerous as the one on the download path and gets
        // exactly the same treatment: validFileId is an ALLOW-list (fixed
        // length, dashes at fixed offsets, lowercase hex elsewhere), which
        // keeps '/', '.' and '\\' out by construction rather than by
        // blacklisting "..". Anything else is refused before a path is built.
        std::string fid;
        if (in.file_id().empty()) {
            fid = uuid();
        } else if (validFileId(in.file_id())) {
            fid = in.file_id();
        } else {
            errmsg = "malformed file id";
            return false;
        }
        if (makeDirs(_dirOf(fid)) == false) {
            errmsg = "failed to create storage directory";
            return false;
        }
        if (writeFile(_pathOf(fid), content) == false) {
            errmsg = "failed to write file data";
            return false;
        }
        out->set_file_id(fid);
        // Report the size of what was ACTUALLY persisted rather than trusting
        // the caller-declared file_size (untrusted input).
        out->set_file_size(static_cast<int64_t>(content.size()));
        out->set_file_name(in.file_name());  // original name is echoed, not persisted
        return true;
    }

    // Loads one file.
    bool _loadOne(const std::string &fid,
                  ::chat_im::FileDownloadData *out, std::string &errmsg) {
        // The file_id on the download path comes from the caller and is
        // therefore untrusted. It MUST be validated against an allow-list
        // before being interpolated into a path, otherwise payloads like
        // "../../etc/passwd" could read arbitrary files off the host.
        if (validFileId(fid) == false) {
            errmsg = "malformed file id";
            return false;
        }
        std::string body;
        if (readFile(_pathOf(fid), body) == false) {
            errmsg = "file not found or unreadable";
            return false;
        }
        out->set_file_id(fid);
        out->set_file_content(body);
        return true;
    }

    std::string _storage_path;
};

}  // namespace chat_im
