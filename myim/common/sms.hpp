#pragma once
// Phone verification through Alibaba Cloud's number-verification service
// (dypnsapi), plus the seam that lets tests run without it.
//
// ── Why the provider generates the code, not this service ──────────────────
//
// SendSmsVerifyCode / CheckSmsVerifyCode is the "verify code" product, not the
// plain SendSms product: the template carries the literal ##code##, the
// provider fills it in, stores it against the phone number, expires it, and
// answers whether a submitted code matches. This service never sees a code and
// never stores one.
//
// That removes a class of bug rather than merely avoiding it. The design this
// project is modelled on generates its own four-digit code and keeps
// code_id -> code in Redis WITHOUT the phone number, so a code obtained for
// one's own phone will validate a login for anybody else's number. Here the
// binding between code and phone is the provider's job and cannot be omitted
// by accident, because there is no code_id to get wrong.
//
// ── Why not the vendor's C++ SDK ───────────────────────────────────────────
//
// libalibabacloud-sdk-core.so declares DT_NEEDED libjsoncpp.so.19 (1.8.4) but
// references Json::Value::operator=(Json::Value&&), which only libjsoncpp.so.25
// (1.9.5) exports -- it was compiled against one jsoncpp and linked against
// another. libelasticlient.so needs 1.8.4, so linking both into this service
// fails outright; forcing 1.9.5 loads two ABI-incompatible definitions of
// Json::Value into one process. The SDK contributes request signing and an HTTP
// call, both of which libcurl and OpenSSL -- already linked here -- can do, so
// it is not worth a second copy of a type in the address space.
#include <curl/curl.h>
#include <json/json.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "base64.hpp"
#include "breaker.hpp"
#include "logger.hpp"
#include "token.hpp"

namespace chat_im {

// The seam. Callers depend on this and never on a provider.
//
// Two calls rather than one, because the code's lifetime belongs to whoever
// issued it: request() asks for a code to be delivered to a phone, verify()
// asks whether what the user typed matches. Neither returns or accepts a
// handle -- the phone number IS the key, which is precisely the binding whose
// absence breaks the reference implementation.
// ⚠️ Three outcomes, not a bool.
//
// "The code was wrong" and "the provider could not be reached" are different
// facts and must not collapse into one. A bool forces the caller to report an
// outage as "your code is wrong or expired", which is untrue, unactionable, and
// hides the outage -- the same conflation this project criticises in the
// reference implementation's database lookups, which return a null pointer for
// both "no such user" and "MySQL is down".
//
// It is also what lets a circuit breaker sit in front of this: only Unavailable
// counts as a failure. Counting a mistyped code would trip the breaker on
// perfectly healthy traffic.
enum class SmsResult {
    Ok,           // the provider did what was asked
    Rejected,     // reached, and it said no: wrong code, malformed number
    Unavailable,  // not reached, or it failed for reasons unrelated to the input
};

inline const char *toString(SmsResult r) {
    switch (r) {
        case SmsResult::Ok:          return "ok";
        case SmsResult::Rejected:    return "rejected";
        case SmsResult::Unavailable: return "unavailable";
    }
    return "unknown";
}

class SmsVerifier {
public:
    using ptr = std::shared_ptr<SmsVerifier>;
    virtual ~SmsVerifier() = default;

    virtual SmsResult request(const std::string &phone) = 0;
    virtual SmsResult verify(const std::string &phone, const std::string &code) = 0;
};

namespace detail {

// RFC 3986. Alibaba's signature specification asks for exactly this set of
// unreserved characters; the usual form-encoding rules (space as '+', '~'
// escaped) produce a different string to sign and a rejected request.
inline std::string percentEncode(const std::string &in) {
    static const char *hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size() * 3);
    for (unsigned char c : in) {
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                                c == '.' || c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

// UTC, ISO 8601, second resolution -- the only format the provider accepts, and
// it rejects timestamps more than about fifteen minutes from its own clock. A
// machine with a drifting clock therefore fails every request with a signature
// error, which reads like a credential problem and is not one.
inline std::string utcTimestamp(std::time_t now) {
    std::tm tm{};
    gmtime_r(&now, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

inline size_t curlCollect(char *ptr, size_t size, size_t nmemb, void *userdata) {
    auto *out = static_cast<std::string *>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

}  // namespace detail

class AliyunSmsVerifier : public SmsVerifier {
public:
    AliyunSmsVerifier(std::string access_key_id, std::string access_key_secret,
                      std::string sign_name, std::string template_code,
                      std::string endpoint = "dypnsapi.aliyuncs.com",
                      long timeout_ms = 5000)
        : _ak_id(std::move(access_key_id)),
          _ak_secret(std::move(access_key_secret)),
          _sign_name(std::move(sign_name)),
          _template_code(std::move(template_code)),
          _endpoint(std::move(endpoint)),
          _timeout_ms(timeout_ms) {}

    // Asks the provider to deliver a freshly minted code to `phone`.
    //
    // ⚠️ A true return means the provider ACCEPTED the request, not that the
    // message arrived. Delivery is asynchronous and can still fail at the
    // carrier; nothing here can observe that.
    SmsResult request(const std::string &phone) override {
        Json::Value body;
        return call("SendSmsVerifyCode",
                  {{"PhoneNumber", phone},
                   {"SignName", _sign_name},
                   {"TemplateCode", _template_code},
                   // ##code## is the placeholder the provider substitutes. The
                   // parameter is built with a JSON writer rather than by
                   // concatenation: the reference builds it with + and is safe
                   // only for as long as every value stays digits.
                    {"TemplateParam", templateParam()}},
                    &body);
    }

    // True only when the provider says the code matches this phone.
    SmsResult verify(const std::string &phone, const std::string &code) override {
        // Rejected locally so an empty submission cannot be turned into a
        // provider round trip, and can never be mistaken for a match.
        if (code.empty()) {
            LOG_WARN("empty verification code rejected without calling the provider");
            return SmsResult::Rejected;
        }
        Json::Value body;
        const SmsResult r = call("CheckSmsVerifyCode",
                  {{"PhoneNumber", phone}, {"VerifyCode", code}}, &body,
                  // A wrong code is the second most common outcome this call
                  // has, after a right one. Reporting it as an operational
                  // error would bury genuine provider failures -- expired
                  // credentials, exhausted quota, throttling -- under a stream
                  // of ordinary user typos.
                   {"isv.ValidateFail"});
        if (r != SmsResult::Ok) return r;
        // Code=OK only means the REQUEST was processed. Whether the code was
        // right is a separate field, and conflating the two accepts every
        // wrong code.
        const std::string result = body["Model"]["VerifyResult"].asString();
        if (result != "PASS") {
            LOG_INFO("verification code rejected by provider: {}",
                     result.empty() ? "(no VerifyResult)" : result);
            return SmsResult::Rejected;
        }
        return SmsResult::Ok;
    }

private:
    std::string templateParam() const {
        Json::Value v;
        v["code"] = "##code##";
        v["min"]  = "5";
        Json::StreamWriterBuilder w;
        w["indentation"] = "";
        return Json::writeString(w, v);
    }

    // Alibaba RPC-style signature, HMAC-SHA1 / v1.0.
    std::string sign(const std::map<std::string, std::string> &params) const {
        // std::map keeps the parameters in ascending byte order, which is what
        // the canonicalized query string requires.
        std::string canonical;
        for (const auto &kv : params) {
            if (!canonical.empty()) canonical.push_back('&');
            canonical += detail::percentEncode(kv.first);
            canonical.push_back('=');
            canonical += detail::percentEncode(kv.second);
        }
        const std::string to_sign = "POST&" + detail::percentEncode("/") + "&" +
                                    detail::percentEncode(canonical);
        // The trailing '&' on the key is part of the specification, not a typo.
        const std::string key = _ak_secret + "&";

        unsigned char mac[EVP_MAX_MD_SIZE];
        unsigned int  mac_len = 0;
        HMAC(EVP_sha1(), key.data(), static_cast<int>(key.size()),
             reinterpret_cast<const unsigned char *>(to_sign.data()), to_sign.size(),
             mac, &mac_len);
        return detail::b64Encode(mac, mac_len);
    }

    // Returns false on transport failure OR on a business-level rejection.
    //
    // ⚠️ The provider answers business failures -- exhausted quota, rate limit,
    // suspended account -- with HTTP 200 and a body saying so. Checking only the
    // transport result reports "sent" for a message that was never sent, which
    // is what both the reference implementation and my own earlier prototype
    // do: the user waits for a phone that will never ring and the log records
    // a success.
    // `expected` lists provider codes that are normal negative answers rather
    // than malfunctions. They still return false; they are just not logged as
    // errors.
    SmsResult call(const std::string &action,
                   const std::map<std::string, std::string> &business,
                   Json::Value *out,
                   std::initializer_list<const char *> expected = {}) {
        std::map<std::string, std::string> params = business;
        params["Action"]           = action;
        params["Version"]          = "2017-05-25";
        params["Format"]           = "JSON";
        params["AccessKeyId"]      = _ak_id;
        params["SignatureMethod"]  = "HMAC-SHA1";
        params["SignatureVersion"] = "1.0";
        // Must differ per request; the provider uses it to reject replays.
        params["SignatureNonce"]   = secureToken(16);
        params["Timestamp"]        = detail::utcTimestamp(std::time(nullptr));

        std::string form;
        for (const auto &kv : params) {
            if (!form.empty()) form.push_back('&');
            form += detail::percentEncode(kv.first) + "=" +
                    detail::percentEncode(kv.second);
        }
        // Signature is appended after signing and is not itself signed.
        form += "&Signature=" + detail::percentEncode(sign(params));

        std::string response;
        // A private easy handle per call. curl_easy_* is thread safe only when
        // a handle is used by one thread at a time, and these calls run on brpc
        // worker threads. The one-time curl_global_init lives in main(),
        // because 7.81's is not thread safe.
        CURL *curl = curl_easy_init();
        if (curl == nullptr) {
            LOG_ERROR("curl_easy_init failed for sms action {}", action);
            return SmsResult::Unavailable;
        }
        const std::string url = "https://" + _endpoint + "/";
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, form.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(form.size()));
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, detail::curlCollect);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, _timeout_ms);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, _timeout_ms);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

        const CURLcode rc = curl_easy_perform(curl);
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_cleanup(curl);

        if (rc != CURLE_OK) {
            LOG_ERROR("sms {} transport failure: {}", action, curl_easy_strerror(rc));
            return SmsResult::Unavailable;
        }

        Json::CharReaderBuilder rb;
        std::unique_ptr<Json::CharReader> reader(rb.newCharReader());
        std::string errs;
        if (!reader->parse(response.data(), response.data() + response.size(), out,
                           &errs)) {
            LOG_ERROR("sms {} returned unparseable body (http {}): {}", action, status,
                      errs);
            return SmsResult::Unavailable;
        }

        const std::string code = (*out)["Code"].asString();
        if (code != "OK") {
            bool benign = false;
            for (const char *e : expected) {
                if (code == e) { benign = true; break; }
            }
            // ⚠️ Never log the whole body: on the check call it contains the
            // phone number, and on some failures the provider echoes request
            // parameters back.
            if (benign) {
                LOG_INFO("sms {} declined by provider: Code={}", action, code);
                return SmsResult::Rejected;
            }
            LOG_ERROR("sms {} refused by provider (http {}): Code={} Message={}", action,
                      status, code, (*out)["Message"].asString());
            // Quota exhausted, throttled, credentials expired: the provider was
            // reached but the request did not do what it was for, and none of
            // it is the caller's fault. Treated as an outage so the breaker
            // sees it and callers get an honest message.
            return SmsResult::Unavailable;
        }
        return SmsResult::Ok;
    }

    std::string _ak_id;
    std::string _ak_secret;
    std::string _sign_name;
    std::string _template_code;
    std::string _endpoint;
    long        _timeout_ms;
};

// Test double. Records the code it would have sent so a test can read it back,
// which is the whole reason the automated suite never touches the provider:
// real delivery costs money, is rate limited, and needs a human holding a
// phone.
class FakeSmsVerifier : public SmsVerifier {
public:
    SmsResult request(const std::string &phone) override {
        std::lock_guard<std::mutex> lock(_mutex);
        ++_requests;
        if (_fail_requests) return SmsResult::Unavailable;
        _codes[phone] = "123456";
        return SmsResult::Ok;
    }

    SmsResult verify(const std::string &phone, const std::string &code) override {
        std::lock_guard<std::mutex> lock(_mutex);
        if (_fail_verify) return SmsResult::Unavailable;
        auto it = _codes.find(phone);
        // Matches the real provider on the point that matters: a code is only
        // ever valid for the number it was issued to, and it is consumed once.
        if (it == _codes.end() || it->second != code) return SmsResult::Rejected;
        _codes.erase(it);
        return SmsResult::Ok;
    }

    std::string codeFor(const std::string &phone) {
        std::lock_guard<std::mutex> lock(_mutex);
        auto it = _codes.find(phone);
        return it == _codes.end() ? std::string() : it->second;
    }
    int  requests() { std::lock_guard<std::mutex> lock(_mutex); return _requests; }
    void failRequests(bool v) { std::lock_guard<std::mutex> lock(_mutex); _fail_requests = v; }
    void failVerify(bool v)   { std::lock_guard<std::mutex> lock(_mutex); _fail_verify = v; }

private:
    std::mutex _mutex;
    std::unordered_map<std::string, std::string> _codes;
    int  _requests      = 0;
    bool _fail_requests = false;
    bool _fail_verify   = false;
};

// Wraps another verifier in a circuit breaker.
//
// The provider is a synchronous, paid, third-party HTTP call made from an RPC
// worker thread. When it stops answering, every phone-related handler blocks
// for the full timeout, and with brpc running nine workers a handful of
// concurrent requests takes the whole service down -- including the login and
// registration paths that need no SMS at all.
//
// ⚠️ Only Unavailable trips it. A wrong verification code is the single most
// common outcome this dependency has, and counting those would open the
// breaker under entirely healthy traffic.
class BreakingSmsVerifier : public SmsVerifier {
public:
    BreakingSmsVerifier(SmsVerifier::ptr inner, int failure_threshold,
                        long long cooldown_ms)
        : _inner(std::move(inner)),
          _breaker("sms-provider", failure_threshold, cooldown_ms) {}

    SmsResult request(const std::string &phone) override {
        return guard([&] { return _inner->request(phone); });
    }

    SmsResult verify(const std::string &phone, const std::string &code) override {
        return guard([&] { return _inner->verify(phone, code); });
    }

    Breaker &breaker() { return _breaker; }

private:
    template <typename Op>
    SmsResult guard(const Op &op) {
        if (!_breaker.allow()) {
            // Reported as unavailable rather than rejected: nothing about the
            // caller's input was examined.
            return SmsResult::Unavailable;
        }
        const SmsResult r = op();
        if (r == SmsResult::Unavailable) {
            _breaker.onFailure();
        } else {
            // A reachable provider that refuses a code is a healthy provider.
            _breaker.onSuccess();
        }
        return r;
    }

    SmsVerifier::ptr _inner;
    Breaker          _breaker;
};

}  // namespace chat_im
