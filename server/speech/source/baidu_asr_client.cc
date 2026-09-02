// The ONLY translation unit that includes the vendor SDK. See the header for
// why, and third/README.md for the SDK defects this file works around.
#include "baidu_asr_client.hpp"

#include <json/json.h>
#include <chrono>

#include "aip-cpp-sdk/speech.h"
#include "logger.hpp"
#include "token_cache.hpp"
#include "upstream_error.hpp"

namespace chat_im {
namespace {

// getAccessToken() does not report failure by returning an empty string: on a
// transport error it returns a JSON document rendered as text. Handing that to
// the upstream as a credential produces a baffling authentication error much
// later, so it is rejected right where it is produced.
bool LooksLikeCredential(const std::string &token) {
    return !token.empty() && token.find('{') == std::string::npos &&
           token.find('"') == std::string::npos;
}

}  // namespace

// Private inheritance: "implemented in terms of" aip::Speech.
//   * it grants access to the SDK's PROTECTED getAccessToken(), which is the
//     only supported way to obtain a credential without also performing a
//     (billed) recognition
//   * it keeps the vendor's public API out of ours -- no caller can reach
//     aip::Speech through this type
//   * the vendor's class has no virtual destructor, and private inheritance
//     removes the implicit conversion that would make deleting through a base
//     pointer possible in the first place
struct BaiduAsrClient::Impl : private aip::Speech {
    Impl(const std::string &app_id, const std::string &api_key, const std::string &secret_key,
         int socket_timeout_ms, int connect_timeout_ms)
        : aip::Speech(app_id, api_key, secret_key),
          tokens([this] {
              const std::string t = getAccessToken();
              return LooksLikeCredential(t) ? t : std::string();
          }) {
        // The SDK defaults to 10s for both. The socket timeout is the innermost
        // deadline in the whole call chain, so it must stay comfortably below
        // this service's own budget -- otherwise the caller gives up first and
        // leaves an orphan request running (and possibly billing) upstream.
        setSocketTimeoutInMillis(socket_timeout_ms);
        setConnectionTimeoutInMillis(connect_timeout_ms);
    }

    // Builds the request body by hand instead of calling Speech::recognize().
    // That method hardcodes `cuid` to the API key -- the vendor documents cuid
    // as the END USER's identifier, used for unique-user accounting -- and
    // offers no way to pass dev_pid, which selects the language model. Going
    // through the public request_asr() keeps both under our control without
    // modifying a single line of vendored code.
    Json::Value Call(const AsrRequest &req, const std::string &token) {
        Json::Value body;
        // Types follow the vendor's REST documentation: rate/channel/dev_pid/len
        // are numbers, not strings (the SDK sends some of them as strings).
        body["format"]  = UpstreamFormatName(req.format);
        body["rate"]    = req.sample_rate;
        body["channel"] = kChannelsMono;
        body["dev_pid"] = DevPidOf(req.language);
        body["cuid"]    = req.user_id.empty() ? std::string("chat-im-anonymous") : req.user_id;
        body["token"]   = token;
        body["speech"]  = aip::base64_encode(req.audio.c_str(),
                                             static_cast<unsigned int>(req.audio.size()));
        // `len` is the ORIGINAL byte count, not the base64 length. Sending the
        // encoded length here is a classic way to get an opaque 3300.
        body["len"] = static_cast<Json::Int64>(req.audio.size());
        return request_asr(_asr, body);
    }

    static constexpr int kChannelsMono = 1;
    TokenCache tokens;
};

BaiduAsrClient::BaiduAsrClient(const std::string &app_id, const std::string &api_key,
                               const std::string &secret_key, int socket_timeout_ms,
                               int connect_timeout_ms)
    : _impl(std::make_unique<Impl>(app_id, api_key, secret_key, socket_timeout_ms,
                                   connect_timeout_ms)) {}

BaiduAsrClient::~BaiduAsrClient() = default;

bool BaiduAsrClient::WarmUp() {
    const std::string token = _impl->tokens.Get();
    if (token.empty()) {
        LOG_ERROR("failed to acquire an upstream credential at startup; check app_id/api_key/secret_key");
        return false;
    }
    LOG_INFO("upstream credential acquired at startup ({} bytes)", token.size());
    return true;
}

AsrOutcome BaiduAsrClient::Recognize(const AsrRequest &req) {
    // One refresh + one retry, driven by the upstream's own verdict rather than
    // by a locally computed expiry. Safe to retry precisely because an
    // authentication failure means the request was never processed -- the same
    // argument does NOT hold for timeouts, which are therefore never retried.
    const Json::Value reply = CallWithCredentialRetry(
        [this] { return _impl->tokens.Get(); },
        [this, &req](const std::string &token) { return _impl->Call(req, token); },
        [](const Json::Value &r) { return UpstreamErrNo(r) == kUpstreamAuthErrNo; },
        [this, &req](const std::string &stale) {
            LOG_WARN("{} upstream rejected the credential, refreshing once", req.request_id);
            return _impl->tokens.Refresh(stale);
        });
    return ParseUpstreamResponse(reply);
}

}  // namespace chat_im
