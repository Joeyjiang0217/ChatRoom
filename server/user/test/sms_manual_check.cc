// Manual acceptance for the real SMS provider.
//
// Deliberately NOT a gtest case. It needs a person holding a phone, it spends
// real money, and the provider rate limits repeats against one number -- none
// of which belongs in a suite that is supposed to run unattended and often.
// The automated suite uses FakeSmsVerifier; this program is what backs the
// claim that the real one works.
//
// Two steps, because the code arrives out of band and whoever runs this may
// not be the person holding the phone:
//
//   ./sms_manual_check --flagfile=../user/user.conf                  # send
//   ./sms_manual_check --flagfile=../user/user.conf --code=123456    # check
#include <curl/curl.h>
#include <gflags/gflags.h>

#include <iostream>
#include <string>

#include "logger.hpp"
#include "sms.hpp"

DEFINE_bool(run_mode, false, "run mode: false = debug (log to terminal)");
DEFINE_string(log_file, "", "log output file, used in release mode");
DEFINE_int32(log_level, 0, "log level, used in release mode");

DEFINE_string(sms_access_key_id, "", "provider access key id");
DEFINE_string(sms_access_key_secret, "", "provider access key secret");
DEFINE_string(sms_sign_name, "", "approved SMS signature");
DEFINE_string(sms_template_code, "", "approved SMS template code");
DEFINE_string(sms_endpoint, "dypnsapi.aliyuncs.com", "provider endpoint host");
DEFINE_int32(sms_timeout_ms, 5000, "per-call timeout");
DEFINE_string(sms_manual_test_phone, "",
              "phone number to send the acceptance code to; set in the flagfile, "
              "never on the command line -- argv is world readable through ps");
DEFINE_string(code, "",
              "the code that arrived by SMS. Empty means \"send one\" rather than "
              "\"check one\". Safe on the command line: it is single use, expires "
              "in minutes, and is worthless without the phone it was sent to");

int main(int argc, char *argv[]) {
    google::ParseCommandLineFlags(&argc, &argv, true);
    chat_im::init_logger(FLAGS_run_mode, FLAGS_log_file, FLAGS_log_level);

    if (FLAGS_sms_access_key_id.empty() || FLAGS_sms_access_key_secret.empty() ||
        FLAGS_sms_manual_test_phone.empty()) {
        std::cerr << "missing credentials or phone number; see user.conf.example\n";
        return 2;
    }

    // Not thread safe before 7.84, so it is called once here rather than being
    // left to the implicit init inside curl_easy_init.
    curl_global_init(CURL_GLOBAL_ALL);

    chat_im::AliyunSmsVerifier sms(FLAGS_sms_access_key_id, FLAGS_sms_access_key_secret,
                                   FLAGS_sms_sign_name, FLAGS_sms_template_code,
                                   FLAGS_sms_endpoint, FLAGS_sms_timeout_ms);

    if (FLAGS_code.empty()) {
        std::cout << "requesting a code for " << FLAGS_sms_manual_test_phone << " ...\n";
        if (sms.request(FLAGS_sms_manual_test_phone) != chat_im::SmsResult::Ok) {
            std::cerr << "FAILED: provider did not accept the request (see log above)\n";
            curl_global_cleanup();
            return 1;
        }
        std::cout << "provider accepted the request.\n"
                     "Re-run with --code=<the code you received> to complete the check.\n";
        curl_global_cleanup();
        return 0;
    }

    const chat_im::SmsResult vr = sms.verify(FLAGS_sms_manual_test_phone, FLAGS_code);
    const bool ok = vr == chat_im::SmsResult::Ok;
    if (vr == chat_im::SmsResult::Unavailable) {
        std::cerr << "INCONCLUSIVE: the provider could not be reached\n";
        curl_global_cleanup();
        return 2;
    }
    std::cout << (ok ? "PASS: provider confirmed the code\n"
                     : "FAIL: provider rejected the code\n");

    // The check that matters as much as the happy path: a wrong code must be
    // refused. A verifier that returns true for everything passes the test
    // above and secures nothing.
    //
    // Run second on purpose -- the provider consumes a code once it matches, so
    // trying the wrong one first would leave nothing for the real check.
    const std::string wrong = (FLAGS_code == "000000") ? "111111" : "000000";
    if (sms.verify(FLAGS_sms_manual_test_phone, wrong) == chat_im::SmsResult::Ok) {
        std::cerr << "FAIL: a wrong code was also accepted\n";
        curl_global_cleanup();
        return 1;
    }
    std::cout << "wrong code correctly refused\n";

    curl_global_cleanup();
    return ok ? 0 : 1;
}
