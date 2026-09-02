// Direct-connect test client: talks to a hardcoded ip:port, so service
// discovery is deliberately out of the picture.
//   ./speech_direct_server &
//   ./speech_direct_client
#include <brpc/channel.h>
#include <gflags/gflags.h>
#include <gtest/gtest.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "logger.hpp"
#include "pcm_gen.hpp"
#include "speech.pb.h"

DEFINE_string(server, "127.0.0.1:10001", "address of the speech server");

namespace ta = chat_im::testing_audio;

namespace {

brpc::Channel *Channel() {
    static brpc::Channel *channel = [] {
        auto *c = new brpc::Channel();
        brpc::ChannelOptions options;
        options.connect_timeout_ms = 1000;
        // Recognition is seconds-scale work, so the per-call deadline has to be
        // far more generous than for, say, a file read. This is exactly why the
        // production caller overrides the timeout per call instead of widening
        // it on a channel shared with fast services.
        options.timeout_ms = 15000;
        // Never let the framework retry: the upstream bills per call, and every
        // node shares one allowance, so a retry elsewhere cannot help.
        options.max_retry = 0;
        options.protocol = "baidu_std";
        if (c->Init(FLAGS_server.c_str(), &options) != 0) {
            LOG_FATAL("failed to initialize a channel to {}", FLAGS_server);
            abort();
        }
        return c;
    }();
    return channel;
}

// Sends one request. Each test builds its own payload -- no state is shared
// between tests, so any single test can be run alone with --gtest_filter.
chat_im::SpeechRecognitionRsp Call(const std::string &audio, int32_t rate,
                                   chat_im::AudioFormat format = chat_im::AUDIO_PCM,
                                   chat_im::Language lang = chat_im::LANG_MANDARIN,
                                   const std::string &user = "u-1",
                                   const std::string &rid = "req-1") {
    chat_im::SpeechService_Stub stub(Channel());
    chat_im::SpeechRecognitionReq req;
    chat_im::SpeechRecognitionRsp rsp;
    brpc::Controller cntl;
    req.set_request_id(rid);
    req.set_user_id(user);
    req.set_session_id("s-1");
    req.set_speech_content(audio);
    req.set_sample_rate(rate);
    req.set_format(format);
    req.set_language(lang);
    stub.SpeechRecognition(&cntl, &req, &rsp, nullptr);
    EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
    return rsp;
}

}  // namespace

// ---------------------------------------------------------------- happy path
TEST(speech_direct, recognizes_and_echoes_the_request_id) {
    const auto rsp = Call(ta::Tone(16000, 2000), 16000, chat_im::AUDIO_PCM,
                          chat_im::LANG_MANDARIN, "u-1", "req-happy");
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    ASSERT_EQ(rsp.error_code(), chat_im::SPEECH_OK);
    ASSERT_EQ(rsp.request_id(), "req-happy");
    ASSERT_FALSE(rsp.recognition_result().empty());
    // The vendor's own id must be propagated: it is what a support ticket needs.
    ASSERT_EQ(rsp.upstream_request_id(), "fake-sn");
}

// Every declared field has to survive proto -> service -> upstream client.
// Without this, a hardcoded format/rate deeper down would go unnoticed -- which
// is precisely the defect in the reference implementation.
TEST(speech_direct, declared_format_rate_and_language_reach_the_upstream) {
    const auto rsp = Call(ta::Tone(8000, 2000), 8000, chat_im::AUDIO_PCM,
                          chat_im::LANG_ENGLISH, "u-42");
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    const std::string &echo = rsp.recognition_result();
    ASSERT_NE(echo.find("rate=8000"), std::string::npos) << echo;
    ASSERT_NE(echo.find("lang=" + std::to_string(chat_im::LANG_ENGLISH)), std::string::npos)
        << echo;
    // user_id must reach the upstream as its per-user identifier. The reference
    // implementation ships the API key here instead and drops user_id entirely.
    ASSERT_NE(echo.find("cuid=u-42"), std::string::npos) << echo;
}

// An omitted sample_rate (proto3 scalars have no presence, so it arrives as 0)
// must be interpreted as the documented default rather than rejected.
TEST(speech_direct, omitted_sample_rate_defaults_instead_of_failing) {
    chat_im::SpeechService_Stub stub(Channel());
    chat_im::SpeechRecognitionReq req;
    chat_im::SpeechRecognitionRsp rsp;
    brpc::Controller cntl;
    req.set_request_id("req-norate");
    req.set_user_id("u-1");
    req.set_speech_content(ta::Tone(16000, 2000));  // sample_rate left unset
    stub.SpeechRecognition(&cntl, &req, &rsp, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    ASSERT_NE(rsp.recognition_result().find("rate=16000"), std::string::npos);
}

// ------------------------------------------------------------- binary fidelity
TEST(speech_direct, audio_survives_byte_for_byte) {
    // Deliberately contains '\0' and 0xFF: a text-only payload would pass even
    // if the field were mishandled as a UTF-8 string somewhere.
    std::string audio;
    audio.reserve(40000);
    for (int i = 0; i < 20000; ++i) {
        audio.push_back(static_cast<char>(i % 2 ? 0x00 : 0xFF));
        audio.push_back(static_cast<char>(i % 251));
    }
    uint32_t expected = 0;
    for (unsigned char c : audio) expected = expected * 131u + c;

    const auto rsp = Call(audio, 16000);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    ASSERT_NE(rsp.recognition_result().find("bytes=" + std::to_string(audio.size())),
              std::string::npos);
    ASSERT_NE(rsp.recognition_result().find("sum=" + std::to_string(expected)),
              std::string::npos)
        << "audio was altered in transit: " << rsp.recognition_result();
}

// -------------------------------------------------------- local validation
// All of these must come back as a REPLY carrying a specific error code -- not
// as an RPC failure and certainly not as a crash.
TEST(speech_direct, empty_audio_is_rejected_locally) {
    const auto rsp = Call("", 16000);
    ASSERT_FALSE(rsp.success());
    ASSERT_EQ(rsp.error_code(), chat_im::INVALID_AUDIO);
    ASSERT_FALSE(rsp.errmsg().empty());
    ASSERT_EQ(rsp.request_id(), "req-1");  // correlation survives failures too
}

TEST(speech_direct, illegal_sample_rate_is_rejected_locally) {
    const auto rsp = Call(ta::Tone(16000, 2000), 44100);
    ASSERT_FALSE(rsp.success());
    ASSERT_EQ(rsp.error_code(), chat_im::INVALID_AUDIO);
}

TEST(speech_direct, too_long_is_rejected_before_reaching_the_upstream) {
    const auto rsp = Call(ta::Tone(16000, 61000), 16000);
    ASSERT_FALSE(rsp.success());
    ASSERT_EQ(rsp.error_code(), chat_im::AUDIO_TOO_LONG);
}

// The same payload is legal at 16kHz and over the limit at 8kHz. This is the
// case that a hardcoded sample rate silently gets wrong.
TEST(speech_direct, duration_is_judged_against_the_declared_rate) {
    const std::string forty_seconds_at_16k = ta::Tone(16000, 40000);
    ASSERT_TRUE(Call(forty_seconds_at_16k, 16000).success());

    const auto as_8k = Call(forty_seconds_at_16k, 8000);  // same bytes = 80s at 8kHz
    ASSERT_FALSE(as_8k.success());
    ASSERT_EQ(as_8k.error_code(), chat_im::AUDIO_TOO_LONG);
}

TEST(speech_direct, too_short_is_rejected) {
    const auto rsp = Call(ta::Tone(16000, 100), 16000);
    ASSERT_FALSE(rsp.success());
    ASSERT_EQ(rsp.error_code(), chat_im::AUDIO_TOO_SHORT);
}

TEST(speech_direct, mislabeled_container_is_rejected) {
    const auto rsp = Call(ta::Tone(16000, 2000), 16000, chat_im::AUDIO_WAV);
    ASSERT_FALSE(rsp.success());
    ASSERT_EQ(rsp.error_code(), chat_im::INVALID_AUDIO);
}

TEST(speech_direct, well_formed_wav_is_accepted) {
    const auto rsp = Call(ta::Wav(16000, 2000), 16000, chat_im::AUDIO_WAV);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
}

// ------------------------------------------------------- upstream failures
// Distinct codes matter because the correct client reaction differs: silence
// means "say it again", quota exhaustion means "retrying is pointless today",
// a timeout means "we do not know whether it happened".
TEST(speech_direct, upstream_failures_keep_their_specific_codes) {
    struct Case { const char *user; chat_im::SpeechErrorCode code; };
    const Case cases[] = {
        {"force_silence", chat_im::NO_SPEECH_DETECTED},
        {"force_quota",   chat_im::QUOTA_EXHAUSTED},
        {"force_timeout", chat_im::UPSTREAM_TIMEOUT},
        {"force_auth",    chat_im::UPSTREAM_AUTH_FAILED},
    };
    for (const auto &c : cases) {
        const auto rsp = Call(ta::Tone(16000, 2000), 16000, chat_im::AUDIO_PCM,
                              chat_im::LANG_MANDARIN, c.user, "req-fail");
        ASSERT_FALSE(rsp.success()) << c.user;
        ASSERT_EQ(rsp.error_code(), c.code) << c.user;
        // Never an empty reason -- the defect this replaces returned a failure
        // whose message was the empty string.
        ASSERT_FALSE(rsp.errmsg().empty()) << c.user;
        ASSERT_EQ(rsp.request_id(), "req-fail") << c.user;
    }
}

// ------------------------------------------------------------- concurrency
// Load must be SHED, not queued and not crashed. Run the server with
// -max_inflight=2 -fake_latency_ms=200 to make this meaningful.
TEST(speech_direct, concurrent_load_is_shed_cleanly) {
    std::atomic<int> ok{0}, limited{0}, other{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 16; ++i) {
        threads.emplace_back([&, i] {
            const auto rsp = Call(ta::Tone(16000, 1000), 16000, chat_im::AUDIO_PCM,
                                  chat_im::LANG_MANDARIN, "u-" + std::to_string(i),
                                  "req-conc-" + std::to_string(i));
            if (rsp.success()) ok.fetch_add(1);
            else if (rsp.error_code() == chat_im::UPSTREAM_RATE_LIMITED) limited.fetch_add(1);
            else other.fetch_add(1);
        });
    }
    for (auto &t : threads) t.join();
    ASSERT_EQ(ok.load() + limited.load(), 16) << "unexpected failures: " << other.load();
    ASSERT_EQ(other.load(), 0);
}

int main(int argc, char *argv[]) {
    testing::InitGoogleTest(&argc, argv);
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(false, "", 0);
    return RUN_ALL_TESTS();
}
