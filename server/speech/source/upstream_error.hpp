#pragma once
// Translation between the vendor's wire format and this service's own vocabulary.
//
// Deliberately free functions over a Json::Value rather than methods on the
// client: the vendor's SDK headers define non-inline free functions, so they
// may appear in exactly ONE translation unit (see baidu_asr_client.cc). Keeping
// this mapping SDK-free means it can be unit tested directly -- and it is the
// part most worth testing, because getting the retryable/not-retryable split
// wrong is what turns a single failure into repeated charges.
#include <json/json.h>
#include <string>
#include "asr_client.hpp"
#include "speech.pb.h"

namespace chat_im {

// The vendor reports a stale/invalid credential with this code. It doubles as
// the trigger for a token refresh: an upstream FACT beats any local guess about
// expiry, which would have to cope with clock skew, an unknown lifetime and
// out-of-band revocation.
static constexpr int kUpstreamAuthErrNo = 3302;
// libcurl's CURLE_OPERATION_TIMEDOUT, hardcoded so this header stays free of
// curl includes.
static constexpr int kCurlTimedOut = 28;
// The SDK reports transport failures by putting the curl status under this key
// instead of returning the vendor's JSON.
static constexpr const char *kCurlErrorKey = "curl_error_code";

// Vendor-private numbers never travel beyond this function.
inline SpeechErrorCode MapUpstreamErrNo(int err_no) {
    switch (err_no) {
        // Caller's fault: the same input will fail again, so never retry.
        case 2000:  // data empty
        case 3300:  // invalid parameter
        case 3301:  // poor audio quality
        case 3309:  // format conversion failed
        case 3311:  // illegal sample rate
        case 3312:  // unsupported format
        case 3316:  // PCM conversion failed
            return INVALID_AUDIO;
        case 3308: return AUDIO_TOO_LONG;
        case 3310: return AUDIO_TOO_LARGE;
        case 3314: return AUDIO_TOO_SHORT;

        // Credentials. Handled internally with one refresh + one retry; if this
        // reaches the caller, the keys themselves are wrong.
        case kUpstreamAuthErrNo: return UPSTREAM_AUTH_FAILED;

        // Transient upstream trouble: backing off and retrying can work.
        case 3303:  // backend congestion
        case 3307:  // recognition backend error
        case 3313:  // backend parse timeout
        case 3315:  // backend processing timeout
            return UPSTREAM_ERROR;

        // Concurrency limit: retrying elsewhere is pointless (every instance
        // shares one allowance) but retrying later works.
        case 3304: return UPSTREAM_RATE_LIMITED;

        // Daily quota exhausted. Looks like 3304, but the correct reaction is
        // the opposite -- retrying cannot succeed today, it only wastes time
        // and possibly money. This pair is the whole reason a boolean success
        // flag is not enough for a metered dependency.
        case 3305: return QUOTA_EXHAUSTED;

        default: return UPSTREAM_ERROR;  // unknown codes: assume transient
    }
}

// Reads the vendor's error number out of a reply, or 0 if it reported success.
inline int UpstreamErrNo(const Json::Value &reply) {
    return reply.isMember("err_no") ? reply["err_no"].asInt() : 0;
}

// Converts one raw upstream reply into an outcome.
//
// Three cases the reference implementation gets wrong or ignores:
//   * transport failure -- the SDK signals it out-of-band via curl_error_code
//     and never sets err_no, so a naive reader sees "success"
//   * err_no == 0 with no `result` -- documented as optional and produced by
//     silence; the reference returns an empty string with an EMPTY reason,
//     so the user is told "recognition failed:" and nothing else
//   * `sn` -- the vendor's request id, needed for any support ticket
inline AsrOutcome ParseUpstreamResponse(const Json::Value &reply) {
    const std::string sn = reply.isMember("sn") ? reply["sn"].asString() : std::string();

    if (reply.isMember(kCurlErrorKey)) {
        const int curl_code = reply[kCurlErrorKey].asInt();
        const SpeechErrorCode code = (curl_code == kCurlTimedOut) ? UPSTREAM_TIMEOUT
                                                                 : UPSTREAM_ERROR;
        // Deliberate wording: after a timeout the upstream may well have done
        // the work (and billed for it) with only the reply lost. The caller has
        // to know the outcome is UNKNOWN, not "did not happen".
        return AsrOutcome::Fail(code, "upstream transport failure, curl code " +
                                          std::to_string(curl_code) +
                                          " (result unknown, may have been billed)");
    }

    const int err_no = UpstreamErrNo(reply);
    if (err_no != 0) {
        const std::string msg = reply.isMember("err_msg") ? reply["err_msg"].asString()
                                                          : std::string("unknown");
        AsrOutcome o = AsrOutcome::Fail(MapUpstreamErrNo(err_no),
                                        "upstream error " + std::to_string(err_no) + ": " + msg);
        o.upstream_request_id = sn;
        return o;
    }

    if (!reply.isMember("result") || !reply["result"].isArray() ||
        reply["result"].empty() || reply["result"][0].asString().empty()) {
        AsrOutcome o = AsrOutcome::Fail(NO_SPEECH_DETECTED,
                                        "no speech detected in the audio");
        o.upstream_request_id = sn;
        return o;
    }

    return AsrOutcome::Ok(reply["result"][0].asString(), sn);
}

// Vendor model id for a language. This mapping is the ONLY place a number like
// 1537 is allowed to exist: putting it in the contract would force every client
// to change the day the vendor does.
inline int DevPidOf(Language lang) {
    switch (lang) {
        case LANG_ENGLISH:    return 1737;
        case LANG_CANTONESE:  return 1637;
        case LANG_SICHUANESE: return 1837;
        default:              return 1537;  // mandarin
    }
}

inline const char *UpstreamFormatName(AudioFormat format) {
    return format == AUDIO_WAV ? "wav" : "pcm";
}

}  // namespace chat_im
