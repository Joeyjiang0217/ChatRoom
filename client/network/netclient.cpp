#include "netclient.h"

#include <QNetworkReply>
#include <QUuid>
#include <QSettings>
#include <QSet>

#include "../model/data.h"
#include "../model/datacenter.h"

using namespace model;

namespace network {

//////////////////////////////////////////////////////////////////////////////////
/// Server address
//////////////////////////////////////////////////////////////////////////////////

// The VM address comes from DHCP and can change across reboots, so it is not hardcoded.
//    Resolution order:
//    1) the CHAT_SERVER_HOST environment variable, for switching temporarily
//    2) then whatever QSettings holds, which the login screen can edit
//    3) and only then this compiled-in default
static const char* DEFAULT_SERVER_HOST = "192.168.1.64";

QString NetClient::serverHost()
{
    QByteArray fromEnv = qgetenv("CHAT_SERVER_HOST");
    if (!fromEnv.isEmpty()) {
        return QString::fromUtf8(fromEnv).trimmed();
    }
    QSettings settings("ChatClient", "ChatClient");
    return settings.value("serverHost", DEFAULT_SERVER_HOST).toString();
}

void NetClient::setServerHost(const QString &host)
{
    QSettings settings("ChatClient", "ChatClient");
    settings.setValue("serverHost", host.trimmed());
    settings.sync();
}

QString NetClient::httpUrl()
{
    return QString("http://%1:%2").arg(serverHost(), QString::number(HTTP_PORT));
}

QString NetClient::websocketUrl()
{
    // Note the path is "/", not "/ws"
    return QString("ws://%1:%2/").arg(serverHost(), QString::number(WEBSOCKET_PORT));
}

//////////////////////////////////////////////////////////////////////////////////

NetClient::NetClient(model::DataCenter *dataCenter)
    : dataCenter(dataCenter)
{
    wsReconnectTimer.setSingleShot(true);
    connect(&wsReconnectTimer, &QTimer::timeout, this, [=]() {
        LOG() << "websocket reconnecting...";
        websocketClient.open(QUrl(websocketUrl()));
    });
}

void NetClient::notifySessionExpired()
{
    emit dataCenter->sessionExpired();
}

/////////////////////////////////////////////////////////////////////////////////
/// Everything below is WebSocket
/////////////////////////////////////////////////////////////////////////////////

void NetClient::initWebsocket()
{
    if (!wsSignalsConnected) {
        wsSignalsConnected = true;

        connect(&websocketClient, &QWebSocket::connected, this, [=]() {
            LOG() << "websocket connected, sending authentication...";
            // Authentication must finish within 10s of connecting or the gateway reaps the socket.
            sendAuth();
        });

        connect(&websocketClient, &QWebSocket::disconnected, this, [=]() {
            LOG() << "websocket disconnected";
            wsAuthenticated = false;
            emit websocketStateChanged(false);
            if (!wsClosingByUs) {
                scheduleReconnect();
            }
        });

        connect(&websocketClient, &QWebSocket::errorOccurred, this, [=](QAbstractSocket::SocketError error) {
            LOG() << "websocket error:" << error << websocketClient.errorString();
        });

        connect(&websocketClient, &QWebSocket::textMessageReceived, this, [=](const QString& message) {
            // The server only sends binary. A text frame means the peer is not the gateway we know.
            LOG() << "websocket got an unexpected text frame, ignored:" << message.left(200);
        });

        connect(&websocketClient, &QWebSocket::binaryMessageReceived, this, [=](const QByteArray& byteArray) {
            if (!wsAuthenticated) {
                // * Handshake: the client sends exactly one message ever (ClientAuthReq); after that
                //   everything flows server -> client, so the first binary frame back is ClientAuthRsp.
                chat_im::ClientAuthRsp authRsp;
                if (!authRsp.deserialize(&serializer, byteArray)) {
                    LOG() << "[ws auth] could not decode the response";
                    return;
                }
                if (!authRsp.success()) {
                    ++wsConsecutiveAuthFailures;
                    LOG() << "[ws auth] failed, errmsg=" << authRsp.errmsg()
                          << ", consecutive failures=" << wsConsecutiveAuthFailures;
                    // On failure the gateway closes the socket: an expired session, or evicted by a newer login.
                    notifySessionExpired();
                    return;
                }
                wsAuthenticated = true;
                wsConsecutiveAuthFailures = 0;
                wsReconnectDelayMs = 1000;
                LOG() << "[ws auth] ok, userId=" << authRsp.userId();
                emit websocketStateChanged(true);

                // A reconnect must re-pull; see the comment on resyncAfterReconnect.
                // But the first connect is not a reconnect -- the UI just pulled everything itself.
                if (wsFirstAuthDone) {
                    resyncAfterReconnect();
                } else {
                    wsFirstAuthDone = true;
                }
                return;
            }

            chat_im::NotifyMessage notifyMessage;
            if (!notifyMessage.deserialize(&serializer, byteArray)) {
                LOG() << "websocket could not decode a push, length=" << byteArray.length();
                return;
            }
            handleWsResponse(notifyMessage);
        });
    }

    wsClosingByUs = false;
    websocketClient.open(QUrl(websocketUrl()));
}

void NetClient::closeWebsocket()
{
    wsClosingByUs = true;
    wsReconnectTimer.stop();
    wsAuthenticated = false;
    websocketClient.close();
    LOG() << "close websocket";
}

void NetClient::scheduleReconnect()
{
    // * A socket closing is not necessarily a network problem: the user may have signed in
    //   elsewhere. One connection per user is allowed, and a new one evicts the old.
    //   So do not loop forever if a freshly connected socket is evicted again.
    if (wsConsecutiveAuthFailures >= 3) {
        LOG() << "websocket auth failed " << wsConsecutiveAuthFailures << " times, giving up."
              << " Most likely the session expired, or this account signed in on another device.";
        return;
    }
    if (dataCenter->getLoginSessionId().isEmpty()) {
        // Not logged in, so there is nothing to reconnect for
        return;
    }
    LOG() << "websocket reconnecting in" << wsReconnectDelayMs << "ms";
    wsReconnectTimer.start(wsReconnectDelayMs);
    // Exponential backoff, capped at 30 seconds
    wsReconnectDelayMs = qMin(wsReconnectDelayMs * 2, 30000);
}

void NetClient::resyncAfterReconnect()
{
    // * Delivery is best-effort: if you are offline when an event happens, the push is
    //   dropped silently and permanently -- no queue, no retry, no ack. So re-pull on connect.
    //
    // * And two of the five event kinds have no pull counterpart at all:
    //   "you were removed as a friend" and "you were added to a group" are only observable
    //   as a row appearing or disappearing on the next fetch. A known gap in the backend.
    //   Re-pulling everything lets the lists converge to the server state on their own.
    LOG() << "websocket reconnected, resyncing (pushes are best-effort; events during the outage are gone)";
    dataCenter->getFriendListAsync();
    dataCenter->getChatSessionListAsync();
    dataCenter->getApplyListAsync();

    const QString& currentChatSessionId = dataCenter->getCurrentChatSessionId();
    if (!currentChatSessionId.isEmpty()) {
        dataCenter->getRecentMessageListAsync(currentChatSessionId, true);
    }
}

void NetClient::handleWsResponse(const chat_im::NotifyMessage &notifyMessage)
{
    using NT = chat_im::NotifyTypeGadget::NotifyType;

    switch (notifyMessage.type()) {
    case NT::CHAT_MESSAGE: {
        // A new message. The whole MessageInfo rides along so a push does not become a round trip.
        Message message;
        message.load(notifyMessage.newMessage().message());
        handleWsMessage(message);
        break;
    }
    case NT::CHAT_SESSION_CREATE: {
        ChatSessionInfo chatSessionInfo;
        chatSessionInfo.load(notifyMessage.newChatSession().chatSessionInfo());
        handleWsSessionCreate(chatSessionInfo);
        break;
    }
    case NT::FRIEND_ADD_APPLY: {
        // The applicant profile is in the push, along with the event_id needed to act on it
        FriendEvent event;
        event.eventId = notifyMessage.friendAddApply().eventId();
        event.applicant.load(notifyMessage.friendAddApply().applicant());
        event.applyTime = notifyMessage.sentAtMs();
        handleWsAddFriendApply(event);
        break;
    }
    case NT::FRIEND_ADD_PROCESS: {
        UserInfo userInfo;
        userInfo.load(notifyMessage.friendAddProcess().respondent());
        bool agree = notifyMessage.friendAddProcess().agreed();
        handleWsAddFriendProcess(userInfo, agree);
        break;
    }
    case NT::FRIEND_REMOVE: {
        // This push carries only an id, deliberately: you already hold that peer profile, and
        // fetching one to announce a relationship ended would depend on the user service being up.
        handleWsRemoveFriend(notifyMessage.friendRemove().peerId());
        break;
    }
    default:
        // NOTIFY_UNKNOWN = 0 is reserved so an unset field is never mistaken for a real event.
        // Ignore unknown types rather than crashing -- that is what the reserved zero is for.
        LOG() << "ignoring a push of unknown type, type=" << static_cast<int>(notifyMessage.type());
        break;
    }
}

void NetClient::handleWsMessage(const model::Message &message)
{
    // * The sender in a push holds only user_id.
    //   The transmit service calls set_user_id and nothing else when it builds this MessageInfo
    //   (transmit/source/transmit_service.hpp:114), and the gateway copies it into the push
    //   verbatim (gateway_policy.hpp:302), so nickname and avatar_id are empty.
    //   Read the same message back via get_recent and the profile is complete: storage hydrates it.
    //   Filling it from local data here is what stops a live message rendering as
    //   "no name + default avatar" and then looking correct after a refresh.
    Message filled = message;
    const bool senderKnown = dataCenter->completeUserInfo(filled.sender);

    // * The one case the sender really may be unknown: a group message from a non-friend
    //   in a session whose member list was never fetched. Fetch it once and later messages
    //   from that person render correctly -- once per session, not once per message.
    if (!senderKnown && dataCenter->getMemberList(filled.chatSessionId) == nullptr) {
        ChatSessionInfo* session = dataCenter->findChatSessionById(filled.chatSessionId);
        if (session != nullptr && session->isGroup) {
            LOG() << "[push] group message sender is not in local data, fetching the member list once. chatSessionId="
                  << filled.chatSessionId;
            dataCenter->getMemberListAsync(filled.chatSessionId);
        }
    }

    // Then resolve the sender avatar, or the new message wears the default one
    QList<QString> avatarIds;
    if (!filled.sender.avatarId.isEmpty()) {
        avatarIds.push_back(filled.sender.avatarId);
    }

    resolveAvatars(dataCenter->getLoginSessionId(), avatarIds, [=]() {
        Message msg = filled;
        msg.sender.avatar = dataCenter->iconForAvatar(msg.sender.avatarId, false);

        QList<Message>* messageList = dataCenter->getRecentMessageList(msg.chatSessionId);
        if (messageList == nullptr) {
            // 1. This session message list is not loaded locally yet, so pull the whole thing
            connect(dataCenter, &DataCenter::getRecentMessageListDoneNoUI, this, &NetClient::receiveMessage, Qt::UniqueConnection);
            dataCenter->getRecentMessageListAsync(msg.chatSessionId, false);
        } else {
            // 2. Already loaded, so just append
            messageList->push_back(msg);
            this->receiveMessage(msg.chatSessionId);
        }
    });
}

void NetClient::handleWsRemoveFriend(const QString &peerId)
{
    // 1. Drop the data from the DataCenter friend list
    dataCenter->removeFriend(peerId);
    // 2. Tell the UI to refresh the friend and session lists
    emit dataCenter->deleteFriendDone();
}

void NetClient::handleWsAddFriendApply(const model::FriendEvent &event)
{
    QList<QString> avatarIds;
    if (!event.applicant.avatarId.isEmpty()) {
        avatarIds.push_back(event.applicant.avatarId);
    }

    resolveAvatars(dataCenter->getLoginSessionId(), avatarIds, [=]() {
        QList<FriendEvent>* applyList = dataCenter->getApplyList();
        if (applyList == nullptr) {
            // No apply list locally yet, so just pull the whole thing
            dataCenter->getApplyListAsync();
            return;
        }
        FriendEvent e = event;
        e.applicant.avatar = dataCenter->iconForAvatar(e.applicant.avatarId, false);
        applyList->push_front(e);
        emit dataCenter->receiveFriendApplyDone();
    });
}

void NetClient::handleWsAddFriendProcess(const model::UserInfo &userInfo, bool agree)
{
    if (!agree) {
        emit dataCenter->receiveFriendProcessDone(userInfo.nickname, agree);
        return;
    }

    QList<QString> avatarIds;
    if (!userInfo.avatarId.isEmpty()) {
        avatarIds.push_back(userInfo.avatarId);
    }
    resolveAvatars(dataCenter->getLoginSessionId(), avatarIds, [=]() {
        QList<UserInfo>* friendList = dataCenter->getFriendList();
        if (friendList == nullptr) {
            dataCenter->getFriendListAsync();
        } else {
            UserInfo u = userInfo;
            u.avatar = dataCenter->iconForAvatar(u.avatarId, false);
            friendList->push_front(u);
        }
        // Accepting also creates the session, so the session list changes. The CHAT_SESSION_CREATE
        // push arrives too, but their order is not guaranteed, so pulling here as well is safest.
        dataCenter->getChatSessionListAsync();
        emit dataCenter->receiveFriendProcessDone(userInfo.nickname, agree);
    });
}

void NetClient::handleWsSessionCreate(const model::ChatSessionInfo &chatSessionInfo)
{
    QList<QString> avatarIds;
    if (!chatSessionInfo.avatarId.isEmpty()) {
        avatarIds.push_back(chatSessionInfo.avatarId);
    }

    resolveAvatars(dataCenter->getLoginSessionId(), avatarIds, [=]() {
        QList<ChatSessionInfo>* chatSessionList = dataCenter->getChatSessionList();
        if (chatSessionList == nullptr) {
            dataCenter->getChatSessionListAsync();
            return;
        }
        // Already have this session, so do not insert twice (both sides get this push)
        for (const auto& c : *chatSessionList) {
            if (c.chatSessionId == chatSessionInfo.chatSessionId) {
                return;
            }
        }
        ChatSessionInfo info = chatSessionInfo;
        info.avatar = dataCenter->iconForAvatar(info.avatarId, info.isGroup);
        chatSessionList->push_front(info);
        emit dataCenter->receiveSessionCreateDone();
    });
}

void NetClient::sendAuth()
{
    chat_im::ClientAuthReq req;
    req.setRequestId(makeRequestId());
    req.setSessionId(dataCenter->getLoginSessionId());
    QByteArray body = req.serialize(&serializer);
    websocketClient.sendBinaryMessage(body);
    LOG() << "[ws auth] requestId=" << req.requestId();
}

/////////////////////////////////////////////////////////////////////////////////
/// Everything below is HTTP
/////////////////////////////////////////////////////////////////////////////////

QNetworkReply *NetClient::sendHttpRequest(const QString &apiPath, const QByteArray &body,
                                          const QString &loginSessionId, int timeoutMs)
{
    QNetworkRequest httpReq;
    httpReq.setUrl(QUrl(httpUrl() + apiPath));
    httpReq.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-protobuf");
    if (!loginSessionId.isEmpty()) {
        httpReq.setRawHeader("Authorization", QByteArray("Bearer ") + loginSessionId.toUtf8());
    }
    // Without a timeout the UI waits forever when a service is unavailable
    httpReq.setTransferTimeout(timeoutMs);

    return httpClient.post(httpReq, body);
}

HttpStatus NetClient::classify(QNetworkReply *httpResp, int *rawStatus)
{
    QVariant attr = httpResp->attribute(QNetworkRequest::HttpStatusCodeAttribute);
    if (!attr.isValid()) {
        // Not even a status line came back -- unreachable, timed out, or refused
        if (rawStatus != nullptr) *rawStatus = 0;
        return HttpStatus::NetworkError;
    }
    int code = attr.toInt();
    if (rawStatus != nullptr) *rawStatus = code;

    switch (code) {
    case 200: return HttpStatus::Ok;
    case 400: return HttpStatus::BadRequest;
    case 401: return HttpStatus::Unauthorized;
    case 404: return HttpStatus::NotFound;
    case 413: return HttpStatus::TooLarge;
    case 503: return HttpStatus::Unavailable;
    default:  return HttpStatus::Unknown;
    }
}

//////////////////////////////////////////////////////////////////////////////////
/// Files: upload / download / avatar resolution
//////////////////////////////////////////////////////////////////////////////////

void NetClient::uploadFile(const QString &loginSessionId, const QString &fileName, const QByteArray &content,
                           std::function<void (bool, const QString &, const QString &)> callback)
{
    // * Step 1: prepare_upload. Declaring the size up front means an oversized file is refused
    //   before the bandwidth is spent, and it hands back this upload file_id.
    //
    // * That file_id is the upload idempotency key, as client_msg_id is for a send:
    //   "side effect + possibly lost response" cannot be made to disappear, so a stable id is
    //   the only way the server recognises a repeat. prepare_upload runs once per upload, and
    //   every put_single_file retry reuses that same id -- see putFileWithRetry.
    chat_im::PrepareUploadReq prepareReq;
    prepareReq.setRequestId(makeRequestId());
    prepareReq.setFileSize(content.size());
    QByteArray body = prepareReq.serialize(&serializer);
    LOG() << "[upload] prepare_upload, fileName=" << fileName << ", size=" << content.size();

    QNetworkReply* resp = sendHttpRequest("/service/file/prepare_upload", body, loginSessionId, TIMEOUT_SLOW_MS);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto prepareRsp = this->handleHttpResponse<chat_im::PrepareUploadRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[upload] prepare_upload failed, reason=" << reason;
            callback(false, QString(), reason);
            return;
        }
        // Step 2 is delegated to the retrying version; the fileId is fixed from here on
        this->putFileWithRetry(loginSessionId, prepareRsp->fileId(), fileName, content, 0, callback);
    });
}

void NetClient::putFileWithRetry(const QString &loginSessionId, const QString &fileId, const QString &fileName,
                                 const QByteArray &content, int attempt,
                                 std::function<void (bool, const QString &, const QString &)> callback)
{
    // * Step 2: put_single_file. The file_id is passed back unchanged -- same on retry.
    chat_im::FileUploadData uploadData;
    uploadData.setFileId(fileId);
    uploadData.setFileName(fileName);
    uploadData.setFileSize(content.size());
    uploadData.setFileContent(content);

    chat_im::PutSingleFileReq putReq;
    // A fresh request_id each time: it is a correlation id for logs, not an idempotency key.
    // What makes the server recognise "the same upload" is the file_id.
    putReq.setRequestId(makeRequestId());
    putReq.setFileData(uploadData);
    QByteArray putBody = putReq.serialize(&serializer);

    QNetworkReply* putResp = sendHttpRequest("/service/file/put_single_file", putBody,
                                             loginSessionId, TIMEOUT_SLOW_MS);
    connect(putResp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        HttpStatus status = HttpStatus::Unknown;
        auto putRsp = this->handleHttpResponse<chat_im::PutSingleFileRsp>(putResp, &ok, &reason, &status);
        if (ok) {
            // The file_id the server returns in file_info is the authoritative one
            QString finalFileId = putRsp->fileInfo().fileId();
            if (finalFileId.isEmpty()) {
                finalFileId = fileId;
            }
            LOG() << "[upload] ok, fileId=" << finalFileId << (attempt > 0 ? " (after retry)" : "");
            // Cache it, so we do not immediately download what we just uploaded
            dataCenter->cacheFile(finalFileId, content);
            callback(true, finalFileId, QString());
            return;
        }

        // Retry only TRANSIENT failures: service unavailable, or no response at all.
        // 400 (bad encoding) / 401 (session gone) / 413 (too large) answer the same however often.
        const bool transient = (status == HttpStatus::Unavailable || status == HttpStatus::NetworkError);
        if (transient && attempt < MAX_UPLOAD_RETRY) {
            const int delayMs = 500 * (1 << attempt);   // 500ms, 1s
            LOG() << "[upload] put_single_file failed transiently, retrying in " << delayMs << "ms with the same fileId"
                  << " (attempt " << (attempt + 1) << "). fileId=" << fileId << ", reason=" << reason;
            QTimer::singleShot(delayMs, this, [=]() {
                this->putFileWithRetry(loginSessionId, fileId, fileName, content, attempt + 1, callback);
            });
            return;
        }

        LOG() << "[upload] put_single_file failed, fileId=" << fileId << ", reason=" << reason;
        callback(false, QString(), reason);
    });
}

void NetClient::fetchMultiFile(const QString &loginSessionId, const QList<QString> &fileIdList,
                               std::function<void ()> onDone)
{
    if (fileIdList.isEmpty()) {
        onDone();
        return;
    }

    chat_im::GetMultiFileReq req;
    req.setRequestId(makeRequestId());
    req.setFileIdList(fileIdList);
    QByteArray body = req.serialize(&serializer);
    LOG() << "[batch files] requesting " << fileIdList.size() << " files";

    QNetworkReply* resp = sendHttpRequest("/service/file/get_multi_file", body, loginSessionId, TIMEOUT_SLOW_MS);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::GetMultiFileRsp>(resp, &ok, &reason);
        if (!ok) {
            // Failing to fetch avatars must not block the list -- fall back to the default avatar.
            LOG() << "[batch files] failed, falling back to default avatars. reason=" << reason;
            onDone();
            return;
        }
        const auto& fileMap = pbResp->fileData();
        for (auto it = fileMap.begin(); it != fileMap.end(); ++it) {
            dataCenter->cacheFile(it.key(), it.value().fileContent());
        }
        LOG() << "[batch files] ok, got " << fileMap.size();
        onDone();
    });
}

void NetClient::resolveAvatars(const QString &loginSessionId, const QList<QString> &avatarIds,
                               std::function<void ()> onDone)
{
    // Deduplicate, drop empties, drop what is already cached
    QSet<QString> todo;
    for (const QString& id : avatarIds) {
        if (id.isEmpty() || dataCenter->hasFile(id)) {
            continue;
        }
        todo.insert(id);
    }
    if (todo.isEmpty()) {
        onDone();
        return;
    }
    fetchMultiFile(loginSessionId, QList<QString>(todo.begin(), todo.end()), onDone);
}

//////////////////////////////////////////////////////////////////////////////////
/// User
//////////////////////////////////////////////////////////////////////////////////

void NetClient::getMyself(const QString &loginSessionId)
{
    chat_im::GetUserInfoReq req;
    req.setRequestId(makeRequestId());
    QByteArray body = req.serialize(&serializer);
    LOG() << "[get self] sending request, requestId=" << req.requestId();

    QNetworkReply* httpResp = sendHttpRequest("/service/user/get_user_info", body, loginSessionId);

    connect(httpResp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto resp = this->handleHttpResponse<chat_im::GetUserInfoRsp>(httpResp, &ok, &reason);
        if (!ok) {
            LOG() << "[get self] failed, reason=" << reason;
            return;
        }

        QList<QString> avatarIds;
        if (!resp->userInfo().avatarId().isEmpty()) {
            avatarIds.push_back(resp->userInfo().avatarId());
        }
        this->resolveAvatars(loginSessionId, avatarIds, [=]() {
            dataCenter->resetMyself(resp);
            emit dataCenter->getMyselfDone();
            LOG() << "[get self] done";
        });
    });
}

void NetClient::changeNickname(const QString &loginSessionId, const QString &nickname)
{
    chat_im::SetUserNicknameReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setNickname(nickname);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[set nickname] sending request, nickname=" << nickname;

    QNetworkReply* resp = sendHttpRequest("/service/user/set_nickname", body, loginSessionId);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::SetUserNicknameRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[set nickname] failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("修改昵称失败: ") + reason);
            return;
        }
        (void)pbResp;
        dataCenter->resetNickname(nickname);
        emit dataCenter->changeNicknameDone();
        LOG() << "[set nickname] done";
    });
}

void NetClient::changeDescription(const QString &loginSessionId, const QString &desc)
{
    chat_im::SetUserDescriptionReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setDescription(desc);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[set description] sending request, desc=" << desc;

    QNetworkReply* resp = sendHttpRequest("/service/user/set_description", body, loginSessionId);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::SetUserDescriptionRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[set description] failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("修改签名失败: ") + reason);
            return;
        }
        (void)pbResp;
        dataCenter->resetDescription(desc);
        emit dataCenter->changeDescriptionDone();
        LOG() << "[set description] done";
    });
}

void NetClient::getVerifyCode(const QString &phone)
{
    // A public route, so no Authorization header.
    // * This route really does send an SMS, so it must never be retried automatically.
    chat_im::PhoneVerifyCodeReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setPhone(phone);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[sms code] sending request, phone=" << phone;

    QNetworkReply* resp = sendHttpRequest("/service/user/get_phone_verify_code", body);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::PhoneVerifyCodeRsp>(resp, &ok, &reason);
        if (!ok) {
            // SMS depends on a third-party provider. Unconfigured or down, it answers "unavailable"
            // rather than "your code is wrong" -- the two are deliberately distinguishable.
            LOG() << "[sms code] failed, reason=" << reason;
            emit dataCenter->getVerifyCodeFailed(reason);
            return;
        }
        (void)pbResp;
        // * PhoneVerifyCodeRsp no longer carries a verify_code_id, so phone_login /
        //   phone_register / set_phone take just the phone number and the code itself.
        emit dataCenter->getVerifyCodeDone();
        LOG() << "[sms code] done";
    });
}

void NetClient::changePhone(const QString &loginSessionId, const QString &phone, const QString &verifyCode)
{
    chat_im::SetUserPhoneNumberReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setPhone(phone);
    pbReq.setVerifyCode(verifyCode);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[set phone] sending request, phone=" << phone;

    QNetworkReply* resp = sendHttpRequest("/service/user/set_phone", body, loginSessionId);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::SetUserPhoneNumberRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[set phone] failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("修改手机号失败: ") + reason);
            return;
        }
        (void)pbResp;
        dataCenter->resetPhone(phone);
        emit dataCenter->changePhoneDone();
        LOG() << "[set phone] done";
    });
}

void NetClient::changeAvatar(const QString &loginSessionId, const QByteArray &avatar)
{
    // * set_avatar takes an avatar_id (a file id), not image bytes.
    //   So the image is uploaded as an ordinary file first, and the resulting id is set.
    uploadFile(loginSessionId, "avatar.png", avatar, [=](bool ok, const QString& fileId, const QString& reason) {
        if (!ok) {
            LOG() << "[set avatar] upload failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("修改头像失败: ") + reason);
            return;
        }

        chat_im::SetUserAvatarReq pbReq;
        pbReq.setRequestId(makeRequestId());
        pbReq.setAvatarId(fileId);
        QByteArray body = pbReq.serialize(&serializer);

        QNetworkReply* resp = this->sendHttpRequest("/service/user/set_avatar", body, loginSessionId);
        connect(resp, &QNetworkReply::finished, this, [=]() {
            bool ok2 = false;
            QString reason2;
            auto pbResp = this->handleHttpResponse<chat_im::SetUserAvatarRsp>(resp, &ok2, &reason2);
            if (!ok2) {
                LOG() << "[set avatar] set_avatar failed, reason=" << reason2;
                emit dataCenter->operationFailed(tr("修改头像失败: ") + reason2);
                return;
            }
            (void)pbResp;
            dataCenter->resetAvatar(fileId, avatar);
            emit dataCenter->changeAvatarDone();
            LOG() << "[set avatar] done, avatarId=" << fileId;
        });
    });
}

void NetClient::logout(const QString &loginSessionId)
{
    if (loginSessionId.isEmpty()) {
        return;
    }
    chat_im::LogoutReq pbReq;
    pbReq.setRequestId(makeRequestId());
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[logout] sending request";

    QNetworkReply* resp = sendHttpRequest("/service/user/logout", body, loginSessionId);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::LogoutRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[logout] failed (local logout proceeds anyway), reason=" << reason;
        } else {
            (void)pbResp;
            LOG() << "[logout] done";
        }
        emit dataCenter->logoutDone();
    });
}

//////////////////////////////////////////////////////////////////////////////////
/// Login / registration
//////////////////////////////////////////////////////////////////////////////////

void NetClient::userLogin(const QString &username, const QString &password)
{
    chat_im::UserLoginReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setUsername(username);
    pbReq.setPassword(password);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[username login] sending request, username=" << username;

    QNetworkReply* resp = sendHttpRequest("/service/user/username_login", body);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::UserLoginRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[username login] failed, reason=" << reason;
            emit dataCenter->userLoginDone(false, reason);
            return;
        }
        // * A successful login invalidates this account previous session. That is by design:
        //   it stops a revoked session sitting on a socket receiving another device messages,
        //   and it is why there is no "already signed in elsewhere" error to handle.
        dataCenter->resetLoginSessionId(pbResp->loginSessionId());
        emit dataCenter->userLoginDone(true, "");
        LOG() << "[username login] ok";
    });
}

void NetClient::userRegister(const QString &username, const QString &password, const QString &nickname)
{
    chat_im::UserRegisterReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setUsername(username);
    pbReq.setPassword(password);
    // Registration now takes a nickname; fall back to the username when it is blank.
    pbReq.setNickname(nickname.isEmpty() ? username : nickname);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[username register] sending request, username=" << username;

    QNetworkReply* resp = sendHttpRequest("/service/user/username_register", body);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::UserRegisterRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[username register] failed, reason=" << reason;
            emit dataCenter->userRegisterDone(false, reason);
            return;
        }
        (void)pbResp;
        emit dataCenter->userRegisterDone(true, "");
        LOG() << "[username register] ok";
    });
}

void NetClient::phoneLogin(const QString &phone, const QString &verifyCode)
{
    chat_im::PhoneLoginReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setPhone(phone);
    pbReq.setVerifyCode(verifyCode);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[phone login] sending request, phone=" << phone;

    QNetworkReply* resp = sendHttpRequest("/service/user/phone_login", body);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::PhoneLoginRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[phone login] failed, reason=" << reason;
            emit dataCenter->phoneLoginDone(false, reason);
            return;
        }
        dataCenter->resetLoginSessionId(pbResp->loginSessionId());
        emit dataCenter->phoneLoginDone(true, "");
        LOG() << "[phone login] ok";
    });
}

void NetClient::phoneRegister(const QString &phone, const QString &verifyCode)
{
    chat_im::PhoneRegisterReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setPhone(phone);
    pbReq.setVerifyCode(verifyCode);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[phone register] sending request, phone=" << phone;

    QNetworkReply* resp = sendHttpRequest("/service/user/phone_register", body);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::PhoneRegisterRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[phone register] failed, reason=" << reason;
            emit dataCenter->phoneRegisterDone(false, reason);
            return;
        }
        (void)pbResp;
        emit dataCenter->phoneRegisterDone(true, "");
        LOG() << "[phone register] ok";
    });
}

//////////////////////////////////////////////////////////////////////////////////
/// Friends / sessions  (all paged)
//////////////////////////////////////////////////////////////////////////////////

void NetClient::getFriendList(const QString &loginSessionId)
{
    auto acc = std::make_shared<QList<chat_im::UserInfo>>();
    auto partial = std::make_shared<bool>(false);
    fetchFriendListPage(loginSessionId, false, chat_im::ListCursor(), acc, partial);
}

void NetClient::fetchFriendListPage(const QString &loginSessionId, bool hasCursor, const chat_im::ListCursor &cursor,
                                    std::shared_ptr<QList<chat_im::UserInfo> > acc, std::shared_ptr<bool> partial)
{
    chat_im::GetFriendListReq req;
    req.setRequestId(makeRequestId());
    req.setSize(FRIEND_PAGE_SIZE);
    if (hasCursor) {
        req.setCursor(cursor);
    }
    QByteArray body = req.serialize(&serializer);
    LOG() << "[friend list] requesting a page, accumulated " << acc->size();

    QNetworkReply* httpResp = sendHttpRequest("/service/friend/get_friend_list", body, loginSessionId);
    connect(httpResp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto resp = this->handleHttpResponse<chat_im::GetFriendListRsp>(httpResp, &ok, &reason);
        if (!ok) {
            LOG() << "[friend list] failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("获取好友列表失败: ") + reason);
            return;
        }

        for (const auto& f : resp->friendList()) {
            acc->push_back(f);
        }
        if (resp->partial()) {
            *partial = true;
        }

        // * An empty page does NOT mean the end, and a full page does not mean there is more.
        if (resp->hasNextCursor()) {
            this->fetchFriendListPage(loginSessionId, true, resp->nextCursor(), acc, partial);
            return;
        }

        // All pages are in; now resolve the avatars
        QList<QString> avatarIds;
        for (const auto& f : *acc) {
            avatarIds.push_back(f.avatarId());
        }
        this->resolveAvatars(loginSessionId, avatarIds, [=]() {
            dataCenter->resetFriendList(*acc, *partial);
            emit dataCenter->getFriendListDone();
            if (*partial) {
                // partial means "the ids arrived, but the decorations could not be fetched".
                // Render them anyway, but say something is missing -- do not discard the page as an error.
                emit dataCenter->partialData(tr("好友列表加载不完整, 部分资料暂时取不到"));
            }
            LOG() << "[friend list] done, " << acc->size() << " friends, partial=" << *partial;
        });
    });
}

void NetClient::getChatSessionList(const QString &loginSessionId)
{
    auto acc = std::make_shared<QList<chat_im::ChatSessionInfo>>();
    auto partial = std::make_shared<bool>(false);
    fetchChatSessionListPage(loginSessionId, false, chat_im::ListCursor(), acc, partial);
}

void NetClient::fetchChatSessionListPage(const QString &loginSessionId, bool hasCursor, const chat_im::ListCursor &cursor,
                                         std::shared_ptr<QList<chat_im::ChatSessionInfo> > acc, std::shared_ptr<bool> partial)
{
    chat_im::GetChatSessionListReq req;
    req.setRequestId(makeRequestId());
    req.setSize(FRIEND_PAGE_SIZE);
    if (hasCursor) {
        req.setCursor(cursor);
    }
    QByteArray body = req.serialize(&serializer);
    LOG() << "[session list] requesting a page, accumulated " << acc->size();

    QNetworkReply* httpResp = sendHttpRequest("/service/friend/get_chat_session_list", body, loginSessionId);
    connect(httpResp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto resp = this->handleHttpResponse<chat_im::GetChatSessionListRsp>(httpResp, &ok, &reason);
        if (!ok) {
            LOG() << "[session list] failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("获取会话列表失败: ") + reason);
            return;
        }

        for (const auto& c : resp->chatSessionInfoList()) {
            acc->push_back(c);
        }
        if (resp->partial()) {
            *partial = true;
        }

        if (resp->hasNextCursor()) {
            this->fetchChatSessionListPage(loginSessionId, true, resp->nextCursor(), acc, partial);
            return;
        }

        // Session avatars and the last message sender avatar, resolved together
        QList<QString> avatarIds;
        for (const auto& c : *acc) {
            avatarIds.push_back(c.avatarId());
            if (c.hasLastMessage()) {
                avatarIds.push_back(c.lastMessage().sender().avatarId());
            }
        }
        this->resolveAvatars(loginSessionId, avatarIds, [=]() {
            dataCenter->resetChatSessionList(*acc, *partial);
            emit dataCenter->getChatSessionListDone();
            if (*partial) {
                // * partial also disambiguates something otherwise ambiguous: a session with no
                //   "last message" is either genuinely empty, or the backend could not fetch the preview.
                //   Only partial tells them apart, so a client that ignores it renders a busy
                //   conversation as "no messages yet" during an outage.
                emit dataCenter->partialData(tr("会话列表加载不完整, 部分消息预览暂时取不到"));
            }
            LOG() << "[session list] done, " << acc->size() << " sessions, partial=" << *partial;
        });
    });
}

void NetClient::getApplyList(const QString &loginSessionId)
{
    auto acc = std::make_shared<QList<chat_im::FriendEvent>>();
    auto partial = std::make_shared<bool>(false);
    fetchApplyListPage(loginSessionId, false, chat_im::ListCursor(), acc, partial);
}

void NetClient::fetchApplyListPage(const QString &loginSessionId, bool hasCursor, const chat_im::ListCursor &cursor,
                                   std::shared_ptr<QList<chat_im::FriendEvent> > acc, std::shared_ptr<bool> partial)
{
    chat_im::GetPendingFriendEventListReq req;
    req.setRequestId(makeRequestId());
    req.setSize(FRIEND_PAGE_SIZE);
    if (hasCursor) {
        req.setCursor(cursor);
    }
    QByteArray body = req.serialize(&serializer);
    LOG() << "[pending applies] requesting a page, accumulated " << acc->size();

    QNetworkReply* httpResp = sendHttpRequest("/service/friend/get_pending_friend_events", body, loginSessionId);
    connect(httpResp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto resp = this->handleHttpResponse<chat_im::GetPendingFriendEventListRsp>(httpResp, &ok, &reason);
        if (!ok) {
            LOG() << "[pending applies] failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("获取好友申请列表失败: ") + reason);
            return;
        }

        for (const auto& e : resp->events()) {
            acc->push_back(e);
        }
        if (resp->partial()) {
            *partial = true;
        }

        if (resp->hasNextCursor()) {
            this->fetchApplyListPage(loginSessionId, true, resp->nextCursor(), acc, partial);
            return;
        }

        QList<QString> avatarIds;
        for (const auto& e : *acc) {
            avatarIds.push_back(e.applicant().avatarId());
        }
        this->resolveAvatars(loginSessionId, avatarIds, [=]() {
            dataCenter->resetApplyList(*acc, *partial);
            emit dataCenter->getApplyListDone();
            LOG() << "[pending applies] done, " << acc->size() << " events";
        });
    });
}

void NetClient::getMemberList(const QString &loginSessionId, const QString &chatSessionId)
{
    auto acc = std::make_shared<QList<chat_im::UserInfo>>();
    auto partial = std::make_shared<bool>(false);
    fetchMemberListPage(loginSessionId, chatSessionId, false, chat_im::ListCursor(), acc, partial);
}

void NetClient::fetchMemberListPage(const QString &loginSessionId, const QString &chatSessionId,
                                    bool hasCursor, const chat_im::ListCursor &cursor,
                                    std::shared_ptr<QList<chat_im::UserInfo> > acc, std::shared_ptr<bool> partial)
{
    chat_im::GetChatSessionMemberReq req;
    req.setRequestId(makeRequestId());
    req.setChatSessionId(chatSessionId);
    req.setSize(FRIEND_PAGE_SIZE);
    if (hasCursor) {
        req.setCursor(cursor);
    }
    QByteArray body = req.serialize(&serializer);
    LOG() << "[session members] requesting a page, chatSessionId=" << chatSessionId;

    QNetworkReply* httpResp = sendHttpRequest("/service/friend/get_chat_session_member", body, loginSessionId);
    connect(httpResp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto resp = this->handleHttpResponse<chat_im::GetChatSessionMemberRsp>(httpResp, &ok, &reason);
        if (!ok) {
            LOG() << "[session members] failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("获取会话成员失败: ") + reason);
            return;
        }

        for (const auto& m : resp->memberInfoList()) {
            acc->push_back(m);
        }
        if (resp->partial()) {
            *partial = true;
        }

        if (resp->hasNextCursor()) {
            this->fetchMemberListPage(loginSessionId, chatSessionId, true, resp->nextCursor(), acc, partial);
            return;
        }

        QList<QString> avatarIds;
        for (const auto& m : *acc) {
            avatarIds.push_back(m.avatarId());
        }
        this->resolveAvatars(loginSessionId, avatarIds, [=]() {
            dataCenter->resetMemberList(chatSessionId, *acc);
            emit dataCenter->getMemberListDone(chatSessionId);
            LOG() << "[session members] done, " << acc->size() << " members";
        });
    });
}

void NetClient::createGroupChatSession(const QString &loginSessionId, const QString& name, const QList<QString> &userIdList)
{
    chat_im::ChatSessionCreateReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setName(name);
    pbReq.setMemberIdList(userIdList);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[create group] sending request, name=" << name << ", members=" << userIdList;

    QNetworkReply* resp = sendHttpRequest("/service/friend/create_chat_session", body, loginSessionId);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::ChatSessionCreateRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[create group] failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("创建群聊失败: ") + reason);
            return;
        }
        (void)pbResp;
        // The session also arrives via the CHAT_SESSION_CREATE push, but delivery is best-effort:
        // if the socket is down at that instant it is gone for good, so pull it here too.
        dataCenter->getChatSessionListAsync();
        emit dataCenter->createGroupChatSessionDone();
        LOG() << "[create group] done";
    });
}

void NetClient::deleteFriend(const QString &loginSessionId, const QString &userId)
{
    chat_im::FriendRemoveReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setPeerId(userId);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[remove friend] sending request, peerId=" << userId;

    QNetworkReply* resp = sendHttpRequest("/service/friend/remove_friend", body, loginSessionId);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::FriendRemoveRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[remove friend] failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("删除好友失败: ") + reason);
            return;
        }
        (void)pbResp;
        dataCenter->removeFriend(userId);
        emit dataCenter->deleteFriendDone();
        LOG() << "[remove friend] done";
    });
}

void NetClient::addFriendApply(const QString &loginSessionId, const QString &userId)
{
    chat_im::FriendAddReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setRespondentId(userId);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[add friend] sending request, respondentId=" << userId;

    QNetworkReply* resp = sendHttpRequest("/service/friend/add_friend_apply", body, loginSessionId);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::FriendAddRsp>(resp, &ok, &reason);
        if (!ok) {
            // "Already friends" / "no such user" also land here (HTTP 200 + success = false).
            // They are normal outcomes, not error states, so just show the user the errmsg.
            LOG() << "[add friend] failed, reason=" << reason;
            emit dataCenter->addFriendApplyFailed(reason);
            return;
        }
        (void)pbResp;
        emit dataCenter->addFriendApplyDone();
        LOG() << "[add friend] done, eventId=" << pbResp->eventId();
    });
}

void NetClient::acceptFriendApply(const QString &loginSessionId, const QString &eventId)
{
    // * Friend requests are settled by event_id, not by the applicant userId.
    // * event_id makes this route idempotent: resending it reports what the request was
    //   ACTUALLY settled to, not what this call asked for. So a retry after a timeout is
    //   safe and truthful -- a refusal in between gives agreed = false, not a false accept.
    chat_im::FriendAddProcessReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setEventId(eventId);
    pbReq.setAgree(true);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[accept apply] sending request, eventId=" << eventId;

    QNetworkReply* resp = sendHttpRequest("/service/friend/add_friend_process", body, loginSessionId);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::FriendAddProcessRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[accept apply] failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("同意好友申请失败: ") + reason);
            return;
        }

        FriendEvent removed = dataCenter->removeFromApplyList(eventId);

        if (!pbResp->agreed()) {
            // Idempotent answer: this request had in fact already been settled as a refusal
            LOG() << "[accept apply] this request had already been settled as a refusal";
            emit dataCenter->rejectFriendApplyDone();
            return;
        }

        // Accepting atomically makes the two users friends AND creates the single session
        // between them; the response carries the new chat_session_id.
        QList<UserInfo>* friendList = dataCenter->getFriendList();
        if (friendList != nullptr && !removed.applicant.userId.isEmpty()) {
            friendList->push_front(removed.applicant);
        } else {
            dataCenter->getFriendListAsync();
        }
        dataCenter->getChatSessionListAsync();

        emit dataCenter->acceptFriendApplyDone();
        LOG() << "[accept apply] done, chatSessionId=" << pbResp->chatSessionId();
    });
}

void NetClient::rejectFriendApply(const QString &loginSessionId, const QString &eventId)
{
    chat_im::FriendAddProcessReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setEventId(eventId);
    pbReq.setAgree(false);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[reject apply] sending request, eventId=" << eventId;

    QNetworkReply* resp = sendHttpRequest("/service/friend/add_friend_process", body, loginSessionId);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::FriendAddProcessRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[reject apply] failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("拒绝好友申请失败: ") + reason);
            return;
        }
        (void)pbResp;
        dataCenter->removeFromApplyList(eventId);
        emit dataCenter->rejectFriendApplyDone();
        LOG() << "[reject apply] done";
    });
}

void NetClient::searchUser(const QString &loginSessionId, const QString &searchKey)
{
    chat_im::FriendSearchReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setKeyword(searchKey);
    pbReq.setSize(FRIEND_PAGE_SIZE);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[search user] sending request, keyword=" << searchKey;

    QNetworkReply* resp = sendHttpRequest("/service/friend/search_friend", body, loginSessionId);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::FriendSearchRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[search user] failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("搜索用户失败: ") + reason);
            return;
        }

        // * Search does not filter out people who are already friends -- it annotates them,
        //   which is why searching a friend nickname finds them.
        const auto hits = pbResp->hits();
        QList<QString> avatarIds;
        for (const auto& h : hits) {
            avatarIds.push_back(h.user().avatarId());
        }
        this->resolveAvatars(loginSessionId, avatarIds, [=]() {
            dataCenter->resetSearchUserResult(hits);
            emit dataCenter->searchUserDone();
            LOG() << "[search user] done, " << hits.size() << " hits";
        });
    });
}

//////////////////////////////////////////////////////////////////////////////////
/// Messages
//////////////////////////////////////////////////////////////////////////////////

void NetClient::getRecentMessageList(const QString &loginSessionId, const QString &chatSessionId, bool updateUI)
{
    chat_im::GetRecentMsgReq req;
    req.setRequestId(makeRequestId());
    req.setChatSessionId(chatSessionId);
    req.setCount(RECENT_MSG_COUNT);
    QByteArray body = req.serialize(&serializer);
    LOG() << "[recent msgs] sending request, chatSessionId=" << chatSessionId;

    QNetworkReply* resp = sendHttpRequest("/service/message_storage/get_recent", body, loginSessionId);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::GetRecentMsgRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[recent msgs] failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("获取消息失败: ") + reason);
            return;
        }

        // The server returns oldest-first, so the client can append without reversing
        const auto msgList = pbResp->msgList();
        QList<QString> avatarIds;
        for (const auto& m : msgList) {
            avatarIds.push_back(m.sender().avatarId());
        }
        this->resolveAvatars(loginSessionId, avatarIds, [=]() {
            dataCenter->resetRecentMessageList(chatSessionId, msgList);
            if (updateUI) {
                emit dataCenter->getRecentMessageListDone(chatSessionId);
            } else {
                emit dataCenter->getRecentMessageListDoneNoUI(chatSessionId);
            }
            LOG() << "[recent msgs] done, " << msgList.size() << " messages";
        });
    });
}

void NetClient::sendMessage(const QString &loginSessionId, const QString &chatSessionId, MessageType messageType,
                            const QByteArray &content, const QString &extraInfo)
{
    // * client_msg_id is the one field a client genuinely must get right.
    //   Sending has a side effect (it mints a message id and publishes to a queue), and a
    //   side effect plus a lost response is the one case a distributed system cannot erase:
    //   you cannot tell "not sent" from "sent, but I did not hear back". So generate it once,
    //   when the user hits send, and reuse it on every resend -- a fresh id is a new message.
    const QString clientMsgId = makeRequestId();

    if (messageType == TEXT_TYPE) {
        postNewMessage(loginSessionId, chatSessionId, messageType, content, extraInfo, QString(), clientMsgId);
        return;
    }

    // * Image / file / speech messages carry only a file_id, never the bytes themselves.
    //   So the file must be uploaded first (two steps) before the message can be sent.
    QString fileName = extraInfo;
    if (fileName.isEmpty()) {
        fileName = (messageType == IMAGE_TYPE) ? "image.png"
                 : (messageType == SPEECH_TYPE) ? "speech.pcm" : "file.bin";
    }

    uploadFile(loginSessionId, fileName, content, [=](bool ok, const QString& fileId, const QString& reason) {
        if (!ok) {
            LOG() << "[send msg] file upload failed, message not sent. reason=" << reason;
            emit dataCenter->operationFailed(tr("文件上传失败, 消息没有发出去: ") + reason);
            return;
        }
        this->postNewMessage(loginSessionId, chatSessionId, messageType, content, extraInfo, fileId, clientMsgId);
    });
}

void NetClient::postNewMessage(const QString &loginSessionId, const QString &chatSessionId, MessageType messageType,
                               const QByteArray &content, const QString &extraInfo,
                               const QString &fileId, const QString &clientMsgId)
{
    chat_im::NewMessageReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setChatSessionId(chatSessionId);
    pbReq.setClientMsgId(clientMsgId);

    // * MessageContent is a pure oneof, so only the matching branch is set.
    //   message_id / timestamp / sender are server-set; the client must not touch them.
    chat_im::MessageContent messageContent;
    switch (messageType) {
    case TEXT_TYPE: {
        chat_im::TextMessage textMessage;
        textMessage.setContent(QString::fromUtf8(content));
        messageContent.setText(textMessage);
        break;
    }
    case IMAGE_TYPE: {
        chat_im::ImageMessage imageMessage;
        imageMessage.setFileId(fileId);
        messageContent.setImage(imageMessage);
        break;
    }
    case FILE_TYPE: {
        chat_im::FileMessage fileMessage;
        fileMessage.setFileId(fileId);
        fileMessage.setFileName(extraInfo);
        fileMessage.setFileSize(content.size());
        messageContent.setFile(fileMessage);
        break;
    }
    case SPEECH_TYPE: {
        chat_im::SpeechMessage speechMessage;
        speechMessage.setFileId(fileId);
        messageContent.setSpeech(speechMessage);
        break;
    }
    default:
        LOG() << "unknown message type, messageType=" << messageType;
        return;
    }
    pbReq.setContent(messageContent);

    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[send msg] sending request, chatSessionId=" << chatSessionId
          << ", messageType=" << messageType << ", clientMsgId=" << clientMsgId;

    // The gateway never retries this route internally, for the same reason
    QNetworkReply* resp = sendHttpRequest("/service/message_transmit/new_message", body, loginSessionId);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        // * Asymmetric type names: the request is NewMessageReq, the response GetTransmitTargetRsp.
        auto pbResp = this->handleHttpResponse<chat_im::GetTransmitTargetRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[send msg] failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("消息发送失败: ") + reason);
            return;
        }

        // * The sender gets no push for their own message -- the gateway drops you from the
        //   recipient list. So a sent message is rendered from this response, not from the socket.
        Message message;
        message.load(pbResp->message());
        // The bytes are already local, so reuse them rather than re-downloading what we just sent
        message.content = content;
        if (messageType == FILE_TYPE) {
            message.fileName = extraInfo;
        }
        // The sender is us, so use the local profile (its avatar is already loaded).
        // * The new_message response has the same incomplete sender as the push does,
        //   so the server sender cannot be used directly here.
        UserInfo* myself = dataCenter->getMyself();
        if (myself != nullptr) {
            message.sender = *myself;
        } else {
            // Edge case where our own profile has not loaded yet; still avoid a blank name
            dataCenter->completeUserInfo(message.sender);
        }

        emit dataCenter->sendMessageDone(message);
        LOG() << "[send msg] done, messageId=" << message.messageId;
    });
}

void NetClient::receiveMessage(const QString &chatSessionId)
{
    // Is this message session the one the user currently has open?
    // Yes: show it in the message area, and update the session list preview
    // No: update the preview and the unread count only
    if (chatSessionId == dataCenter->getCurrentChatSessionId()) {
        QList<Message>* list = dataCenter->getRecentMessageList(chatSessionId);
        if (list != nullptr && !list->isEmpty()) {
            emit dataCenter->receiveMessageDone(list->back());
        }
    } else {
        dataCenter->addUnread(chatSessionId);
    }
    emit dataCenter->updateLastMessage(chatSessionId);
}

void NetClient::searchMessage(const QString &loginSessionId, const QString &chatSessionId, const QString &searchKey)
{
    chat_im::MsgSearchReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setChatSessionId(chatSessionId);
    pbReq.setSearchKey(searchKey);
    pbReq.setCount(MSG_PAGE_SIZE);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[search history] sending request, key=" << searchKey;

    QNetworkReply* resp = sendHttpRequest("/service/message_storage/search_history", body, loginSessionId);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::MsgSearchRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[search history] failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("搜索历史消息失败: ") + reason);
            return;
        }

        const auto msgList = pbResp->msgList();
        QList<QString> avatarIds;
        for (const auto& m : msgList) {
            avatarIds.push_back(m.sender().avatarId());
        }
        this->resolveAvatars(loginSessionId, avatarIds, [=]() {
            dataCenter->resetSearchMessageResult(msgList);
            emit dataCenter->searchMessageDone();
            LOG() << "[search history] done, " << msgList.size() << " messages";
        });
    });
}

void NetClient::searchMessageByTime(const QString &loginSessionId, const QString &chatSessionId,
                                    const QDateTime &begTime, const QDateTime &endTime)
{
    chat_im::GetHistoryMsgReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setChatSessionId(chatSessionId);
    // * Milliseconds, not seconds -- seconds would silently match nothing.
    pbReq.setStartTime(begTime.toMSecsSinceEpoch());
    pbReq.setOverTime(endTime.toMSecsSinceEpoch());
    pbReq.setCount(MSG_PAGE_SIZE);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[history by time] sending request, " << begTime << " ~ " << endTime;

    QNetworkReply* resp = sendHttpRequest("/service/message_storage/get_history", body, loginSessionId);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::GetHistoryMsgRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[history by time] failed, reason=" << reason;
            emit dataCenter->operationFailed(tr("查询历史消息失败: ") + reason);
            return;
        }

        const auto msgList = pbResp->msgList();
        QList<QString> avatarIds;
        for (const auto& m : msgList) {
            avatarIds.push_back(m.sender().avatarId());
        }
        this->resolveAvatars(loginSessionId, avatarIds, [=]() {
            dataCenter->resetSearchMessageResult(msgList);
            emit dataCenter->searchMessageDone();
            LOG() << "[history by time] done, " << msgList.size() << " messages";
        });
    });
}

//////////////////////////////////////////////////////////////////////////////////
/// File download / speech to text
//////////////////////////////////////////////////////////////////////////////////

void NetClient::getSingleFile(const QString &loginSessionId, const QString &fileId)
{
    if (fileId.isEmpty()) {
        return;
    }
    // Already cached, so skip the round trip
    if (dataCenter->hasFile(fileId)) {
        emit dataCenter->getSingleFileDone(fileId, dataCenter->getFile(fileId));
        return;
    }

    chat_im::GetSingleFileReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setFileId(fileId);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[get file] sending request, fileId=" << fileId;

    QNetworkReply* resp = sendHttpRequest("/service/file/get_single_file", body, loginSessionId, TIMEOUT_SLOW_MS);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::GetSingleFileRsp>(resp, &ok, &reason);
        if (!ok) {
            LOG() << "[get file] failed, fileId=" << fileId << ", reason=" << reason;
            return;
        }
        QByteArray fileContent = pbResp->fileData().fileContent();
        dataCenter->cacheFile(fileId, fileContent);
        emit dataCenter->getSingleFileDone(fileId, fileContent);
        LOG() << "[get file] done, fileId=" << fileId << ", " << fileContent.size() << " bytes";
    });
}

void NetClient::speechConvertText(const QString &loginSessionId, const QString &fileId, const QByteArray &content)
{
    // A speech message from the server has only a fileId, so fetch the audio first
    if (content.isEmpty()) {
        if (dataCenter->hasFile(fileId)) {
            speechConvertText(loginSessionId, fileId, dataCenter->getFile(fileId));
            return;
        }
        connect(dataCenter, &DataCenter::getSingleFileDone, this,
                [=](const QString& doneFileId, const QByteArray& fileContent) {
            if (doneFileId != fileId) {
                return;
            }
            this->speechConvertText(loginSessionId, fileId, fileContent);
        }, Qt::SingleShotConnection);
        getSingleFile(loginSessionId, fileId);
        return;
    }

    chat_im::SpeechRecognitionReq pbReq;
    pbReq.setRequestId(makeRequestId());
    pbReq.setSpeechContent(content);
    // * Speech messages are always 16 kHz / mono / Int16 raw PCM.
    //   The rate is a fixed convention rather than whatever the device records at:
    //   SpeechMessage carries only a file_id and no sample rate, so a client receiving
    //   someone else audio cannot learn it. Recording code resamples to match.
    pbReq.setFormat(chat_im::AudioFormatGadget::AudioFormat::AUDIO_PCM);
    pbReq.setSampleRate(16000);
    pbReq.setLanguage(chat_im::LanguageGadget::Language::LANG_MANDARIN);
    QByteArray body = pbReq.serialize(&serializer);
    LOG() << "[speech to text] sending request, fileId=" << fileId << ", " << content.size() << " bytes";

    QNetworkReply* resp = sendHttpRequest("/service/speech/recognition", body, loginSessionId, TIMEOUT_SLOW_MS);
    connect(resp, &QNetworkReply::finished, this, [=]() {
        bool ok = false;
        QString reason;
        auto pbResp = this->handleHttpResponse<chat_im::SpeechRecognitionRsp>(resp, &ok, &reason);
        if (!ok) {
            // * Speech is the service most likely to be absent from a deployment (vendor credential).
            //   Then this route answers 503 and the other 29 keep working -- designed, not hidden.
            LOG() << "[speech to text] failed, reason=" << reason;
            emit dataCenter->speechConvertTextFailed(fileId, reason);
            return;
        }
        // Cache it, so clicking the same clip again costs no backend call and no vendor quota
        dataCenter->cacheSpeechText(fileId, pbResp->recognitionResult());
        emit dataCenter->speechConvertTextDone(fileId, pbResp->recognitionResult());
        LOG() << "[speech to text] done: " << pbResp->recognitionResult();
    });
}

}  // end network
