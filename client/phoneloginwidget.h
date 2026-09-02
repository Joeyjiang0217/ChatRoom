#ifndef PHONELOGINWIDGET_H
#define PHONELOGINWIDGET_H

#include <QWidget>
#include <QLineEdit>
#include <QPushButton>
#include <QLabel>
#include <QTimer>

class PhoneLoginWidget : public QWidget
{
    Q_OBJECT
public:
    explicit PhoneLoginWidget(QWidget *parent = nullptr);

    void sendVerifyCode();
    void sendVerifyCodeDone();
    // ⚠️ 短信依赖第三方服务商, 在很多部署里压根没配. 没配/挂了的时候它回的是 "不可用"
    //    而不是 "你的验证码错了" —— 这两件事是特意做成可区分的, 界面上也要说清楚,
    //    不然用户会一直干等一条永远不会到的短信.
    void sendVerifyCodeFailed(const QString& reason);

    void clickSubmitBtn();
    void phoneLoginDone(bool ok, const QString& reason);
    void phoneRegisterDone(bool ok, const QString& reason);

    void countDown();
    void switchMode();
private:
    QLineEdit* phoneEdit;
    QPushButton* sendVerifyCodeBtn;
    QLineEdit* verifyCodeEdit;
    QLabel* titleLabel;
    QPushButton* submitBtn;
    QPushButton* switchModeBtn;

    bool isLoginMode = true;
    QString currentPhone = "";    // 记录是使用哪个手机号发送的验证码
    QTimer* timer;
    int leftTime = 30;

signals:
};

#endif // PHONELOGINWIDGET_H
