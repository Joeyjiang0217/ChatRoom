#ifndef SOUNDRECORDER_H
#define SOUNDRECORDER_H

#include <QObject>
#include <QStandardPaths>
#include <QFile>
#include <QAudioSource>
#include <QAudioSink>
#include <QAudioFormat>
#include <QMediaDevices>

class SoundRecorder : public QObject
{
    Q_OBJECT
public:
    // 录制的原始数据(设备自己的格式), 只是中间产物
    const QString RAW_RECORD_PATH = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/sound/tmpRecordRaw.pcm";
    // 转换成 "上传格式" 之后的数据, 对外就是这个文件
    const QString RECORD_PATH = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/sound/tmpRecord.pcm";
    const QString PLAY_PATH = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/sound/tmpPlay.pcm";

    // ★ 语音消息在网络上传输的统一格式: 16000Hz / 单声道 / Int16 裸 PCM.
    //   为什么必须是一个固定值而不能跟着设备走:
    //   1) 后端语音识别只接受 8000 或 16000 (speech/source/audio.hpp: IsSupportedSampleRate);
    //   2) 更关键的是 SpeechMessage 里 只有 file_id, 没有采样率字段 ——
    //      收到别人的语音时无从得知它是用什么采样率录的.
    //      所以全体客户端必须约定同一个采样率, 否则互相播放都是错的.
    static QAudioFormat targetFormat();

public:
    static SoundRecorder* getInstance();

    // ⚠️ 设备不一定支持我们要的格式(比如很多 Realtek 麦克风只给 48000Hz 双声道),
    //    这两个函数用来在调用前判断, 别再像以前那样直接解引用一个没初始化的指针.
    bool isRecordAvailable() const { return audioSource != nullptr; }
    bool isPlayAvailable() const { return audioSink != nullptr; }
    // 设备不可用时的原因, 直接给用户看
    const QString& unavailableReason() const { return failReason; }

    /////////////////////////////////////////////////
    /// 录制语音
    /////////////////////////////////////////////////
    void startRecord();
    void stopRecord();

private:
    static SoundRecorder* instance;
    explicit SoundRecorder(QObject *parent = nullptr);

    QFile soundFile;
    // ⚠️ 一定要初始化成 nullptr.
    //    原来这里是裸的未初始化指针, 设备格式不支持时构造函数直接 return,
    //    指针里是随机值, 一点录音按钮就解引用野指针 -> 整个程序闪退.
    QAudioSource* audioSource = nullptr;
    // 实际录音用的格式(设备决定的), 停止录音后要从它转换到 targetFormat()
    QAudioFormat recordFormat;

    /////////////////////////////////////////////////
    /// 播放语音
    /////////////////////////////////////////////////
public:
    void startPlay(const QByteArray& content);
    void stopPlay();

private:
    QAudioSink *audioSink = nullptr;
    QMediaDevices *outputDevices = nullptr;
    QAudioDevice outputDevice;
    QAudioFormat playFormat;
    QFile inputFile;

    QString failReason;

    // 在两种 PCM 格式之间转换: 重采样 + 声道混合 + 采样格式转换.
    // 用线性插值重采样, 对语音来说足够了(48000 -> 16000 正好是 3 倍, 更是精确的).
    static QByteArray convertPcm(const QByteArray& input,
                                 const QAudioFormat& from, const QAudioFormat& to);
    // 挑一个设备真的支持的格式: 优先用 targetFormat(), 不行就退到设备首选格式
    static bool pickFormat(const QAudioDevice& device, QAudioFormat* out);

signals:
    // 录制完毕后发送这个信号, 带的是 已经转换成 targetFormat() 的文件路径
    void soundRecordDone(const QString& path);
    // 播放完毕发送这个信号
    void soundPlayDone();
};

#endif // SOUNDRECORDER_H
