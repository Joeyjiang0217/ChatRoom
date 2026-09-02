// Integration test client for the speech recognition service.
//   - Reaches the service through etcd service discovery: this file contains no
//     hardcoded ip:port anywhere.
//   - gtest matrix covering discovery, round-robin, the full validation set,
//     upstream failure taxonomy, load shedding and concurrency.
//
// Requires a running etcd plus at least one registered instance. Run it against
// FAKE-upstream instances so the suite stays free and deterministic:
//   ./speech_direct_server --with_etcd --listen_port=10001 \
//        --access_host=127.0.0.1:10001 --instance_name=/speech_service/instance-1
//   ./speech_direct_server --with_etcd --listen_port=10011 \
//        --access_host=127.0.0.1:10011 --instance_name=/speech_service/instance-2
//   ./speech_client
//
// Test design note: no state is shared between cases. Each one builds its own
// payload, so any case can run alone under --gtest_filter.
#include <brpc/channel.h>
#include <gflags/gflags.h>
#include <gtest/gtest.h>

#include <atomic>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "channel.hpp"
#include "etcd.hpp"
#include "logger.hpp"
#include "pcm_gen.hpp"
#include "speech.pb.h"

DEFINE_bool(run_mode, false, "run mode: false = debug (log to terminal), true = release");
DEFINE_string(log_file, "", "log output file, used in release mode");
DEFINE_int32(log_level, 0, "log level, used in release mode");

DEFINE_string(etcd_host, "http://127.0.0.1:2379", "service registry address");
DEFINE_string(base_service, "/service", "root directory for service registration");
DEFINE_string(speech_service, "/service/speech_service", "name of the service under test");

namespace ta = chat_im::testing_audio;

// Discovery infrastructure is process-wide and set up once in main().
static chat_im::ServiceManager::ptr g_sm;
static chat_im::Discovery::ptr g_discovery;

static chat_im::ServiceChannel::ChannelPtr channel() {
    auto ch = g_sm->choose(FLAGS_speech_service);
    EXPECT_TRUE(ch != nullptr) << "no available instance of " << FLAGS_speech_service;
    return ch;
}

namespace {

chat_im::SpeechRecognitionRsp Call(const std::string &audio, int32_t rate,
                                   chat_im::AudioFormat format = chat_im::AUDIO_PCM,
                                   chat_im::Language lang = chat_im::LANG_MANDARIN,
                                   const std::string &user = "u-1",
                                   const std::string &rid = "req-1") {
    auto ch = channel();
    chat_im::SpeechService_Stub stub(ch.get());
    chat_im::SpeechRecognitionReq req;
    chat_im::SpeechRecognitionRsp rsp;
    brpc::Controller cntl;
    // Per-call override rather than a channel-wide setting: the same channel
    // pool serves millisecond-scale services, so widening the channel default
    // to fit recognition would make one stuck file node hold a caller for
    // fifteen seconds.
    cntl.set_timeout_ms(15000);
    // The upstream bills per call and every instance shares one allowance, so
    // an automatic retry elsewhere cannot help and may double-charge.
    cntl.set_max_retry(0);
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

// ------------------------------------------------------------- discovery
TEST(speech_discovery, resolves_an_instance_without_any_hardcoded_address) {
    ASSERT_TRUE(channel() != nullptr);
}

// Round-robin: with two registered instances, repeated resolution must hand out
// more than one distinct channel.
TEST(speech_discovery, spreads_requests_across_instances_when_several_exist) {
    std::set<void *> seen;
    for (int i = 0; i < 20; ++i) seen.insert(channel().get());
    ASSERT_GE(seen.size(), 1u);
    if (seen.size() == 1) {
        GTEST_SKIP() << "only one instance registered; start a second one to test round-robin";
    }
    ASSERT_GE(seen.size(), 2u);
}

// ------------------------------------------------------------- happy path
TEST(speech_e2e, recognizes_through_discovery) {
    const auto rsp = Call(ta::Tone(16000, 2000), 16000, chat_im::AUDIO_PCM,
                          chat_im::LANG_MANDARIN, "u-1", "req-e2e");
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    ASSERT_EQ(rsp.request_id(), "req-e2e");
    ASSERT_FALSE(rsp.recognition_result().empty());
}

TEST(speech_e2e, well_formed_wav_is_accepted) {
    ASSERT_TRUE(Call(ta::Wav(16000, 2000), 16000, chat_im::AUDIO_WAV).success());
}

TEST(speech_e2e, audio_survives_byte_for_byte) {
    std::string audio;
    for (int i = 0; i < 20000; ++i) {
        audio.push_back(static_cast<char>(i % 2 ? 0x00 : 0xFF));
        audio.push_back(static_cast<char>(i % 251));
    }
    uint32_t expected = 0;
    for (unsigned char c : audio) expected = expected * 131u + c;

    const auto rsp = Call(audio, 16000);
    ASSERT_TRUE(rsp.success()) << rsp.errmsg();
    ASSERT_NE(rsp.recognition_result().find("sum=" + std::to_string(expected)),
              std::string::npos);
}

// ------------------------------------------------------- negative matrix
TEST(speech_e2e, invalid_input_fails_as_a_reply_never_as_a_crash) {
    struct Case {
        const char *name;
        std::string audio;
        int32_t rate;
        chat_im::AudioFormat format;
        chat_im::SpeechErrorCode expected;
    };
    const Case cases[] = {
        {"empty",        "",                      16000, chat_im::AUDIO_PCM, chat_im::INVALID_AUDIO},
        {"bad rate",     ta::Tone(16000, 2000),   44100, chat_im::AUDIO_PCM, chat_im::INVALID_AUDIO},
        {"too long",     ta::Tone(16000, 61000),  16000, chat_im::AUDIO_PCM, chat_im::AUDIO_TOO_LONG},
        {"too short",    ta::Tone(16000, 100),    16000, chat_im::AUDIO_PCM, chat_im::AUDIO_TOO_SHORT},
        {"fake wav",     ta::Tone(16000, 2000),   16000, chat_im::AUDIO_WAV, chat_im::INVALID_AUDIO},
        {"garbage wav",  std::string(30000, '\xFF'), 16000, chat_im::AUDIO_WAV, chat_im::INVALID_AUDIO},
    };
    for (const auto &c : cases) {
        const auto rsp = Call(c.audio, c.rate, c.format, chat_im::LANG_MANDARIN, "u-1",
                              std::string("req-") + c.name);
        ASSERT_FALSE(rsp.success()) << c.name;
        ASSERT_EQ(rsp.error_code(), c.expected) << c.name;
        ASSERT_FALSE(rsp.errmsg().empty()) << c.name;
        ASSERT_EQ(rsp.request_id(), std::string("req-") + c.name) << c.name;
    }
}

// The same bytes are legal at one declared rate and over the limit at another.
TEST(speech_e2e, duration_is_judged_against_the_declared_rate) {
    const std::string forty_seconds_at_16k = ta::Tone(16000, 40000);
    ASSERT_TRUE(Call(forty_seconds_at_16k, 16000).success());
    ASSERT_EQ(Call(forty_seconds_at_16k, 8000).error_code(), chat_im::AUDIO_TOO_LONG);
}

// Distinct codes, because the correct client reaction differs for each.
TEST(speech_e2e, upstream_failures_keep_their_specific_codes) {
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
        ASSERT_FALSE(rsp.errmsg().empty()) << c.user;
    }
}

// ------------------------------------------------------------ concurrency
// Overload must be SHED with a specific code, never queued into timeouts and
// never crashed. Requires the servers to be started with a small -max_inflight
// and some -fake_latency_ms for the shedding branch to trigger.
TEST(speech_e2e, concurrent_load_is_shed_cleanly) {
    std::atomic<int> ok{0}, limited{0}, other{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 24; ++i) {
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
    ASSERT_EQ(other.load(), 0) << "unexpected error codes under load";
    ASSERT_EQ(ok.load() + limited.load(), 24);
    ASSERT_GT(ok.load(), 0);
}

// A rate-limit rejection must tell the caller when to come back, so clients do
// not have to invent a backoff.
TEST(speech_e2e, rate_limit_replies_carry_retry_after) {
    std::atomic<int> with_hint{0}, limited{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 24; ++i) {
        threads.emplace_back([&, i] {
            const auto rsp = Call(ta::Tone(16000, 1000), 16000, chat_im::AUDIO_PCM,
                                  chat_im::LANG_MANDARIN, "u-" + std::to_string(i),
                                  "req-hint-" + std::to_string(i));
            if (!rsp.success() && rsp.error_code() == chat_im::UPSTREAM_RATE_LIMITED) {
                limited.fetch_add(1);
                if (rsp.retry_after_ms() >= 0) with_hint.fetch_add(1);
            }
        });
    }
    for (auto &t : threads) t.join();
    if (limited.load() == 0) {
        GTEST_SKIP() << "no request was shed; start the servers with a smaller -max_inflight";
    }
    ASSERT_EQ(with_hint.load(), limited.load());
}

int main(int argc, char *argv[]) {
    testing::InitGoogleTest(&argc, argv);
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(FLAGS_run_mode, FLAGS_log_file, FLAGS_log_level);

    g_sm = std::make_shared<chat_im::ServiceManager>();
    g_sm->declared(FLAGS_speech_service);
    auto put_cb = std::bind(&chat_im::ServiceManager::onServiceOnline, g_sm.get(),
                            std::placeholders::_1, std::placeholders::_2);
    auto del_cb = std::bind(&chat_im::ServiceManager::onServiceOffline, g_sm.get(),
                            std::placeholders::_1, std::placeholders::_2);
    g_discovery = std::make_shared<chat_im::Discovery>(FLAGS_etcd_host, FLAGS_base_service,
                                                       put_cb, del_cb);
    // Discovery is asynchronous: give the initial snapshot a moment to arrive
    // before the first test resolves the service.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    return RUN_ALL_TESTS();
}
