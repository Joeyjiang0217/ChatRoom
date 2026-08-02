#pragma once
// Contract stub for the user service, which is NOT implemented in this
// repository.
//
// ⚠️ This is a test double. It is not, and must never be described as, an
// implementation of the user service: it has one RPC, no storage, no
// authentication and no registration.
//
// Standing one up rather than waiting for the real service is not just
// convenience. The message service reaches its upstream only through the proto
// contract plus etcd discovery, so if a stub is enough to exercise every path,
// the boundary is drawn in the right place -- and when the real service lands,
// nothing on this side changes.
//
// The decisive reason, though, is FAILURE. Degradation, retry and
// circuit-breaking are the paths most worth testing and the ones hardest to
// reach: making a real service fail on cue means killing processes or breaking
// networks mid-test. A stub can be told to fail on the next call.
#include <atomic>
#include <brpc/server.h>
#include "user.pb.h"
#include "logger.hpp"

namespace chat_im {

class FakeUserService : public UserService {
public:
    enum class Mode {
        Normal,     // answer every requested id
        Transport,  // fail at the transport layer (cntl->SetFailed)
        Business,   // reachable, but success=false
        Partial,    // answer only SOME ids -- legal for a batch call, and the
                    // case a caller using operator[] silently mishandles
    };

    void setMode(Mode m) { _mode.store(m); }
    int  calls() const   { return _calls.load(); }

    void GetMultiUserInfo(::google::protobuf::RpcController *controller,
                          const ::chat_im::GetMultiUserInfoReq *request,
                          ::chat_im::GetMultiUserInfoRsp *response,
                          ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        ++_calls;
        response->set_request_id(request->request_id());

        const Mode mode = _mode.load();
        if (mode == Mode::Transport) {
            // What a dead upstream looks like to brpc: cntl.Failed() is true and
            // the response body is meaningless. A caller checking only
            // rsp.success() would read this as a successful empty result.
            static_cast<brpc::Controller *>(controller)
                ->SetFailed(brpc::EINTERNAL, "fake user service is down");
            return;
        }
        if (mode == Mode::Business) {
            // Reachable, but refusing: the transport succeeded and success() is
            // false. Distinct from the case above, which is why both levels have
            // to be checked on every call.
            response->set_success(false);
            response->set_errmsg("fake user service refuses to answer");
            return;
        }

        int i = 0;
        for (const auto &uid : request->user_id_list()) {
            // In Partial mode drop every other id. Nothing about the batch
            // contract forbids this -- unresolved ids are simply absent, and it
            // is the caller's job to notice.
            if (mode == Mode::Partial && (i++ % 2) == 0) continue;
            UserInfo u;
            u.set_user_id(uid);
            u.set_nickname("nick-" + uid);
            u.set_description("stub profile");
            u.set_phone("13800000000");
            u.set_avatar_id("avatar-" + uid);
            (*response->mutable_users_info())[uid] = u;
        }
        response->set_success(true);
    }

private:
    std::atomic<Mode> _mode{Mode::Normal};
    std::atomic<int>  _calls{0};
};

}  // namespace chat_im
