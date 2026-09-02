#pragma once
// Local validation of incoming audio.
//
// The upstream validates all of this too, so why duplicate it? Because a
// request that only the upstream rejects has already cost a public-internet
// round trip AND one call out of a finite daily quota. Checking locally is a
// division; checking remotely is a bill. It also produces a far better error
// message, and it produces it in milliseconds instead of seconds.
//
// Related: brpc drops connections at its own body-size ceiling (64MB by
// default) during protocol parsing, before any of our code runs -- the caller
// then sees "connection reset" with no explanation at all. Our own cap has to
// sit well below that so failures happen where we can still describe them.
#include <cmath>
#include <cstdint>
#include <string>
#include "speech.pb.h"

namespace chat_im {

// Fixed by the upstream contract: 16-bit samples, single channel.
static constexpr int kBytesPerSample = 2;
static constexpr int kChannels       = 1;
// A canonical WAV header. Files with extra chunks exist, so this is only used
// to keep the DURATION estimate honest, never to parse the audio.
static constexpr int64_t kWavHeaderBytes = 44;

struct AudioLimits {
    int32_t max_duration_ms = 60000;            // upstream caps one utterance at 60s
    int32_t min_duration_ms = 500;              // below this the upstream reports "too short"
    int64_t max_bytes       = 2 * 1024 * 1024;  // ~60s of 16kHz/16-bit/mono
};

// proto3 scalars have no presence, so an old client that omits sample_rate
// sends 0. Zero samples per second is not a meaningful value, which is exactly
// what makes it safe to use as a sentinel.
inline int32_t NormalizeSampleRate(int32_t rate) { return rate == 0 ? 16000 : rate; }

inline bool IsSupportedSampleRate(int32_t rate) { return rate == 8000 || rate == 16000; }

// Bytes of actual sample data, excluding any container header.
inline int64_t SampleBytes(AudioFormat format, size_t total) {
    int64_t n = static_cast<int64_t>(total);
    if (format == AUDIO_WAV) n -= kWavHeaderBytes;
    return n < 0 ? 0 : n;
}

inline double DurationMs(int64_t sample_bytes, int32_t rate) {
    const double bytes_per_second = static_cast<double>(rate) * kBytesPerSample * kChannels;
    return bytes_per_second <= 0 ? 0.0 : sample_bytes * 1000.0 / bytes_per_second;
}

// Cheap sanity check so a mislabeled container is caught here rather than
// upstream. Not a full parser -- just the two magic markers.
inline bool LooksLikeWav(const std::string &audio) {
    return audio.size() >= 12 && audio.compare(0, 4, "RIFF") == 0 &&
           audio.compare(8, 4, "WAVE") == 0;
}

// Returns SPEECH_OK when the payload may be forwarded upstream; otherwise fills
// `errmsg` and returns the specific reason.
inline SpeechErrorCode ValidateAudio(const std::string &audio, AudioFormat format,
                                     int32_t sample_rate, const AudioLimits &limits,
                                     std::string *errmsg) {
    if (audio.empty()) {
        *errmsg = "audio payload is empty";
        return INVALID_AUDIO;
    }
    if (!IsSupportedSampleRate(sample_rate)) {
        *errmsg = "unsupported sample rate " + std::to_string(sample_rate) +
                  ", expected 8000 or 16000";
        return INVALID_AUDIO;
    }
    if (format != AUDIO_PCM && format != AUDIO_WAV) {
        *errmsg = "unsupported audio format";
        return INVALID_AUDIO;
    }
    if (format == AUDIO_WAV && !LooksLikeWav(audio)) {
        *errmsg = "payload is declared as WAV but has no RIFF/WAVE header";
        return INVALID_AUDIO;
    }
    // Byte cap before duration: it is the cheaper check and it bounds memory.
    if (static_cast<int64_t>(audio.size()) > limits.max_bytes) {
        *errmsg = "audio exceeds the size limit of " + std::to_string(limits.max_bytes) +
                  " bytes";
        return AUDIO_TOO_LARGE;
    }
    // The upstream limit is expressed in SECONDS, not bytes, and bytes only
    // become seconds once the sample rate is known -- which is why sample_rate
    // had to be part of the contract.
    const double ms = DurationMs(SampleBytes(format, audio.size()), sample_rate);
    if (ms > limits.max_duration_ms) {
        *errmsg = "audio is " + std::to_string(static_cast<int>(ms)) +
                  "ms long, the limit is " + std::to_string(limits.max_duration_ms) + "ms";
        return AUDIO_TOO_LONG;
    }
    if (ms < limits.min_duration_ms) {
        *errmsg = "audio is " + std::to_string(static_cast<int>(ms)) +
                  "ms long, the minimum is " + std::to_string(limits.min_duration_ms) + "ms";
        return AUDIO_TOO_SHORT;
    }
    return SPEECH_OK;
}

}  // namespace chat_im
