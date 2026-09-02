#include "soundrecorder.h"
#include <QDir>
#include <QMediaDevices>
#include "pcmconvert.h"

#include "model/data.h"
#include "toast.h"

/////////////////////////////////////////////
/// 单例模式
/////////////////////////////////////////////
SoundRecorder* SoundRecorder::instance = nullptr;

SoundRecorder *SoundRecorder::getInstance()
{
    if (instance == nullptr) {
        instance = new SoundRecorder();
    }
    return instance;
}

QAudioFormat SoundRecorder::targetFormat()
{
    QAudioFormat f;
    f.setSampleRate(16000);
    f.setChannelCount(1);
    f.setSampleFormat(QAudioFormat::Int16);
    return f;
}

// 优先用 targetFormat(); 设备不支持就退到它自己的首选格式, 录完再转换.
bool SoundRecorder::pickFormat(const QAudioDevice &device, QAudioFormat *out)
{
    if (device.isNull()) {
        return false;
    }
    QAudioFormat target = targetFormat();
    if (device.isFormatSupported(target)) {
        *out = target;
        return true;
    }
    // ⚠️ 很常见: Realtek 的麦克风只肯给 48000Hz 双声道 Float,
    //    16000/单声道/Int16 一律不支持. 那就按它的来录, 之后自己转.
    QAudioFormat preferred = device.preferredFormat();
    if (preferred.isValid() && device.isFormatSupported(preferred)) {
        *out = preferred;
        return true;
    }
    return false;
}

// 播放参考 https://www.cnblogs.com/tony-yang-flutter/p/16477212.html
// 录制参考 https://doc.qt.io/qt-6/qaudiosource.html
SoundRecorder::SoundRecorder(QObject *parent)
    : QObject{parent} {
    // 1. 创建目录
    QDir soundRootPath(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation));
    soundRootPath.mkdir("sound");

    // 2. 初始化录制模块
    soundFile.setFileName(RAW_RECORD_PATH);

    QAudioDevice inputDevice = QMediaDevices::defaultAudioInput();
    if (inputDevice.isNull()) {
        failReason = tr("没有找到可用的录音设备");
        LOG() << "[录音]" << failReason;
    } else if (!pickFormat(inputDevice, &recordFormat)) {
        failReason = tr("录音设备 \"%1\" 不支持任何可用的格式").arg(inputDevice.description());
        LOG() << "[录音]" << failReason;
    } else {
        LOG() << "[录音] 设备=" << inputDevice.description()
              << "实际录音格式:" << recordFormat.sampleRate() << "Hz,"
              << recordFormat.channelCount() << "声道, sampleFormat="
              << static_cast<int>(recordFormat.sampleFormat());
        audioSource = new QAudioSource(inputDevice, recordFormat, this);
        connect(audioSource, &QAudioSource::stateChanged, this, [=](QtAudio::State state) {
            if (state == QtAudio::StoppedState && audioSource->error() != QtAudio::NoError) {
                LOG() << "[录音] 出错:" << audioSource->error();
            }
        });
    }

    // 3. 初始化播放模块
    outputDevices = new QMediaDevices(this);
    outputDevice = outputDevices->defaultAudioOutput();
    if (outputDevice.isNull()) {
        LOG() << "[播放] 没有找到可用的播放设备";
    } else if (!pickFormat(outputDevice, &playFormat)) {
        LOG() << "[播放] 设备不支持任何可用的格式";
    } else {
        LOG() << "[播放] 设备=" << outputDevice.description()
              << "实际播放格式:" << playFormat.sampleRate() << "Hz,"
              << playFormat.channelCount() << "声道, sampleFormat="
              << static_cast<int>(playFormat.sampleFormat());
        audioSink = new QAudioSink(outputDevice, playFormat, this);

        connect(audioSink, &QAudioSink::stateChanged, this, [=](QtAudio::State state) {
            if (state == QtAudio::IdleState) {
                this->stopPlay();
                emit this->soundPlayDone();
            } else if (state == QtAudio::StoppedState) {
                if (audioSink->error() != QtAudio::NoError) {
                    LOG() << "[播放] 出错:" << audioSink->error();
                }
            }
        });
    }
}

//////////////////////////////////////////////////////////////////
/// PCM 格式转换
//////////////////////////////////////////////////////////////////

QByteArray SoundRecorder::convertPcm(const QByteArray &input,
                                     const QAudioFormat &from, const QAudioFormat &to)
{
    // 实现在 pcmconvert.h —— 那是个不依赖项目内其他东西的纯函数, 方便单独做数值测试
    return pcm::convert(input, from, to);
}

//////////////////////////////////////////////////////////////////
/// 录制
//////////////////////////////////////////////////////////////////

void SoundRecorder::startRecord() {
    if (audioSource == nullptr) {
        // 以前这里会直接崩. 现在如实告诉用户.
        LOG() << "[录音] 设备不可用, 忽略这次录音:" << failReason;
        Toast::showMessage(tr("无法录音: ") + (failReason.isEmpty() ? tr("录音设备不可用") : failReason));
        return;
    }
    if (!soundFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        LOG() << "[录音] 临时文件打开失败:" << soundFile.errorString();
        Toast::showMessage(tr("无法录音: 临时文件打不开"));
        return;
    }
    audioSource->start(&soundFile);
}

void SoundRecorder::stopRecord() {
    if (audioSource == nullptr) {
        return;
    }
    audioSource->stop();
    soundFile.close();

    // 把设备格式的原始数据, 转换成统一的上传格式(16000/单声道/Int16)
    QByteArray raw = model::loadFileToByteArray(RAW_RECORD_PATH);
    if (raw.isEmpty()) {
        LOG() << "[录音] 没有录到数据";
        Toast::showMessage(tr("没有录到声音"));
        return;
    }
    QByteArray converted = convertPcm(raw, recordFormat, targetFormat());
    if (converted.isEmpty()) {
        LOG() << "[录音] 格式转换失败";
        Toast::showMessage(tr("录音格式转换失败"));
        return;
    }
    LOG() << "[录音] 原始" << raw.size() << "字节(" << recordFormat.sampleRate() << "Hz,"
          << recordFormat.channelCount() << "声道) -> 转换后" << converted.size() << "字节(16000Hz, 单声道, Int16)";
    model::writeByteArrayToFile(RECORD_PATH, converted);

    emit this->soundRecordDone(RECORD_PATH);
}

//////////////////////////////////////////////////////////////////
/// 播放
//////////////////////////////////////////////////////////////////

void SoundRecorder::startPlay(const QByteArray& content) {
    if (content.isEmpty()) {
        Toast::showMessage(tr("数据加载中, 请稍后播放"));
        return;
    }
    if (audioSink == nullptr) {
        LOG() << "[播放] 设备不可用";
        Toast::showMessage(tr("无法播放: 播放设备不可用"));
        return;
    }

    // 收到的语音一律是 targetFormat(), 播放设备不一定支持, 需要转成设备的格式
    QByteArray playable = convertPcm(content, targetFormat(), playFormat);
    if (playable.isEmpty()) {
        LOG() << "[播放] 格式转换失败";
        return;
    }

    // 1. 把数据写入到临时文件
    model::writeByteArrayToFile(PLAY_PATH, playable);

    // 2. 播放语音
    inputFile.setFileName(PLAY_PATH);
    if (!inputFile.open(QIODevice::ReadOnly)) {
        LOG() << "[播放] 临时文件打开失败:" << inputFile.errorString();
        return;
    }
    audioSink->start(&inputFile);
}

void SoundRecorder::stopPlay() {
    if (audioSink == nullptr) {
        return;
    }
    audioSink->stop();
    inputFile.close();
}
