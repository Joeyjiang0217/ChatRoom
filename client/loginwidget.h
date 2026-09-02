#ifndef LOGINWIDGET_H
#define LOGINWIDGET_H

#include <QWidget>
#include <QLineEdit>
#include <QLabel>
#include <QPushButton>

class LoginWidget : public QWidget
{
    Q_OBJECT
public:
    explicit LoginWidget(QWidget *parent = nullptr);

    void switchMode();

    void clickSubmitBtn();
    void userLoginDone(bool ok, const QString& reason);
    void userRegisterDone(bool ok, const QString& reason);

    // 修改服务器地址. VM 的 IP 是 DHCP 拿的, 重启可能会变, 总不能每次都重新编译.
    void clickServerBtn();
    void refreshServerBtnText();
    // 中英文切换. 切换后这个窗口会被重建, 所以不需要自己去刷新每个控件的文字.
    void clickLangBtn();

private:
    bool isLoginMode = true;

    QLineEdit* usernameEdit;
    QLineEdit* passwordEdit;
    // ⚠️ 新后端的 username_register 多了一个 nickname 字段, 只在注册模式下显示.
    QLineEdit* nicknameEdit;

    QLabel* titleLabel;
    QPushButton* submitBtn;
    QPushButton* phoneModeBtn;
    QPushButton* switchModeBtn;
    QPushButton* serverBtn;
    QPushButton* langBtn;
signals:
};

#endif // LOGINWIDGET_H
