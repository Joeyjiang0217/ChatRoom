#ifndef PCMCONVERT_H
#define PCMCONVERT_H

// Raw PCM conversion: resampling, channel mixing and sample-format conversion.
//
// It lives here rather than inside the recorder because it is a pure function with no
// dependency on anything else in the project, which is what makes it testable on its
// own. When recording goes wrong the symptom is "the audio is noise", and that is

#include <QByteArray>
#include <QAudioFormat>
#include <QList>
#include <QtEndian>
#include <QtGlobal>

#include <cmath>
#include <cstring>

namespace pcm {

// Convert `input` from `from` to `to`.
// Multiple channels are averaged to mono first, then copied out to the target count.
// Resampling is linear interpolation -- plenty for speech, and 48000 -> 16000 is an
// integer ratio, where interpolation degenerates to exact point sampling anyway.
inline QByteArray convert(const QByteArray& input,
                          const QAudioFormat& from, const QAudioFormat& to)
{
    if (input.isEmpty() || !from.isValid() || !to.isValid()) {
        return QByteArray();
    }
    if (from.sampleRate() == to.sampleRate() && from.channelCount() == to.channelCount()
        && from.sampleFormat() == to.sampleFormat()) {
        return input;   // identical, nothing to do
    }

    const int srcBytesPerFrame  = from.bytesPerFrame();
    const int srcBytesPerSample = from.bytesPerSample();
    if (srcBytesPerFrame <= 0 || srcBytesPerSample <= 0) {
        return QByteArray();
    }
    const qsizetype srcFrames = input.size() / srcBytesPerFrame;
    if (srcFrames <= 0) {
        return QByteArray();
    }

    const int srcChannels = from.channelCount();
    const char* src = input.constData();

    // 1) Flatten to a mono float sequence, averaging the channels of each frame.
    //    normalizedSampleValue normalises a sample to [-1, 1] according to `from`,
    //    so UInt8 / Int16 / Int32 / Float need no special cases here.
    QList<float> mono;
    mono.reserve(srcFrames);
    for (qsizetype i = 0; i < srcFrames; ++i) {
        const char* frame = src + i * srcBytesPerFrame;
        float sum = 0.0f;
        for (int c = 0; c < srcChannels; ++c) {
            sum += from.normalizedSampleValue(frame + c * srcBytesPerSample);
        }
        mono.push_back(sum / static_cast<float>(srcChannels));
    }

    // 2) Resample
    const double ratio = static_cast<double>(from.sampleRate())
                       / static_cast<double>(to.sampleRate());
    const qsizetype dstFrames = static_cast<qsizetype>(std::floor(srcFrames / ratio));
    if (dstFrames <= 0) {
        return QByteArray();
    }

    const int dstChannels      = to.channelCount();
    const int dstBytesPerSample = to.bytesPerSample();
    QByteArray output;
    output.resize(dstFrames * dstChannels * dstBytesPerSample);
    char* dst = output.data();

    for (qsizetype j = 0; j < dstFrames; ++j) {
        const double pos  = j * ratio;
        const qsizetype i0 = static_cast<qsizetype>(pos);
        const qsizetype i1 = qMin(i0 + 1, srcFrames - 1);
        const float frac  = static_cast<float>(pos - i0);
        const float value = mono[i0] * (1.0f - frac) + mono[i1] * frac;

        // 3) Write out in the target sample format, copying mono to every target channel
        for (int c = 0; c < dstChannels; ++c) {
            char* out = dst + (j * dstChannels + c) * dstBytesPerSample;
            switch (to.sampleFormat()) {
            case QAudioFormat::Float: {
                float v = value;
                std::memcpy(out, &v, sizeof(v));
                break;
            }
            case QAudioFormat::Int32: {
                qint32 v = static_cast<qint32>(qBound(-1.0f, value, 1.0f) * 2147483647.0f);
                qToLittleEndian(v, out);
                break;
            }
            case QAudioFormat::UInt8: {
                quint8 v = static_cast<quint8>((qBound(-1.0f, value, 1.0f) * 127.0f) + 128.0f);
                std::memcpy(out, &v, sizeof(v));
                break;
            }
            case QAudioFormat::Int16:
            default: {
                qint16 v = static_cast<qint16>(qBound(-1.0f, value, 1.0f) * 32767.0f);
                qToLittleEndian(v, out);
                break;
            }
            }
        }
    }
    return output;
}

}  // namespace pcm

#endif // PCMCONVERT_H
