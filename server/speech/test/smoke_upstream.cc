// Manual smoke test: the ONE binary that really talks to the paid upstream.
//
// It is deliberately not part of any automated run. Every execution consumes a
// unit of a finite daily quota, so the full behavioural matrix is covered by
// the fake instead (speech_unit_test, speech_direct_client, speech_client).
// What only a real call can prove is narrow but essential: that the credentials
// work, that the request body is shaped the way the vendor expects, and that a
// genuine reply parses into the right outcome.
//
//   ./speech_smoke --secret_file=/path/to/secret.txt --audio_file=/path/to/16k.pcm
#include <curl/curl.h>
#include <gflags/gflags.h>

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "baidu_asr_client.hpp"
#include "logger.hpp"

DEFINE_string(secret_file, "./secret.txt", "three lines: app_id, api_key, secret_key");
DEFINE_string(audio_file, "./16k.pcm", "raw 16-bit mono PCM to recognize");
DEFINE_int32(sample_rate, 16000, "sample rate of the audio file");
DEFINE_int32(language, 0, "0=mandarin 1=english 2=cantonese 3=sichuanese");
DEFINE_int32(socket_timeout_ms, 8000, "upstream socket timeout");

namespace {

bool ReadAll(const std::string &path, std::string *out) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    *out = ss.str();
    return true;
}

bool LoadSecret(const std::string &path, std::string *app_id, std::string *api_key,
                std::string *secret_key) {
    std::ifstream in(path);
    if (!in.is_open()) return false;
    if (!std::getline(in, *app_id) || !std::getline(in, *api_key) ||
        !std::getline(in, *secret_key)) {
        return false;
    }
    auto rstrip = [](std::string *s) {
        while (!s->empty() && (s->back() == '\r' || s->back() == '\n' || s->back() == ' ')) {
            s->pop_back();
        }
    };
    rstrip(app_id);
    rstrip(api_key);
    rstrip(secret_key);
    return true;
}

}  // namespace

int main(int argc, char *argv[]) {
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(false, "", 0);
    curl_global_init(CURL_GLOBAL_ALL);

    std::string app_id, api_key, secret_key;
    if (!LoadSecret(FLAGS_secret_file, &app_id, &api_key, &secret_key)) {
        std::cerr << "cannot read credentials from " << FLAGS_secret_file << std::endl;
        return 1;
    }
    std::string audio;
    if (!ReadAll(FLAGS_audio_file, &audio)) {
        std::cerr << "cannot read audio from " << FLAGS_audio_file << std::endl;
        return 1;
    }
    std::cout << "audio: " << audio.size() << " bytes @ " << FLAGS_sample_rate << "Hz" << std::endl;

    chat_im::BaiduAsrClient client(app_id, api_key, secret_key, FLAGS_socket_timeout_ms, 3000);

    // Step 1: credentials only. This costs no recognition quota -- it hits the
    // OAuth endpoint, not the recognition endpoint -- yet it proves the keys
    // are usable before anything billable happens.
    if (!client.WarmUp()) {
        std::cerr << "WARM-UP FAILED: credentials rejected" << std::endl;
        curl_global_cleanup();
        return 1;
    }
    std::cout << "warm-up OK (credentials accepted)" << std::endl;

    // Step 2: the one billable call.
    chat_im::AsrRequest req;
    req.audio = audio;
    req.format = chat_im::AUDIO_PCM;
    req.sample_rate = FLAGS_sample_rate;
    req.language = static_cast<chat_im::Language>(FLAGS_language);
    req.user_id = "smoke-test-user";
    req.request_id = "smoke-1";

    const chat_im::AsrOutcome outcome = client.Recognize(req);
    std::cout << "----------------------------------------" << std::endl;
    std::cout << "code    : " << static_cast<int>(outcome.code) << std::endl;
    std::cout << "text    : " << outcome.text << std::endl;
    std::cout << "message : " << outcome.message << std::endl;
    std::cout << "sn      : " << outcome.upstream_request_id << std::endl;
    std::cout << "----------------------------------------" << std::endl;

    curl_global_cleanup();
    return outcome.code == chat_im::SPEECH_OK ? 0 : 2;
}
