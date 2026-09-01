// A console program that drives the real gateway end to end.
//
// It exists because the interesting parts of this client are not visual: the bearer
// session, keyset paging, the push socket and its resync, and the fact that a live
// push carries a less complete message than the same message read back. All of that
// is easier to see, and to verify, without a window in the way.
//
//   chat_demo <host> <username> <password> [chat_session_id] [text]
//
// With a session id and some text it also sends one message, which is the path that
// has a side effect and therefore the one worth exercising deliberately.
//
// QApplication rather than QCoreApplication: UserInfo carries a QIcon, and QPixmap
// refuses to decode without a GUI application object. No window is ever shown.

#include <QApplication>
#include <QCommandLineParser>
#include <QDebug>
#include <QTimer>

#include "model/datacenter.h"
#include "network/netclient.h"

using model::DataCenter;

int main(int argc, char **argv)
{
    QApplication app(argc, argv);

    const QStringList args = app.arguments();
    if (args.size() < 4) {
        qInfo().noquote()
            << "usage: chat_demo <host> <username> <password> [chat_session_id] [text]\n"
               "  host is just the address, e.g. 192.168.1.64 -- the ports are fixed\n"
               "  at 9000 (HTTP) and 9001 (WebSocket).";
        return 2;
    }
    const QString host = args.at(1);
    const QString username = args.at(2);
    const QString password = args.at(3);
    const QString chatSessionId = args.size() > 4 ? args.at(4) : QString();
    const QString text = args.size() > 5 ? args.at(5) : QString();

    network::NetClient::setServerHost(host);
    qInfo().noquote() << "gateway:" << network::NetClient::httpUrl()
                      << "and" << network::NetClient::websocketUrl();

    DataCenter *dc = DataCenter::getInstance();

    QObject::connect(dc, &DataCenter::userLoginDone, [&](bool ok, const QString &reason) {
        if (!ok) {
            qWarning().noquote() << "login failed:" << reason;
            QCoreApplication::exit(1);
            return;
        }
        qInfo().noquote() << "login ok";

        // The push socket only becomes usable after ClientAuthRsp. NetClient logs that
        // transition ("[ws auth] ok, userId=..."), which is enough to watch here.
        dc->initWebsocket();

        dc->getMyselfAsync();
        dc->getFriendListAsync();
        dc->getChatSessionListAsync();
    });

    QObject::connect(dc, &DataCenter::getMyselfDone, [dc]() {
        const model::UserInfo *me = dc->getMyself();
        qInfo().noquote() << "me:" << me->userId << me->nickname;
    });

    QObject::connect(dc, &DataCenter::getFriendListDone, [dc]() {
        const auto *list = dc->getFriendList();
        qInfo().noquote() << "friends:" << (list ? list->size() : 0);
        if (list) {
            for (const auto &f : *list) {
                qInfo().noquote() << "   " << f.userId << f.nickname;
            }
        }
    });

    QObject::connect(dc, &DataCenter::getChatSessionListDone, [dc, chatSessionId, text]() {
        const auto *list = dc->getChatSessionList();
        qInfo().noquote() << "sessions:" << (list ? list->size() : 0);
        if (list) {
            for (const auto &c : *list) {
                qInfo().noquote() << "   " << c.chatSessionId
                                  << (c.isGroup ? "[group]" : "[direct]") << c.chatSessionName
                                  << (c.hasLastMessage ? "" : "(no preview)");
            }
        }
        if (!chatSessionId.isEmpty() && !text.isEmpty()) {
            qInfo().noquote() << "sending to" << chatSessionId;
            dc->sendTextMessageAsync(chatSessionId, text);
        }
    });

    // The sender gets no push for their own message, so this signal -- fed by the
    // new_message response -- is the only place a sent message shows up.
    QObject::connect(dc, &DataCenter::sendMessageDone, [](const model::Message &m) {
        qInfo().noquote() << "sent:" << m.messageId << m.time;
    });

    QObject::connect(dc, &DataCenter::receiveMessageDone, [](const model::Message &m) {
        qInfo().noquote() << "received:" << m.sender.nickname << ":" << m.content;
    });

    QObject::connect(dc, &DataCenter::partialData, [](const QString &reason) {
        qWarning().noquote() << "partial:" << reason;
    });
    QObject::connect(dc, &DataCenter::operationFailed, [](const QString &reason) {
        qWarning().noquote() << "failed:" << reason;
    });
    QObject::connect(dc, &DataCenter::sessionExpired, []() {
        qWarning().noquote() << "session expired";
        QCoreApplication::exit(1);
    });

    dc->userLoginAsync(username, password);

    // Stay up for a while so pushes have somewhere to arrive.
    QTimer::singleShot(60000, []() {
        qInfo().noquote() << "done";
        QCoreApplication::quit();
    });
    return app.exec();
}
