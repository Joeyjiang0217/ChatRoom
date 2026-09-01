// Numeric test for pcm::convert.
//
// It needs no server and no audio hardware, which is the point: when a voice message
// comes out as noise, the question "is the conversion wrong, or is it everything else"
// is the expensive one, and this answers it in a second.
//
// The case that matters in practice is the one the hardware forces: a typical Realtek
// microphone refuses 16 kHz mono Int16 and only offers 48000 Hz stereo Float, so every
// recording has to be resampled before it can be sent.

#include <QCoreApplication>
#include <QAudioFormat>
#include <QByteArray>
#include <QDebug>
#include <QtEndian>

#include <cmath>

#include "pcmconvert.h"

namespace {

int failures = 0;

void check(bool ok, const QString &what)
{
    qInfo().noquote() << (ok ? "  [pass] " : "  [FAIL] ") + what;
    if (!ok) {
        ++failures;
    }
}

QAudioFormat fmt(int rate, int channels, QAudioFormat::SampleFormat sf)
{
    QAudioFormat f;
    f.setSampleRate(rate);
    f.setChannelCount(channels);
    f.setSampleFormat(sf);
    return f;
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);

    // One second of a 440 Hz sine, as the microphone would hand it over.
    const int srcRate = 48000;
    const int srcChannels = 2;
    const QAudioFormat from = fmt(srcRate, srcChannels, QAudioFormat::Float);

    QByteArray raw;
    raw.resize(srcRate * srcChannels * static_cast<int>(sizeof(float)));
    float *p = reinterpret_cast<float *>(raw.data());
    for (int i = 0; i < srcRate; ++i) {
        const float v = 0.5f * static_cast<float>(std::sin(2.0 * M_PI * 440.0 * i / srcRate));
        p[i * 2] = v;
        p[i * 2 + 1] = v;
    }
    qInfo().noquote() << QString("input: %1 bytes, 48000 Hz stereo Float, 1 s of 440 Hz")
                             .arg(raw.size());

    const QAudioFormat to = fmt(16000, 1, QAudioFormat::Int16);
    const QByteArray out = pcm::convert(raw, from, to);
    qInfo().noquote() << QString("output: %1 bytes").arg(out.size());

    check(out.size() == 16000 * 1 * 2,
          QString("frame count (expected %1 bytes, got %2)").arg(16000 * 2).arg(out.size()));

    // Compare against the analytically generated 16 kHz sine. 48000 -> 16000 is an
    // integer ratio, so interpolation should reproduce it essentially exactly.
    const qint16 *q = reinterpret_cast<const qint16 *>(out.constData());
    double maxErr = 0.0;
    double energy = 0.0;
    for (int j = 0; j < 16000; ++j) {
        const double expected =
            0.5 * std::sin(2.0 * M_PI * 440.0 * (j * 3) / 48000.0) * 32767.0;
        const double got = qFromLittleEndian(q[j]);
        maxErr = std::max(maxErr, std::abs(got - expected));
        energy += got * got;
    }
    const double rms = std::sqrt(energy / 16000.0);
    const double expectedRms = 0.5 * 32767.0 / std::sqrt(2.0);
    qInfo().noquote() << QString("max error = %1 of 32767 full scale, RMS = %2 (expected %3)")
                             .arg(maxErr, 0, 'f', 1).arg(rms, 0, 'f', 1)
                             .arg(expectedRms, 0, 'f', 1);

    check(maxErr < 2.0, "resampled waveform matches the analytic one (under 2 LSB)");
    check(std::abs(rms - expectedRms) < 100.0, "amplitude preserved: not clipped, not attenuated");

    // The playback direction: speakers commonly refuse 16 kHz too.
    const QByteArray back = pcm::convert(out, to, fmt(48000, 2, QAudioFormat::Float));
    check(back.size() == 48000 * 2 * static_cast<int>(sizeof(float)),
          QString("playback direction frame count (got %1 bytes)").arg(back.size()));

    check(pcm::convert(QByteArray(), from, to).isEmpty(), "empty input returns empty, no crash");
    check(pcm::convert(raw, from, from) == raw, "identical formats are returned untouched");

    qInfo().noquote() << (failures == 0 ? "==== all passed ===="
                                        : QString("==== %1 failed ====").arg(failures));
    return failures == 0 ? 0 : 1;
}
