#pragma once
// Business logic of the speech recognition service.
//
// It is deliberately thin: validate, delegate, shape the reply. Everything that
// makes this service interesting -- credential handling, throttling, vendor
// error mapping -- lives behind IAsrClient, which is what lets the whole
// request path be tested without a network or an account.
//
// Note what this service does NOT do: it stores nothing. There is no schema, no
// migration, no recovery after a crash, and any instance can serve any request.
// The one piece of state that matters is not even in this process -- it is the
// upstream quota, and the only way to "design" for it is to throttle.
#include <brpc/server.h>
#include <chrono>
#include <string>
#include "asr_client.hpp"
#include "audio.hpp"
#include "logger.hpp"
#include "speech.pb.h"

namespace chat_im {

class SpeechServiceImpl : public chat_im::SpeechService {
public:
    // Dependency injection: the recognition client is built outside and handed
    // in, so production gets the vendor implementation (wrapped in a throttle)
    // and tests get a fake, with no code path differing between them.
    SpeechServiceImpl(const IAsrClient::ptr &asr, const AudioLimits &limits)
        : _asr(asr), _limits(limits) {
        if (!_asr) {
            LOG_FATAL("speech service constructed without a recognition client");
            abort();  // without an upstream this service has no reason to exist
        }
    }
    ~SpeechServiceImpl() {}

    void SpeechRecognition(google::protobuf::RpcController *,
                           const ::chat_im::SpeechRecognitionReq *request,
                           ::chat_im::SpeechRecognitionRsp *response,
                           ::google::protobuf::Closure *done) override {
        brpc::ClosureGuard rpc_guard(done);  // RAII: every return path replies
        response->set_request_id(request->request_id());

        // An old client that omits sample_rate sends 0; 0 is not a legal rate,
        // which is what makes it usable as "unspecified".
        const int32_t rate = NormalizeSampleRate(request->sample_rate());

        // Local validation first. The upstream would reject the same payloads,
        // but only after a public-internet round trip and one unit of a finite
        // daily quota -- and it would give the user a far worse message.
        std::string errmsg;
        const SpeechErrorCode invalid =
            ValidateAudio(request->speech_content(), request->format(), rate, _limits, &errmsg);
        if (invalid != SPEECH_OK) {
            LOG_ERROR("{} rejected locally: {} (user={}, bytes={}, rate={})",
                      request->request_id(), errmsg, request->user_id(),
                      request->speech_content().size(), rate);
            return _fail(response, invalid, errmsg, 0, "");
        }

        AsrRequest asr_req;
        asr_req.audio       = request->speech_content();
        asr_req.format      = request->format();
        asr_req.sample_rate = rate;
        asr_req.language    = request->language();
        asr_req.user_id     = request->user_id();
        asr_req.request_id  = request->request_id();

        const auto started = std::chrono::steady_clock::now();
        const AsrOutcome outcome = _asr->Recognize(asr_req);
        const int64_t elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - started)
                                       .count();

        // Fixed log field set for every outcome. `request_id` is what our users
        // can quote and `upstream_request_id` is what the vendor's support
        // requires, so the two must appear on the SAME line -- otherwise a
        // complaint can never be tied back to an upstream call.
        if (outcome.code != SPEECH_OK) {
            LOG_ERROR("{} recognition failed: code={} sn={} upstream_ms={} user={} bytes={} rate={} msg={}",
                      request->request_id(), static_cast<int>(outcome.code),
                      outcome.upstream_request_id, elapsed_ms, request->user_id(),
                      request->speech_content().size(), rate, outcome.message);
            return _fail(response, outcome.code, outcome.message, outcome.retry_after_ms,
                         outcome.upstream_request_id);
        }

        LOG_DEBUG("{} recognition succeeded: sn={} upstream_ms={} user={} bytes={} rate={} chars={}",
                  request->request_id(), outcome.upstream_request_id, elapsed_ms,
                  request->user_id(), request->speech_content().size(), rate,
                  outcome.text.size());
        response->set_success(true);
        response->set_error_code(SPEECH_OK);
        response->set_recognition_result(outcome.text);
        response->set_upstream_request_id(outcome.upstream_request_id);
    }

private:
    // Every rejection is a NORMAL rpc reply carrying a failure, never an RPC
    // level error. An RPC error would be retried by the framework on a
    // different node, and since every node shares one upstream allowance that
    // spreads load instead of shedding it -- with the default max_retry of 3
    // and zero backoff, throttling would amplify traffic rather than limit it.
    // The rule of thumb: would this failure go away on another machine? If not,
    // it is a business error code.
    void _fail(::chat_im::SpeechRecognitionRsp *response, SpeechErrorCode code,
               const std::string &errmsg, int32_t retry_after_ms, const std::string &sn) {
        response->set_success(false);
        response->set_error_code(code);
        response->set_errmsg(errmsg);
        if (retry_after_ms > 0) response->set_retry_after_ms(retry_after_ms);
        if (!sn.empty()) response->set_upstream_request_id(sn);
    }

    IAsrClient::ptr _asr;
    AudioLimits     _limits;
};

}  // namespace chat_im
