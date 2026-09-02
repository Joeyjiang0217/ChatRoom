# third/ — vendored third-party code (NOT written by me)

Everything under this directory is third-party source, vendored so that the
repository builds after a plain `git clone` with no manual SDK installation.

## aip-cpp-sdk

| | |
|---|---|
| Upstream | Baidu AI Cloud C++ SDK (`aip-cpp-sdk`), version **4.16.7** |
| License | Apache License 2.0 (copyright headers left intact in every file) |
| Vendored on | 2026-07-28 |

**Only the subset needed for speech recognition is vendored** — `speech.h` plus
the four headers it pulls in (`base/base.h`, `base/http.h`, `base/base64.h`,
`base/utils.h`). The rest of the SDK (OCR, face, NLP, ...) is not used here.

The SDK is header-only but depends on system libraries: **libcurl**, **OpenSSL**
and **jsoncpp**. See the top-level `CMakeLists.txt`.

### ⚠️ Known defects in this SDK — worked around, never patched

These files are kept **byte-identical to upstream**. Modifying vendored code
would blur the line between third-party and my own work and make upgrades
painful, so every defect below is handled in the adapter layer
(`speech/source/baidu_asr_client.hpp`) instead:

1. **`AipBase::getAccessToken()` never refreshes.** The `if (!access_token.empty())`
   early-return shadows the expiry check below it, making that check dead code.
   A long-running process therefore keeps using one token forever and fails
   wholesale once it expires.
   → Worked around by treating upstream error `3302` as the refresh signal and
   clearing the (public) `access_token` member.
2. **`AipBase::_expired_time` is never initialized** by the constructor, yet it is
   read in `getAccessToken()` — undefined behaviour.
   → Worked around by warming the token up at startup so that branch is never
   reached.
3. **Token access is unsynchronized.** Concurrent workers read and write the same
   `std::string`.
   → Worked around by serializing every access behind a mutex in the adapter and
   handing out copies.
4. **`Speech::recognize()` hardcodes `cuid` to the API key** and offers no way to
   pass `dev_pid`.
   → Worked around by assembling the request body directly and calling the
   public `request_asr()`.
5. **No `curl_global_init()` anywhere**, while libcurl < 7.84 is not thread-safe
   during implicit global initialization.
   → Worked around by calling it explicitly in `main()`.

## cpp-httplib

| | |
|---|---|
| Upstream | [`yhirose/cpp-httplib`](https://github.com/yhirose/cpp-httplib), version **0.46.0** |
| License | MIT (copyright header left intact) |
| Vendored on | 2026-08-31 |

A single header, `include/httplib.h`, used by the gateway as its client-facing
HTTP server. Vendored rather than installed because it is the only dependency in
this project that ships as one file, and pinning it keeps the gateway's behaviour
reproducible across machines.

Kept **byte-identical to upstream**; every setting the gateway needs (payload
limits, timeouts, thread count) is available through the `Server` API and is
configured in `gateway/source/http_gateway.hpp` rather than by editing this file.
