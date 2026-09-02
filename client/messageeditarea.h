#ifndef MESSAGEEDITAREA_H
#define MESSAGEEDITAREA_H

#include <QWidget>
#include <QPushButton>
#include <QPlainTextEdit>
#include <QLabel>

#include "model/data.h"

class MessageEditArea : public QWidget
{
    Q_OBJECT
public:
    explicit MessageEditArea(QWidget *parent = nullptr);

    void initSignalSlot();
    void sendTextMessage();

    // 让输入框里 回车=发送, Ctrl+回车 / Shift+回车 = 换行.
    // ⚠️ QPlainTextEdit 默认是 回车换行, 要改这个行为只能拦按键事件.
    //    用事件过滤器而不是继承一个子类, 是因为只改这一个行为, 不值得为它多一个类.
    bool eventFilter(QObject* watched, QEvent* event) override;
    // ⚠️ 直接收服务器认过的那条消息.
    //    发送者收不到自己这条消息的 websocket 推送(网关会把你从收件人列表里去掉),
    //    所以自己发的消息只能靠 new_message 的响应来渲染 —— 那条响应里的
    //    messageId / timestamp / sender 才是服务器认的版本.
    void addSelfMessage(const model::Message& message);
    void addOtherMessage(const model::Message& message);

    void clickSendImageBtn();
    void clickSendFileBtn();

    void soundRecordPressed();
    void soundRecordReleased();
    void sendSpeech(const QString& path);

private:
    QPushButton* sendImageBtn;
    QPushButton* sendFileBtn;
    QPushButton* sendSpeechBtn;
    QPushButton* showHistoryBtn;
    QPlainTextEdit* textEdit;
    QPushButton* sendTextBtn;
    QLabel* tipLabel;

    // 中文输入法正在拼字(有 preedit 文本)时, 回车是用来把候选词上屏的, 绝不能当成 "发送".
    // 通过在事件过滤器里盯着 QEvent::InputMethod 来跟踪这个状态 ——
    // 这样不用为了一个标志位去继承一个 QPlainTextEdit 子类.
    bool imeComposing = false;

signals:
};

#endif // MESSAGEEDITAREA_H
