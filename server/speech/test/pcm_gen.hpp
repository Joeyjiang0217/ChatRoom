#pragma once
// Synthesizes test audio in memory.
//
// Tests generate their input rather than shipping a sample file, for three
// reasons: the repository ignores *.pcm so a committed sample would not survive
// a clone; a caller-controlled duration is what makes the boundary cases (just
// under / just over the limit) expressible at all; and silence -- the input
// that makes a real recognizer succeed with an EMPTY result -- is trivial to
// produce and impossible to find lying around.
#include <cmath>
#include <cstdint>
#include <string>

namespace chat_im {
namespace testing_audio {

// 16-bit signed, mono, little endian: the only shape the upstream accepts.
inline std::string Pcm(int32_t sample_rate, int duration_ms, double amplitude,
                       double frequency_hz = 440.0) {
    const int64_t samples = static_cast<int64_t>(sample_rate) * duration_ms / 1000;
    std::string out;
    out.reserve(static_cast<size_t>(samples) * 2);
    for (int64_t i = 0; i < samples; ++i) {
        const double t = static_cast<double>(i) / sample_rate;
        const auto v = static_cast<int16_t>(amplitude * 32767.0 *
                                            std::sin(2.0 * M_PI * frequency_hz * t));
        out.push_back(static_cast<char>(v & 0xFF));
        out.push_back(static_cast<char>((v >> 8) & 0xFF));
    }
    return out;
}

inline std::string Silence(int32_t sample_rate, int duration_ms) {
    return Pcm(sample_rate, duration_ms, 0.0);
}

inline std::string Tone(int32_t sample_rate, int duration_ms) {
    return Pcm(sample_rate, duration_ms, 0.6);
}

// Same samples with a canonical 44-byte RIFF/WAVE header in front.
inline std::string Wav(int32_t sample_rate, int duration_ms) {
    const std::string pcm = Tone(sample_rate, duration_ms);
    const uint32_t data_size = static_cast<uint32_t>(pcm.size());
    const uint32_t byte_rate = static_cast<uint32_t>(sample_rate) * 2;
    std::string h;
    auto u32 = [&h](uint32_t v) {
        for (int i = 0; i < 4; ++i) h.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
    };
    auto u16 = [&h](uint16_t v) {
        for (int i = 0; i < 2; ++i) h.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
    };
    h += "RIFF";  u32(36 + data_size);
    h += "WAVE";
    h += "fmt ";  u32(16); u16(1); u16(1);
    u32(static_cast<uint32_t>(sample_rate)); u32(byte_rate); u16(2); u16(16);
    h += "data";  u32(data_size);
    return h + pcm;
}

}  // namespace testing_audio
}  // namespace chat_im
