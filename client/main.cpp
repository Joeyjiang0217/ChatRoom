#include "mainwidget.h"

#include <QApplication>

#include "model/data.h"
#include "debug.h"

#include "language.h"
#include "loginwidget.h"

#include "model/datacenter.h"

FILE* output = nullptr;

void msgHandler(QtMsgType type, const QMessageLogContext& context, const QString& msg) {
    (void) type;
    (void) context;
    const QByteArray& log = msg.toUtf8();
    fprintf(output, "%s\n", log.constData());
    fflush(output);		// make sure it reaches disk
}

int main(int argc, char *argv[])
{
    QApplication a(argc, argv);

#if DEPOLY
    output = fopen("./log.txt", "a");
    qInstallMessageHandler(msgHandler);
#endif

    // Install the saved UI language BEFORE any widget exists. These widgets build their
    // text in their constructors, so a translator installed afterwards would not reach
    // anything that had already been built.
    Language::instance()->applySaved();

#if TEST_SKIP_LOGIN
    MainWidget* w = MainWidget::getInstance();
    w->show();
#else
    LoginWidget* loginWidget = new LoginWidget(nullptr);
    loginWidget->show();
#endif

    // * There is no /ping and no /health on this backend -- the API doc lists both
    //   under "not available yet". So there is no connectivity probe here; the first
    //   real request (the login) is the probe.
    return a.exec();
}
