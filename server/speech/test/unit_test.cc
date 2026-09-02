// Local unit tests for the speech service: no brpc, no etcd, no network and --
// crucially -- no calls to the metered upstream. Everything here is free to run
// and deterministic, which is the whole reason the upstream sits behind an
// interface.
//   ./speech_unit_test
#include <gtest/gtest.h>

#include <atomic>
#include <thread>
#include <vector>

#include "audio.hpp"
#include "fake_asr_client.hpp"
#include "logger.hpp"
#include "pcm_gen.hpp"
#include "throttled_asr_client.hpp"
#include "token_cache.hpp"
#include "upstream_error.hpp"

using namespace chat_im;
namespace ta = chat_im::testing_audio;

// ===========================================================================
//  Audio validation
// ===========================================================================
TEST(audio_rate, zero_means_default_because_zero_is_never_legal) {
    ASSERT_EQ(NormalizeSampleRate(0), 16000);   // old client that omits the field
    ASSERT_EQ(NormalizeSampleRate(8000), 8000);
    ASSERT_EQ(NormalizeSampleRate(16000), 16000);
    ASSERT_TRUE(IsSupportedSampleRate(8000));
    ASSERT_TRUE(IsSupportedSampleRate(16000));
    ASSERT_FALSE(IsSupportedSampleRate(44100));
    ASSERT_FALSE(IsSupportedSampleRate(0));
}

// The single most important reason sample_rate had to be part of the contract:
// the SAME byte count is a legal 60s at 16kHz and an over-limit 120s at 8kHz.
// Assuming a rate would silently let the 8kHz case through to the upstream.
TEST(audio_duration, identical_bytes_mean_different_durations) {
    const int64_t bytes = 16000 * 2 * 60;  // 60 seconds at 16kHz, 16-bit mono
    ASSERT_NEAR(DurationMs(bytes, 16000), 60000.0, 1.0);
    ASSERT_NEAR(DurationMs(bytes, 8000), 120000.0, 1.0);
}

TEST(audio_duration, wav_header_is_excluded) {
    const std::string wav = ta::Wav(16000, 1000);
    ASSERT_EQ(SampleBytes(AUDIO_WAV, wav.size()), static_cast<int64_t>(wav.size()) - 44);
    ASSERT_EQ(SampleBytes(AUDIO_PCM, wav.size()), static_cast<int64_t>(wav.size()));
}

TEST(audio_validate, accepts_normal_input) {
    AudioLimits limits;
    std::string err;
    ASSERT_EQ(ValidateAudio(ta::Tone(16000, 2000), AUDIO_PCM, 16000, limits, &err), SPEECH_OK)
        << err;
    ASSERT_EQ(ValidateAudio(ta::Wav(16000, 2000), AUDIO_WAV, 16000, limits, &err), SPEECH_OK)
        << err;
    ASSERT_EQ(ValidateAudio(ta::Tone(8000, 2000), AUDIO_PCM, 8000, limits, &err), SPEECH_OK)
        << err;
}

TEST(audio_validate, rejects_bad_input_with_a_specific_reason) {
    AudioLimits limits;
    std::string err;

    ASSERT_EQ(ValidateAudio("", AUDIO_PCM, 16000, limits, &err), INVALID_AUDIO);
    ASSERT_FALSE(err.empty());

    // Illegal sample rate is caught locally instead of costing a round trip
    // and one unit of quota to have the upstream say the same thing.
    ASSERT_EQ(ValidateAudio(ta::Tone(16000, 2000), AUDIO_PCM, 44100, limits, &err),
              INVALID_AUDIO);

    // Declared WAV but no RIFF/WAVE header.
    ASSERT_EQ(ValidateAudio(ta::Tone(16000, 2000), AUDIO_WAV, 16000, limits, &err),
              INVALID_AUDIO);

    ASSERT_EQ(ValidateAudio(ta::Tone(16000, 61000), AUDIO_PCM, 16000, limits, &err),
              AUDIO_TOO_LONG);
    ASSERT_EQ(ValidateAudio(ta::Tone(16000, 100), AUDIO_PCM, 16000, limits, &err),
              AUDIO_TOO_SHORT);
}

// Byte cap and duration cap are different guards: at 8kHz an oversized payload
// is over the byte limit long before it is over the duration limit.
TEST(audio_validate, byte_cap_is_independent_of_duration_cap) {
    AudioLimits limits;
    limits.max_bytes = 64 * 1024;
    std::string err;
    ASSERT_EQ(ValidateAudio(ta::Tone(16000, 10000), AUDIO_PCM, 16000, limits, &err),
              AUDIO_TOO_LARGE);
}

// Every rejection must be an ERROR CODE, never a crash: a malformed payload is
// a normal event on a public-facing service.
TEST(audio_validate, hostile_payloads_are_rejected_not_fatal) {
    AudioLimits limits;
    std::string err;
    const std::string binary_garbage("\x00\xFF\x00\xFF", 4);
    ASSERT_NE(ValidateAudio(binary_garbage, AUDIO_WAV, 16000, limits, &err), SPEECH_OK);
    ASSERT_NE(ValidateAudio(binary_garbage, AUDIO_PCM, 16000, limits, &err), SPEECH_OK);
    ASSERT_NE(ValidateAudio(std::string(1024, '\0'), AUDIO_PCM, 0, limits, &err), SPEECH_OK);
}

// ===========================================================================
//  Upstream error mapping
// ===========================================================================

// The pair that justifies having an error enum at all: both mean "over limit",
// but retrying one works and retrying the other only wastes time and quota.
TEST(upstream_map, concurrency_limit_and_quota_exhaustion_are_opposites) {
    ASSERT_EQ(MapUpstreamErrNo(3304), UPSTREAM_RATE_LIMITED);  // retry later: fine
    ASSERT_EQ(MapUpstreamErrNo(3305), QUOTA_EXHAUSTED);        // retry: harmful
    ASSERT_NE(MapUpstreamErrNo(3304), MapUpstreamErrNo(3305));
}

TEST(upstream_map, caller_faults_are_not_retryable) {
    for (int code : {2000, 3300, 3301, 3309, 3311, 3312, 3316}) {
        ASSERT_EQ(MapUpstreamErrNo(code), INVALID_AUDIO) << code;
    }
    ASSERT_EQ(MapUpstreamErrNo(3308), AUDIO_TOO_LONG);
    ASSERT_EQ(MapUpstreamErrNo(3310), AUDIO_TOO_LARGE);
    ASSERT_EQ(MapUpstreamErrNo(3314), AUDIO_TOO_SHORT);
}

TEST(upstream_map, transient_and_unknown_codes_are_retryable) {
    for (int code : {3303, 3307, 3313, 3315}) {
        ASSERT_EQ(MapUpstreamErrNo(code), UPSTREAM_ERROR) << code;
    }
    // Unknown codes are assumed transient rather than fatal: a new upstream
    // error code should degrade into a retry, not into a permanent failure.
    ASSERT_EQ(MapUpstreamErrNo(9999), UPSTREAM_ERROR);
}

TEST(upstream_map, auth_failure_has_its_own_code) {
    ASSERT_EQ(MapUpstreamErrNo(kUpstreamAuthErrNo), UPSTREAM_AUTH_FAILED);
}

// ===========================================================================
//  Upstream response parsing
// ===========================================================================
namespace {
Json::Value Reply(const std::string &raw) {
    Json::Value v;
    Json::CharReaderBuilder b;
    std::unique_ptr<Json::CharReader> r(b.newCharReader());
    std::string err;
    r->parse(raw.data(), raw.data() + raw.size(), &v, &err);
    return v;
}
}  // namespace

TEST(upstream_parse, success_carries_text_and_vendor_request_id) {
    const AsrOutcome o = ParseUpstreamResponse(
        Reply(R"({"err_no":0,"err_msg":"success.","sn":"SN-1","result":["hello there"]})"));
    ASSERT_EQ(o.code, SPEECH_OK);
    ASSERT_EQ(o.text, "hello there");
    // The vendor's id must survive: support tickets need it, and it is the only
    // way to tie a user complaint (which quotes our request_id) to their side.
    ASSERT_EQ(o.upstream_request_id, "SN-1");
}

// The path the reference implementation gets wrong: the upstream reports
// SUCCESS but returns no text, so the user is told "recognition failed:" with
// an empty reason. Silence is a completely normal input.
TEST(upstream_parse, silence_yields_a_specific_code_and_a_real_message) {
    for (const char *raw : {R"({"err_no":0,"err_msg":"success.","sn":"SN-2"})",
                            R"({"err_no":0,"sn":"SN-2","result":[]})",
                            R"({"err_no":0,"sn":"SN-2","result":[""]})"}) {
        const AsrOutcome o = ParseUpstreamResponse(Reply(raw));
        ASSERT_EQ(o.code, NO_SPEECH_DETECTED) << raw;
        ASSERT_FALSE(o.message.empty()) << raw;   // never an empty reason
        ASSERT_EQ(o.upstream_request_id, "SN-2");
    }
}

TEST(upstream_parse, vendor_errors_are_mapped) {
    const AsrOutcome o =
        ParseUpstreamResponse(Reply(R"({"err_no":3305,"err_msg":"pv too much","sn":"SN-3"})"));
    ASSERT_EQ(o.code, QUOTA_EXHAUSTED);
    ASSERT_NE(o.message.find("3305"), std::string::npos);  // raw code stays visible in logs
}

// A transport failure is reported out of band (no err_no at all); reading only
// err_no would score this as a success.
TEST(upstream_parse, transport_failure_is_not_mistaken_for_success) {
    const AsrOutcome timeout = ParseUpstreamResponse(Reply(R"({"curl_error_code":28})"));
    ASSERT_EQ(timeout.code, UPSTREAM_TIMEOUT);
    // The message must say the outcome is UNKNOWN: after a timeout the upstream
    // may have done the work and billed for it, with only the reply lost.
    ASSERT_NE(timeout.message.find("unknown"), std::string::npos);

    ASSERT_EQ(ParseUpstreamResponse(Reply(R"({"curl_error_code":7})")).code, UPSTREAM_ERROR);
}

TEST(upstream_devpid, language_maps_to_vendor_model_id) {
    ASSERT_EQ(DevPidOf(LANG_MANDARIN), 1537);
    ASSERT_EQ(DevPidOf(LANG_ENGLISH), 1737);
    ASSERT_EQ(DevPidOf(LANG_CANTONESE), 1637);
    ASSERT_EQ(DevPidOf(LANG_SICHUANESE), 1837);
    ASSERT_STREQ(UpstreamFormatName(AUDIO_PCM), "pcm");
    ASSERT_STREQ(UpstreamFormatName(AUDIO_WAV), "wav");
}

// ===========================================================================
//  Credential cache
// ===========================================================================
TEST(token_cache, fetches_lazily_and_caches) {
    std::atomic<int> calls{0};
    TokenCache cache([&calls] { return "token-" + std::to_string(++calls); });
    ASSERT_EQ(cache.Get(), "token-1");
    ASSERT_EQ(cache.Get(), "token-1");  // cached, not refetched
    ASSERT_EQ(calls.load(), 1);
}

TEST(token_cache, refresh_replaces_a_stale_token) {
    std::atomic<int> calls{0};
    TokenCache cache([&calls] { return "token-" + std::to_string(++calls); });
    const std::string first = cache.Get();
    ASSERT_TRUE(cache.Refresh(first));
    ASSERT_NE(cache.Get(), first);
    ASSERT_EQ(calls.load(), 2);
}

// Single-flight. When the upstream expires a credential, EVERY in-flight worker
// is rejected at the same instant. Without this, each one would fetch its own
// replacement -- a stampede of identical requests plus a data race on the
// shared token. Exactly one fetch must happen.
TEST(token_cache, concurrent_refresh_fetches_exactly_once) {
    std::atomic<int> fetches{0};
    TokenCache cache([&fetches] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));  // widen the race window
        return "token-" + std::to_string(++fetches);
    });
    const std::string stale = cache.Get();
    ASSERT_EQ(fetches.load(), 1);

    std::vector<std::thread> threads;
    for (int i = 0; i < 16; ++i) {
        threads.emplace_back([&cache, &stale] { cache.Refresh(stale); });
    }
    for (auto &t : threads) t.join();

    ASSERT_EQ(fetches.load(), 2) << "every thread refreshed instead of just the first";
    ASSERT_EQ(cache.fetches(), 1);
}

// ===========================================================================
//  Credential retry policy
// ===========================================================================
TEST(credential_retry, retries_exactly_once_after_an_auth_failure) {
    int calls = 0, refreshes = 0;
    auto reply = CallWithCredentialRetry(
        [] { return std::string("tok"); },
        [&calls](const std::string &) {
            ++calls;
            return calls == 1 ? 3302 : 0;  // rejected once, then accepted
        },
        [](int r) { return r == 3302; },
        [&refreshes](const std::string &) { ++refreshes; return true; });
    ASSERT_EQ(reply, 0);
    ASSERT_EQ(calls, 2);
    ASSERT_EQ(refreshes, 1);
}

// A second rejection means the configured keys are wrong, not that the token
// expired. Looping would hammer the credential endpoint forever.
TEST(credential_retry, gives_up_after_one_retry) {
    int calls = 0;
    auto reply = CallWithCredentialRetry(
        [] { return std::string("tok"); },
        [&calls](const std::string &) { ++calls; return 3302; },
        [](int r) { return r == 3302; },
        [](const std::string &) { return true; });
    ASSERT_EQ(reply, 3302);
    ASSERT_EQ(calls, 2) << "must be exactly one retry, no loop";
}

TEST(credential_retry, does_not_retry_other_failures) {
    // 3305 (quota exhausted) must never be retried: the upstream already did
    // the accounting and a second call cannot succeed.
    int calls = 0;
    CallWithCredentialRetry([] { return std::string("tok"); },
                            [&calls](const std::string &) { ++calls; return 3305; },
                            [](int r) { return r == 3302; },
                            [](const std::string &) { return true; });
    ASSERT_EQ(calls, 1);
}

TEST(credential_retry, does_not_retry_when_refresh_fails) {
    int calls = 0;
    CallWithCredentialRetry([] { return std::string("tok"); },
                            [&calls](const std::string &) { ++calls; return 3302; },
                            [](int r) { return r == 3302; },
                            [](const std::string &) { return false; });
    ASSERT_EQ(calls, 1);
}

// ===========================================================================
//  Throttle
// ===========================================================================
TEST(throttle, passes_requests_through_when_under_the_limits) {
    auto fake = std::make_shared<FakeAsrClient>();
    ThrottledAsrClient gate(fake, 4, 100.0);
    AsrRequest req;
    req.request_id = "r1";
    for (int i = 0; i < 10; ++i) {
        ASSERT_EQ(gate.Recognize(req).code, SPEECH_OK);
    }
    ASSERT_EQ(fake->calls(), 10);
}

TEST(throttle, rate_limit_rejects_and_reports_when_to_retry) {
    auto fake = std::make_shared<FakeAsrClient>();
    ThrottledAsrClient gate(fake, 100, 2.0);  // 2 tokens, refills at 2/s
    AsrRequest req;
    req.request_id = "r1";
    ASSERT_EQ(gate.Recognize(req).code, SPEECH_OK);
    ASSERT_EQ(gate.Recognize(req).code, SPEECH_OK);

    const AsrOutcome rejected = gate.Recognize(req);
    ASSERT_EQ(rejected.code, UPSTREAM_RATE_LIMITED);
    // The bucket knows exactly when the next token lands, so the caller never
    // has to guess a backoff.
    ASSERT_GT(rejected.retry_after_ms, 0);
    ASSERT_LE(rejected.retry_after_ms, 1000);
    ASSERT_EQ(fake->calls(), 2) << "a rejected request must not reach the upstream";
}

// The concurrency gate is a separate dimension from the rate gate: with a
// generous rate but a single slot, the second concurrent caller is still shed.
TEST(throttle, concurrency_limit_sheds_extra_callers) {
    auto fake = std::make_shared<FakeAsrClient>();
    fake->SetLatency(std::chrono::milliseconds(300));
    ThrottledAsrClient gate(fake, 1, 1000.0);

    std::atomic<int> ok{0}, limited{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 6; ++i) {
        threads.emplace_back([&] {
            AsrRequest req;
            req.request_id = "concurrent";
            (gate.Recognize(req).code == SPEECH_OK ? ok : limited).fetch_add(1);
        });
    }
    for (auto &t : threads) t.join();

    ASSERT_EQ(ok.load(), 1);
    ASSERT_EQ(limited.load(), 5);
    ASSERT_EQ(fake->calls(), 1);
}

// Guards the ORDERING of the two gates. The semaphore is released by its
// destructor; a consumed token is gone for good. Taking the token first would
// leak one on every request the semaphore then rejects, and under sustained
// load the effective rate would drift far below the configured one.
TEST(throttle, a_concurrency_rejection_must_not_consume_a_token) {
    auto fake = std::make_shared<FakeAsrClient>();
    fake->SetLatency(std::chrono::milliseconds(250));
    ThrottledAsrClient gate(fake, 1, 2.0);  // one slot, two tokens

    // Occupies the only slot for 250ms, consuming token #1.
    std::thread holder([&] {
        AsrRequest req;
        req.request_id = "holder";
        ASSERT_EQ(gate.Recognize(req).code, SPEECH_OK);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // Shed by the concurrency gate. Must not touch the bucket.
    AsrRequest rejected_req;
    rejected_req.request_id = "rejected";
    ASSERT_EQ(gate.Recognize(rejected_req).code, UPSTREAM_RATE_LIMITED);

    holder.join();

    // Token #2 must still be there. If the rejected request had eaten it, this
    // would come back UPSTREAM_RATE_LIMITED instead.
    AsrRequest after;
    after.request_id = "after";
    ASSERT_EQ(gate.Recognize(after).code, SPEECH_OK) << "the rejected request leaked a token";
    ASSERT_EQ(fake->calls(), 2);
}

TEST(throttle, warmup_is_delegated_to_the_wrapped_client) {
    auto fake = std::make_shared<FakeAsrClient>();
    ThrottledAsrClient gate(fake, 1, 1.0);
    ASSERT_TRUE(gate.WarmUp());
    ASSERT_EQ(fake->warmups(), 1);

    fake->SetWarmUpResult(false);
    ASSERT_FALSE(gate.WarmUp());
}

int main(int argc, char *argv[]) {
    testing::InitGoogleTest(&argc, argv);
    chat_im::init_logger(false, "", 0);
    return RUN_ALL_TESTS();
}
