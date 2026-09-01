#ifndef NETCLIENT_H
#define NETCLIENT_H

#include <QObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QWebSocket>
#include <QProtobufSerializer>
#include <QTimer>

#include <functional>

#include "../model/data.h"

// Forward-declared rather than included, to avoid a circular include.
namespace model {
    class DataCenter;
}  // end model

namespace network {

// HTTP status classification, mirroring the gateway's GwStatus.
// * The status code and the body's `success` answer two different questions.
//   200 only means "this route ran"; whether the business succeeded is in the body.
//   And 400/401/413/503 still carry this route's response message, so errmsg reads there too.
enum class HttpStatus {
    Ok,              // 200
    BadRequest,      // 400 client bug: encoded the wrong message type
    Unauthorized,    // 401 session is gone -> return to the login screen
    NotFound,        // 404 no such route
    TooLarge,        // 413 body over 16 MiB
    Unavailable,     // 503 a service this route needs is unreachable -> retry later
    NetworkError,    // no response at all
    DecodeError,     // got a response but could not decode it
    Unknown
};

class NetClient : public QObject
{
    Q_OBJECT

public:
    // The VM's IP comes from DHCP and changes across reboots, so it is not hardcoded:
    //    environment variable first, then QSettings (editable from the login screen), then a default.
    static QString serverHost();
    static void setServerHost(const QString& host);
    static QString httpUrl();
    static QString websocketUrl();

    static constexpr int HTTP_PORT = 9000;
    static constexpr int WEBSOCKET_PORT = 9001;

    // Timeout for ordinary routes. The gateway's own read/write timeout is 30s, upstream budget 3s.
    static constexpr int TIMEOUT_NORMAL_MS = 15000;
    // file/* and speech/* get a 30s upstream budget, so the client timeout must allow for it.
    static constexpr int TIMEOUT_SLOW_MS = 40000;

public:
    NetClient(model::DataCenter* dataCenter);

    //////////////////////////////////////////////////////
    /// websocket
    //////////////////////////////////////////////////////
    void initWebsocket();
    void closeWebsocket();

    void handleWsResponse(const chat_im::NotifyMessage& notifyMessage);
    void handleWsMessage(const model::Message& message);
    void handleWsRemoveFriend(const QString& peerId);
    void handleWsAddFriendApply(const model::FriendEvent& event);
    void handleWsAddFriendProcess(const model::UserInfo& userInfo, bool agree);
    void handleWsSessionCreate(const model::ChatSessionInfo& chatSessionInfo);

    // Send the WebSocket authentication request
    void sendAuth();

    //////////////////////////////////////////////////////
    /// HTTP plumbing
    //////////////////////////////////////////////////////

    // Wraps sending a request.
    // * The credential is the header Authorization: Bearer <login_session_id>, not a body field.
    //   Request messages do carry session_id / user_id, but the gateway fills those in itself
    //   and overwrites whatever the client sent. The five public routes carry no header.
    QNetworkReply* sendHttpRequest(const QString& apiPath, const QByteArray& body,
                                   const QString& loginSessionId = QString(),
                                   int timeoutMs = TIMEOUT_NORMAL_MS);

    // Read the HTTP status code and classify it
    static HttpStatus classify(QNetworkReply* httpResp, int* rawStatus = nullptr);

    // Wraps response handling: check the status, deserialize, then check the business result.
    // * The part that matters: never discard the body just because error() != NoError.
    //   On 400/401/413/503 the body is still this route's response, and its errmsg is the
    // only thing worth showing a user. outStatus is optional -- only callers that must tell
    // a TRANSIENT failure (worth retrying) from a PERMANENT one care. Today that is upload.
    template <typename T>
    std::shared_ptr<T> handleHttpResponse(QNetworkReply* httpResp, bool* ok, QString* reason,
                                          HttpStatus* outStatus = nullptr) {
        int rawStatus = 0;
        HttpStatus status = classify(httpResp, &rawStatus);
        if (outStatus != nullptr) *outStatus = status;

        // 1. No response at all (unreachable / timed out); there is no body to decode
        if (status == HttpStatus::NetworkError) {
            *ok = false;
            *reason = QString("网络请求失败: %1").arg(httpResp->errorString());
            httpResp->deleteLater();
            return std::shared_ptr<T>();
        }

        // 2. 404 -- no such route, so the body is not a response message
        if (status == HttpStatus::NotFound) {
            *ok = false;
            *reason = "服务器上没有这个接口(404), 请检查客户端和网关的版本是否一致";
            httpResp->deleteLater();
            return std::shared_ptr<T>();
        }

        // 3. Everything else: decode the body first, then decide
        QByteArray respBody = httpResp->readAll();
        httpResp->deleteLater();

        std::shared_ptr<T> respObj = std::make_shared<T>();
        if (!respObj->deserialize(&serializer, respBody)) {
            *ok = false;
            *reason = QString("响应解析失败(HTTP %1), 收到 %2 字节").arg(rawStatus).arg(respBody.size());
            return std::shared_ptr<T>();
        }

        // 4. Session is gone. This one has to return to the login screen.
        if (status == HttpStatus::Unauthorized) {
            *ok = false;
            *reason = respObj->errmsg().isEmpty() ? QString("登录状态已失效, 请重新登录") : respObj->errmsg();
            notifySessionExpired();
            return std::shared_ptr<T>();
        }

        // 5. Any other non-200: the body decoded, so errmsg is readable
        if (status != HttpStatus::Ok) {
            *ok = false;
            QString hint;
            switch (status) {
            case HttpStatus::BadRequest:  hint = "请求格式不对(400)"; break;
            case HttpStatus::TooLarge:    hint = "内容太大, 超过 16MB 上限(413)"; break;
            case HttpStatus::Unavailable: hint = "服务暂时不可用, 请稍后重试(503)"; break;
            default:                      hint = QString("意外的状态码 %1").arg(rawStatus); break;
            }
            *reason = respObj->errmsg().isEmpty() ? hint : QString("%1: %2").arg(hint, respObj->errmsg());
            return std::shared_ptr<T>();
        }

        // 6. HTTP 200. Only now does the business result matter.
        //    * A business refusal (wrong password / already friends / no such user) is also a 200.
        if (!respObj->success()) {
            *ok = false;
            *reason = respObj->errmsg();
            return std::shared_ptr<T>();
        }

        *ok = true;
        return respObj;
    }

    //////////////////////////////////////////////////////
    /// Business calls
    //////////////////////////////////////////////////////

    void getMyself(const QString& loginSessionId);
    void getFriendList(const QString& loginSessionId);
    void getChatSessionList(const QString& loginSessionId);
    void getApplyList(const QString& loginSessionId);
    void getRecentMessageList(const QString& loginSessionId, const QString& chatSessionId, bool updateUI);
    void sendMessage(const QString& loginSessionId, const QString& chatSessionId, model::MessageType messageType,
                     const QByteArray& content, const QString& extraInfo);
    void receiveMessage(const QString& chatSessionId);
    void changeNickname(const QString& loginSessionId, const QString& nickname);
    void changeDescription(const QString& loginSessionId, const QString& desc);
    void getVerifyCode(const QString& phone);
    void changePhone(const QString& loginSessionId, const QString& phone, const QString& verifyCode);
    void changeAvatar(const QString& loginSessionId, const QByteArray& avatar);
    void deleteFriend(const QString& loginSessionId, const QString& userId);
    void addFriendApply(const QString& loginSessionId, const QString& userId);
    void acceptFriendApply(const QString& loginSessionId, const QString& eventId);
    void rejectFriendApply(const QString& loginSessionId, const QString& eventId);
    void createGroupChatSession(const QString& loginSessionId, const QString& name, const QList<QString>& userIdList);
    void getMemberList(const QString& loginSessionId, const QString& chatSessionId);
    void searchUser(const QString& loginSessionId, const QString& searchKey);
    void searchMessage(const QString& loginSessionId, const QString& chatSessionId, const QString& searchKey);
    void searchMessageByTime(const QString& loginSessionId, const QString& chatSessionId,
                             const QDateTime& begTime, const QDateTime& endTime);
    void userLogin(const QString& username, const QString& password);
    void userRegister(const QString& username, const QString& password, const QString& nickname);
    void phoneLogin(const QString& phone, const QString& verifyCode);
    void phoneRegister(const QString& phone, const QString& verifyCode);
    void logout(const QString& loginSessionId);
    void getSingleFile(const QString& loginSessionId, const QString& fileId);
    void speechConvertText(const QString& loginSessionId, const QString& fileId, const QByteArray& content);

    //////////////////////////////////////////////////////
    /// File plumbing
    //////////////////////////////////////////////////////

    // * Upload is two steps, so an oversized file is refused before the bandwidth is spent:
    //   1) prepare_upload { file_size }        -> { file_id }
    //   2) put_single_file { file_data{ file_id, ... } }
    //   3) use that file_id as an avatar_id, or inside an Image/File message
    void uploadFile(const QString& loginSessionId, const QString& fileName, const QByteArray& content,
                    std::function<void(bool ok, const QString& fileId, const QString& reason)> callback);

    // Batch file fetch. Avatars are file ids; pulling a list's worth one at a time is slow.
    void fetchMultiFile(const QString& loginSessionId, const QList<QString>& fileIdList,
                        std::function<void()> onDone);

    // Fill a batch of avatar ids into the local cache, then invoke the callback.
    // Already-cached ids are not re-requested; if none are missing the callback is synchronous.
    void resolveAvatars(const QString& loginSessionId, const QList<QString>& avatarIds,
                        std::function<void()> onDone);

private:
    // Step 2 of the upload, with retry.
    // * On retry the fileId MUST be the one prepare_upload returned -- never prepare again.
    //   That id is the upload's idempotency key, exactly as client_msg_id is for a send.
    //   Verified live: re-sending put_single_file with the same file_id returns the same file_info.
    //   Preparing again would mint a NEW id, so the server would see a second file --
    //   wasted storage, and possibly a message pointing at a half-written id.
    void putFileWithRetry(const QString& loginSessionId, const QString& fileId, const QString& fileName,
                          const QByteArray& content, int attempt,
                          std::function<void(bool ok, const QString& fileId, const QString& reason)> callback);

    // Actually POST new_message. A file message must be uploaded first to obtain a fileId.
    void postNewMessage(const QString& loginSessionId, const QString& chatSessionId, model::MessageType messageType,
                        const QByteArray& content, const QString& extraInfo,
                        const QString& fileId, const QString& clientMsgId);

    // Paged fetch. The server uses keyset cursors, not offsets.
    // * An empty page does NOT mean the end, and a full page does not mean there is more.
    void fetchFriendListPage(const QString& loginSessionId, bool hasCursor, const chat_im::ListCursor& cursor,
                             std::shared_ptr<QList<chat_im::UserInfo>> acc, std::shared_ptr<bool> partial);
    void fetchChatSessionListPage(const QString& loginSessionId, bool hasCursor, const chat_im::ListCursor& cursor,
                                  std::shared_ptr<QList<chat_im::ChatSessionInfo>> acc, std::shared_ptr<bool> partial);
    void fetchApplyListPage(const QString& loginSessionId, bool hasCursor, const chat_im::ListCursor& cursor,
                            std::shared_ptr<QList<chat_im::FriendEvent>> acc, std::shared_ptr<bool> partial);
    void fetchMemberListPage(const QString& loginSessionId, const QString& chatSessionId,
                             bool hasCursor, const chat_im::ListCursor& cursor,
                             std::shared_ptr<QList<chat_im::UserInfo>> acc, std::shared_ptr<bool> partial);

    // Tell DataCenter the session expired (defined in the .cpp to avoid a circular include)
    void notifySessionExpired();

    // WebSocket reconnect backoff
    void scheduleReconnect();
    // Re-fetch everything after a reconnect.
    // * Delivery is best-effort: an event pushed while you are offline is dropped silently
    //   and permanently. So a reconnect must pull again, never assume nothing was missed.
    void resyncAfterReconnect();

    // Page size.
    // * The two services disagree on what happens past their maximum, so one value is wrong:
    //   friend  (friends/sessions/applies/members) max 50, and going over is REFUSED with
    //     "invalid page size" -- not clamped. Sending 100 empties all four lists.
    //   message (recent/history/search)            max 100, and going over IS clamped.
    static constexpr int FRIEND_PAGE_SIZE = 50;
    static constexpr int MSG_PAGE_SIZE = 100;
    // How many recent messages to pull for a session
    static constexpr int RECENT_MSG_COUNT = 50;
    // Max put_single_file retries (transient failures only, always the same fileId)
    static constexpr int MAX_UPLOAD_RETRY = 2;

private:
    model::DataCenter* dataCenter;

    // http client
    QNetworkAccessManager httpClient;

    // websocket client
    QWebSocket websocketClient;

    // Whether the websocket has authenticated.
    // * Wait for ClientAuthRsp before treating the socket as usable -- the server answers.
    bool wsAuthenticated = false;
    bool wsClosingByUs = false;
    // These websocket signals only need connecting once; logging in again calls initWebsocket().
    bool wsSignalsConnected = false;
    // The first successful auth is not a "reconnect" -- the UI has just pulled everything.
    bool wsFirstAuthDone = false;
    int wsReconnectDelayMs = 1000;
    // Consecutive auth failures. If a freshly connected socket is evicted again at once,
    // stop reconnecting: the account most likely signed in elsewhere, and there is one per user.
    int wsConsecutiveAuthFailures = 0;
    QTimer wsReconnectTimer;

    // Serializer
    QProtobufSerializer serializer;

signals:
    // WebSocket state changed, so the UI can show "connecting / disconnected"
    void websocketStateChanged(bool connected);
};

}  // end network

#endif // NETCLIENT_H
