#ifndef LANGUAGE_H
#define LANGUAGE_H

#include <QObject>
#include <QString>

class QTranslator;

// UI language, and switching it at run time.
//
// The source language is Chinese: every user-visible string is written in Chinese and
// wrapped in tr(), and English is a translation of that. So "switch to Chinese" means
// removing the translator rather than installing a second one.
//
// ⚠️ Switching cannot be done by simply installing a translator. These widgets build
//    their text in their constructors, so an already-constructed window keeps whatever
//    strings it was born with. Qt's answer is to handle QEvent::LanguageChange in every
//    widget and re-set every string, which is roughly twenty files of retranslateUi()
//    that then has to be kept in step with the constructors forever.
//    Rebuilding the visible top-level window instead reuses machinery that already
//    exists -- the same teardown the session-expiry path uses -- and there is exactly
//    one window alive at a time. DataCenter is a separate singleton and is untouched,
//    so nothing is re-fetched and the user is not logged out.
class Language : public QObject
{
    Q_OBJECT

public:
    enum Code {
        Chinese,   // the source language; no translator installed
        English,
    };

    static Language* instance();

    Code current() const { return code; }
    // Human-readable name of the OTHER language, for a "switch to X" button.
    QString otherName() const;

    // Load the persisted choice and install the translator. Call once, from main(),
    // before any widget is constructed.
    void applySaved();

    // Persist the choice, install or remove the translator, and rebuild the window
    // that is currently showing. Does nothing when the language is unchanged.
    void toggle();

signals:
    // Emitted after the translator is in place and before the window is rebuilt, so
    // anything holding a cached string can drop it.
    void changed(Code code);

private:
    explicit Language(QObject* parent = nullptr);
    void install(Code target);

    static Language* self;

    Code code = Chinese;
    QTranslator* translator = nullptr;
};

#endif // LANGUAGE_H
