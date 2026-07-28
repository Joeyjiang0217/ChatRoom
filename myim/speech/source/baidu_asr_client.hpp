#pragma once
// The production IAsrClient: Baidu short-utterance speech recognition.
//
// Note what this header does NOT include: any vendor SDK header. Those headers
// define non-inline free functions, so pulling them into more than one
// translation unit breaks the link. Hiding the vendor behind a pimpl turns that
// hazard into a structural guarantee -- baidu_asr_client.cc is the only place
// the SDK exists, and nothing else in the codebase can accidentally depend on
// it. The same boundary is what keeps the vendor's types (Json::Value, aip::*)
// out of the business logic entirely.
#include <memory>
#include <string>
#include "asr_client.hpp"

namespace chat_im {

class BaiduAsrClient : public IAsrClient {
public:
    using ptr = std::shared_ptr<BaiduAsrClient>;

    BaiduAsrClient(const std::string &app_id, const std::string &api_key,
                   const std::string &secret_key,
                   int socket_timeout_ms = 8000, int connect_timeout_ms = 3000);
    ~BaiduAsrClient() override;

    AsrOutcome Recognize(const AsrRequest &req) override;

    // Acquires the credential eagerly, while still single-threaded. See
    // IAsrClient::WarmUp -- here it additionally sidesteps the vendor SDK's
    // unsynchronized token cache by making sure the only write happens before
    // any worker thread exists.
    bool WarmUp() override;

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

}  // namespace chat_im
