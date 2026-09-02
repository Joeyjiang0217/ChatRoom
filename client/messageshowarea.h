#ifndef MESSAGESHOWAREA_H
#define MESSAGESHOWAREA_H

#include <QScrollArea>
#include <QWidget>
#include <QLabel>
#include <QPushButton>
#include <QTimer>
#include <QPainter>

#include "model/data.h"

// .h 文件中不宜进行 using namespace xxxx
using model::Message;

////////////////////////////////////////////////////////
/// 气泡配色
///
/// 文本气泡、文件气泡、语音气泡共用这一组常量.
/// 以前每个 paintEvent 里都各自写一遍 QColor(137, 217, 97),
/// 三份字面量散在三个地方, 改配色时漏掉任何一处, 表现出来就是
/// "语音气泡和文字气泡颜色不一样". 集中到这里之后, 它们在结构上
/// 就不可能再不一致了.
////////////////////////////////////////////////////////
namespace bubble {

// 自己发的消息(右侧, 绿底)
inline const QColor SELF_BG = QColor(137, 217, 97);
// 别人发的消息(左侧, 白底)
inline const QColor PEER_BG = QColor(255, 255, 255);

// 语音转文字那一块的浅灰底
inline const QColor ASR_BG  = QColor(238, 238, 238);

// 圆角半径, 以及气泡尖角占用的宽度
inline constexpr int RADIUS     = 10;
inline constexpr int TAIL_WIDTH = 10;

// 画一个消息气泡: 圆角矩形 + 侧边尖角.
//
// ⚠️ 文本气泡和语音气泡必须共用这一段代码, 不能各画各的.
//    之前两边虽然用的是同一个颜色值, 但各自写了一遍绘制流程, 结果肉眼看上去
//    就是不一样. 只统一常量不够 —— 统一到同一段绘制代码才是结构上的保证.
//
// x/y/w/h 用显式的整数而不是 QRect: QRect::right() 是 "left+width-1"(闭区间),
// 和这里需要的 "右边缘坐标" 差 1 像素, 用 QRect 很容易在尖角位置上错位.
void drawBubble(QPainter& painter, int x, int y, int w, int h, bool isLeft);

// 气泡里文字/图标的颜色.
// ⚠️ 取的是控件调色板的前景色 —— 文本气泡里那个 QLabel 用的就是它.
//    语音气泡也从同一个来源取, 才能和文本气泡真正一致;
//    自己定一个白色, 就会出现 "同样的绿底, 一个深色字一个白色字" 的割裂感.
QColor contentColor(const QWidget* widget);

}  // namespace bubble

////////////////////////////////////////////////////////
/// 表示消息展示区
////////////////////////////////////////////////////////
class MessageShowArea : public QScrollArea
{
    Q_OBJECT
public:
    MessageShowArea();

    // 尾插
    void addMessage(bool isLeft, const Message& message);
    // 头插
    void addFrontMessage(bool isLeft, const Message& message);
    // 清空消息
    void clear();
    // 滚动到末尾
    void scrollToEnd();

private:
    QWidget* container;
};

////////////////////////////////////////////////////////
/// 表示一个消息元素
/// 这个里面要能同时支持 文本消息, 图片消息, 文件消息, 语音消息.
/// 当前先只考虑文本消息. 另外几个后续慢慢添加.
////////////////////////////////////////////////////////

class MessageItem : public QWidget {
    Q_OBJECT

public:
    // 此处的 isLeft 表示这个 Item 是否是一个 "左侧消息"
    MessageItem(bool isLeft);

    // 通过 工厂方法 创建 MessageItem 实例
    static MessageItem* makeMessageItem(bool isLeft, const Message& message);

    // 添加工厂函数
    static QWidget* makeTextMessageItem(bool isLeft, const QString& text);
    static QWidget* makeImageMessageItem(bool isLeft, const QString& fileId, const QByteArray& content);
    static QWidget* makeFileMessageItem(bool isLeft, const Message& message);
    static QWidget* makeSpeechMessageItem(bool isLeft, const Message& message);

private:
    bool isLeft;
};

////////////////////////////////////////////////////////
/// 创建类表示 "文本消息" 正文部分
/// 也让这个类表示 "文件消息"
/// (语音消息不走这里, 它有自己的 MessageSpeechLabel)
////////////////////////////////////////////////////////

class MessageContentLabel : public QWidget {
    Q_OBJECT
public:
    // fileName 可以作为 text 的一部分, 传递进来. 不需要单独列一个参数
    MessageContentLabel(const QString& text, bool isLeft, model::MessageType messageType, const QString& fileId,
        const QByteArray& content);

    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;

    void updateUI(const QString& fileId, const QByteArray& fileContent);
    void saveAsFile(const QByteArray& content);

private:
    QLabel* label;
    bool isLeft;

    model::MessageType messageType;
    QString fileId;
    QByteArray content;

    bool loadContentDone = false;
};

////////////////////////////////////////////////////////
/// 表示 "语音消息" 正文部分
///
/// 做成独立的类而不是塞进 MessageContentLabel: 语音气泡的内容(时长 + 声波图标)、
/// 尺寸规则(宽度随时长变化)、以及下方额外的一块 "语音转文字" 区域,
/// 和文本/文件气泡没有一处是共用的.
////////////////////////////////////////////////////////

class MessageSpeechLabel : public QWidget {
    Q_OBJECT
public:
    MessageSpeechLabel(bool isLeft, const QString& fileId, const QByteArray& content);

    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;

    void updateUI(const QString& fileId, const QByteArray& fileContent);

    void playDone();
    void speechConvertTextDone(const QString& fileId, const QString& text);
    // ⚠️ 语音服务是最容易在某个部署里干脆没有的那一个(它要第三方厂商的凭据).
    //    没有的时候这条路由回 503, 而另外 29 条照常工作 —— 这是设计好的降级, 要如实告诉用户.
    void speechConvertTextFailed(const QString& fileId, const QString& reason);

private:
    // 由 PCM 字节数反推时长. 语音统一是 16000Hz / 单声道 / Int16,
    // 所以 1 秒 = 16000 * 2 = 32000 字节.
    int durationSec() const;
    // 气泡里显示的 3" 这样的文本
    QString durationText() const;
    // 画声波图标. arcs 是要画几道弧(播放时用来做动画)
    void drawWave(QPainter& painter, int cx, int cy, int arcs) const;
    // 气泡本身的宽度: 跟着时长变长, 但有上下限
    int bubbleWidth() const;

    bool isLeft;
    QString fileId;
    QByteArray content;
    bool loadContentDone = false;

    // 播放状态. 播放时声波图标一道道亮起来, 循环
    bool playing = false;
    int waveFrame = 0;
    QTimer* waveTimer = nullptr;

    // 语音转文字的结果. 单独显示在气泡下方, 不覆盖气泡本身
    QLabel* speechTextLabel = nullptr;

    static constexpr int BUBBLE_HEIGHT = 40;
};

////////////////////////////////////////////////////////
/// 创建类表示 "图片消息" 正文部分
////////////////////////////////////////////////////////

class MessageImageLabel : public QWidget {
    Q_OBJECT

public:
    MessageImageLabel(const QString& fileId, const QByteArray& content, bool isLeft);

    void updateUI(const QString& fileId, const QByteArray& content);
    void paintEvent(QPaintEvent* event);

private:
    QPushButton* imageBtn;

    QString fileId;  		// 该图片在服务器对应的文件 id.
    QByteArray content;		// 图片的二进制数据
    bool isLeft;
};













#endif // MESSAGESHOWAREA_H
