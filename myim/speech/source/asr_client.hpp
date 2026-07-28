#pragma once
// The seam between this service and whatever speech-recognition vendor sits
// behind it.
//
// Why this interface exists at all -- it is not ceremony:
//   1) The upstream is METERED. Every real call costs money and counts against
//      a daily quota, so the test suite must be able to run without making any.
//      That is only possible if the business logic depends on an abstraction it
//      can be handed a stand-in for.
//   2) Failures that matter most (rate limiting, expired credentials, silent
//      audio, timeouts) are precisely the ones that are hard to reproduce on
//      demand against a real service. Against a fake they are one line each.
//   3) Swapping vendors becomes "write one more implementation", with the
//      contract, the business logic, the throttle and every test untouched.
//
// Testability is a property of the DESIGN, not of the tests. Deciding this at
// the interface level is what makes everything downstream testable; no amount
// of effort in the test files can recover it afterwards.
#include <memory>
#include <string>
#include "speech.pb.h"

namespace chat_im {

// One recognition request, already validated and normalized.
struct AsrRequest {
    std::string audio;              // raw bytes, exactly as received
    AudioFormat format = AUDIO_PCM;
    int32_t     sample_rate = 16000;
    Language    language = LANG_MANDARIN;
    std::string user_id;            // forwarded as the vendor's per-user id
    std::string request_id;         // for log correlation only
};

// One recognition outcome. `code == SPEECH_OK` means `text` is valid; every
// other value means `text` is empty and `message` explains why.
struct AsrOutcome {
    SpeechErrorCode code = SPEECH_OK;
    std::string     text;
    std::string     message;
    // The vendor's own request identifier (Baidu calls it `sn`). Support
    // tickets require it; our users only ever know request_id. Both must be
    // reachable from a single log line.
    std::string     upstream_request_id;
    int32_t         retry_after_ms = 0;   // only set with UPSTREAM_RATE_LIMITED

    static AsrOutcome Ok(std::string text, std::string sn = {}) {
        AsrOutcome o;
        o.text = std::move(text);
        o.upstream_request_id = std::move(sn);
        return o;
    }
    static AsrOutcome Fail(SpeechErrorCode code, std::string message) {
        AsrOutcome o;
        o.code = code;
        o.message = std::move(message);
        return o;
    }
};

class IAsrClient {
public:
    using ptr = std::shared_ptr<IAsrClient>;
    virtual ~IAsrClient() = default;

    virtual AsrOutcome Recognize(const AsrRequest &req) = 0;

    // Called once at startup, while the process is still single-threaded.
    // Implementations that hold credentials use it to acquire them eagerly:
    // that removes the cold-start latency spike, avoids a thundering herd of
    // concurrent workers all authenticating at once, and turns "the keys are
    // wrong" from a runtime surprise into a startup failure.
    virtual bool WarmUp() { return true; }
};

}  // namespace chat_im
