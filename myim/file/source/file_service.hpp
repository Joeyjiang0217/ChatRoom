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
        // The filename (= file_id) is generated server side, so the caller can
        // never influence the on-disk path and traversal cannot occur.
        const std::string fid = uuid();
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
