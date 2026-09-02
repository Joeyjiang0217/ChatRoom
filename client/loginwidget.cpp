#include "loginwidget.h"

#include <QGridLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QInputDialog>

#include "phoneloginwidget.h"
#include "model/datacenter.h"
#include "network/netclient.h"
#include "language.h"
#include "mainwidget.h"
#include "toast.h"

using namespace model;

LoginWidget::LoginWidget(QWidget *parent)
    : QWidget{parent}
{
    // 1. 设置本窗口的基本属性
    this->setFixedSize(400, 350);
    this->setWindowTitle(tr("登录"));
    this->setWindowIcon(QIcon(":/resource/image/logo.png"));
    this->setStyleSheet("QWidget { background-color: rgb(255, 255, 255); }");
    this->setAttribute(Qt::WA_DeleteOnClose);

    // 2. 创建布局管理器
    QGridLayout* layout = new QGridLayout();
    layout->setSpacing(0);
    layout->setContentsMargins(50, 0, 50, 0);
    this->setLayout(layout);

    // 3. 创建标题
    titleLabel = new QLabel();
    titleLabel->setText(tr("登录"));
    titleLabel->setAlignment(Qt::AlignCenter);
    titleLabel->setFixedHeight(50);
    titleLabel->setStyleSheet("QLabel { font-size: 40px; font-weight: 600; }");

    // 4. 创建用户名输入框
    QString editStyle = "QLineEdit { border: none; border-radius: 10px; font-size: 20px; background-color: rgb(240, 240, 240); padding-left:5px; }";
    usernameEdit = new QLineEdit();
    usernameEdit->setFixedHeight(40);
    usernameEdit->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    usernameEdit->setPlaceholderText(tr("输入用户名"));
    usernameEdit->setStyleSheet(editStyle);

    // 5. 创建密码输入框
    passwordEdit = new QLineEdit();
    passwordEdit->setFixedHeight(40);
    passwordEdit->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    passwordEdit->setPlaceholderText(tr("输入密码"));
    passwordEdit->setStyleSheet(editStyle);
    passwordEdit->setEchoMode(QLineEdit::Password);

    // 6. 创建昵称输入框.
    //    ⚠️ 老师那版这一行是 "图形验证码". 新后端没有验证码这个东西
    //       (get_random_verify_code 这条路由根本不存在), 而注册反倒多了一个 nickname 字段,
    //       所以这一行改成昵称, 只在注册模式下显示.
    nicknameEdit = new QLineEdit();
    nicknameEdit->setFixedHeight(40);
    nicknameEdit->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    nicknameEdit->setPlaceholderText(tr("输入昵称(不填就用用户名)"));
    nicknameEdit->setStyleSheet(editStyle);
    nicknameEdit->hide();		// 登录模式下用不上

    // 7. 创建登录按钮
    submitBtn = new QPushButton();
    submitBtn->setText(tr("登录"));
    submitBtn->setFixedHeight(40);
    submitBtn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    QString btnGreenStyle = "QPushButton { border: none; border-radius: 10px; background-color: rgb(44, 182, 61); color: rgb(255, 255, 255); }";
    btnGreenStyle += "QPushButton:pressed { background-color: rgb(240, 240, 240); }";
    submitBtn->setStyleSheet(btnGreenStyle);

    // 8. 创建切换到手机号登录按钮
    phoneModeBtn = new QPushButton();
    phoneModeBtn->setFixedSize(100, 40);
    phoneModeBtn->setText(tr("手机号登录"));
    QString btnWhiteStyle = "QPushButton { border: none; border-radius: 10px; background-color: transparent; }";
    btnWhiteStyle += "QPushButton:pressed { background-color: rgb(240, 240, 240); }";
    phoneModeBtn->setStyleSheet(btnWhiteStyle);

    // 9. 创建切换模式(登录和注册)按钮
    switchModeBtn = new QPushButton();
    switchModeBtn->setFixedSize(100, 40);
    switchModeBtn->setText(tr("注册"));
    switchModeBtn->setStyleSheet(btnWhiteStyle);

    // 10. 服务器地址按钮
    serverBtn = new QPushButton();
    serverBtn->setFixedHeight(30);
    serverBtn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    serverBtn->setStyleSheet("QPushButton { border: none; background-color: transparent; color: rgb(150, 150, 150); font-size: 12px; }"
                             "QPushButton:hover { color: rgb(44, 182, 61); }");
    refreshServerBtnText();

    // 10b. 语言切换按钮
    langBtn = new QPushButton();
    langBtn->setFixedSize(70, 30);
    langBtn->setStyleSheet(serverBtn->styleSheet());
    langBtn->setText(Language::instance()->otherName());

    // 11. 添加到布局管理器中
    layout->addWidget(titleLabel, 0, 0, 1, 5);
    layout->addWidget(usernameEdit, 1, 0, 1, 5);
    layout->addWidget(passwordEdit, 2, 0, 1, 5);
    layout->addWidget(nicknameEdit, 3, 0, 1, 5);
    layout->addWidget(submitBtn, 4, 0, 1, 5);
    layout->addWidget(phoneModeBtn, 5, 0, 1, 1);
    layout->addWidget(switchModeBtn, 5, 4, 1, 1);
    layout->addWidget(serverBtn, 6, 0, 1, 4);
    layout->addWidget(langBtn, 6, 4, 1, 1);

    // 12. 处理信号槽
    connect(switchModeBtn, &QPushButton::clicked, this, &LoginWidget::switchMode);
    connect(serverBtn, &QPushButton::clicked, this, &LoginWidget::clickServerBtn);
    connect(langBtn, &QPushButton::clicked, this, &LoginWidget::clickLangBtn);

    connect(phoneModeBtn, &QPushButton::clicked, this, [=]() {
        PhoneLoginWidget* phoneLoginWidget = new PhoneLoginWidget(nullptr);
        phoneLoginWidget->show();

        // 关闭当前窗口
        this->close();
    });

    connect(submitBtn, &QPushButton::clicked, this, &LoginWidget::clickSubmitBtn);
    // 回车直接提交
    connect(passwordEdit, &QLineEdit::returnPressed, this, &LoginWidget::clickSubmitBtn);
}

void LoginWidget::clickLangBtn()
{
    // Language::toggle() rebuilds this window, so there is nothing to refresh here.
    Language::instance()->toggle();
}

void LoginWidget::refreshServerBtnText()
{
    // Deliberately short. This window has a fixed width and this button shares its row
    // with the language toggle, so a label that grows with the translation pushes into
    // the button next to it. The "click to change" hint lives in the tooltip instead,
    // where it costs no width in any language.
    serverBtn->setText(tr("服务器: %1").arg(network::NetClient::serverHost()));
    serverBtn->setToolTip(tr("点击修改服务器地址"));
}

void LoginWidget::clickServerBtn()
{
    bool ok = false;
    QString host = QInputDialog::getText(this, tr("服务器地址"),
                                         tr("网关所在主机的 IP 或域名\n"
                                            "(HTTP 用 9000 端口, WebSocket 用 9001 端口)"),
                                         QLineEdit::Normal, network::NetClient::serverHost(), &ok);
    if (!ok || host.trimmed().isEmpty()) {
        return;
    }
    network::NetClient::setServerHost(host);
    refreshServerBtnText();
    Toast::showMessage(tr("服务器地址已更新为 ") + host.trimmed());
}

// 这个函数用来 "切换模式" , 把登录模式切换成注册, 注册切换成登录
void LoginWidget::switchMode()
{
    if (isLoginMode) {
        // 当前是登录模式, 切换到注册模式
        this->setWindowTitle(tr("注册"));
        titleLabel->setText(tr("注册"));
        submitBtn->setText(tr("注册"));
        phoneModeBtn->setText(tr("手机号注册"));
        switchModeBtn->setText(tr("登录"));
        nicknameEdit->show();
    } else {
        // 当前是注册模式, 切换到登录模式
        this->setWindowTitle(tr("登录"));
        titleLabel->setText(tr("登录"));
        submitBtn->setText(tr("登录"));
        phoneModeBtn->setText(tr("手机号登录"));
        switchModeBtn->setText(tr("注册"));
        nicknameEdit->hide();
    }
    isLoginMode = !isLoginMode;
}

void LoginWidget::clickSubmitBtn()
{
    // 1. 先从输入框拿到必要的内容
    const QString& username = usernameEdit->text();
    const QString& password = passwordEdit->text();
    if (username.isEmpty() || password.isEmpty()) {
        Toast::showMessage(tr("用户名/密码不能为空!"));
        return;
    }

    // 2. 真正去发送网络请求.
    DataCenter* dataCenter = DataCenter::getInstance();
    if (isLoginMode) {
        connect(dataCenter, &DataCenter::userLoginDone, this, &LoginWidget::userLoginDone, Qt::UniqueConnection);
        dataCenter->userLoginAsync(username, password);
    } else {
        connect(dataCenter, &DataCenter::userRegisterDone, this, &LoginWidget::userRegisterDone, Qt::UniqueConnection);
        dataCenter->userRegisterAsync(username, password, nicknameEdit->text());
    }
    submitBtn->setEnabled(false);
}

void LoginWidget::userLoginDone(bool ok, const QString& reason)
{
    submitBtn->setEnabled(true);

    // 登录失败, 给用户反馈失败原因.
    // ⚠️ "密码错误" 这种是 HTTP 200 + success=false 的业务拒绝, 不是异常状态, 照实说就行.
    if (!ok) {
        Toast::showMessage(tr("登录失败! ") + reason);
        return;
    }

    // 登录成功, 需要跳转到主界面.
    MainWidget* mainWidget = MainWidget::getInstance();
    mainWidget->show();

    this->close();
}

void LoginWidget::userRegisterDone(bool ok, const QString &reason)
{
    submitBtn->setEnabled(true);

    if (!ok) {
        Toast::showMessage(tr("注册失败! ") + reason);
        return;
    }
    Toast::showMessage(tr("注册成功, 请登录"));

    // 切换到登录界面
    this->switchMode();
}
