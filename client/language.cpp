#include "language.h"

#include <QApplication>
#include <QSettings>
#include <QTranslator>
#include <QWidget>

#include "loginwidget.h"
#include "mainwidget.h"
#include "phoneloginwidget.h"
#include "model/data.h"

Language* Language::self = nullptr;

Language* Language::instance()
{
    if (self == nullptr) {
        self = new Language(qApp);
    }
    return self;
}

Language::Language(QObject* parent) : QObject(parent) {}

QString Language::otherName() const
{
    // Deliberately NOT wrapped in tr(): a language name is written in its own language,
    // so it must read the same whichever language the UI is currently in.
    return code == Chinese ? QStringLiteral("English") : QStringLiteral("中文");
}

void Language::install(Code target)
{
    if (translator != nullptr) {
        qApp->removeTranslator(translator);
        delete translator;
        translator = nullptr;
    }

    if (target == Chinese) {
        // Chinese is the source language, so no translator at all.
        code = Chinese;
        return;
    }

    translator = new QTranslator(this);
    // Baked into the binary by qt_add_translations, so there is no file to ship
    // alongside and no path to get wrong.
    if (translator->load(QStringLiteral(":/i18n/chatclient_en.qm"))) {
        qApp->installTranslator(translator);
        code = English;
    } else {
        LOG() << "could not load the English translation; staying on Chinese";
        delete translator;
        translator = nullptr;
        code = Chinese;
    }
}

void Language::applySaved()
{
    QSettings settings("ChatClient", "ChatClient");
    const QString saved = settings.value("language", "zh").toString();
    install(saved == QLatin1String("en") ? English : Chinese);
    LOG() << "UI language:" << (code == English ? "en" : "zh");
}

void Language::toggle()
{
    const Code target = (code == Chinese) ? English : Chinese;
    install(target);
    if (code != target) {
        return;   // install() fell back; nothing changed, so do not rebuild
    }

    QSettings settings("ChatClient", "ChatClient");
    settings.setValue("language", code == English ? "en" : "zh");
    settings.sync();

    emit changed(code);

    // Rebuild whichever top-level window is showing. There is only ever one: the login
    // window before signing in, the main window after.
    MainWidget* main = MainWidget::existingInstance();
    if (main != nullptr && main->isVisible()) {
        MainWidget::dropInstance();
        main->close();
        main->deleteLater();
        MainWidget::getInstance()->show();
        return;
    }

    // Otherwise it is one of the two sign-in windows. Rebuild the same one the user
    // was on, rather than dropping them back to the username form.
    for (QWidget* w : QApplication::topLevelWidgets()) {
        if (!w->isVisible()) {
            continue;
        }
        if (qobject_cast<LoginWidget*>(w) != nullptr) {
            w->close();                          // WA_DeleteOnClose frees it
            (new LoginWidget(nullptr))->show();
            return;
        }
        if (qobject_cast<PhoneLoginWidget*>(w) != nullptr) {
            w->close();
            (new PhoneLoginWidget(nullptr))->show();
            return;
        }
    }
}
