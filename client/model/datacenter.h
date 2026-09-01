#ifndef DATACENTER_H
#define DATACENTER_H

#include <QWidget>
#include "data.h"

#include "../network/netclient.h"

namespace model {

class DataCenter : public QObject
{
    Q_OBJECT

public:
    static DataCenter* getInstance();
    ~DataCenter();

private:
    DataCenter();
    static DataCenter* instance;

    // Everything DataCenter owns

    // The login session id for this client.
    // * This is the only credential. It is not a JWT and carries no readable claims --
    QString loginSessionId = "";

    // the current user profile
    UserInfo* myself = nullptr;

    // friend list
    QList<UserInfo>* friendList = nullptr;

    // session list
    QList<ChatSessionInfo>* chatSessionList = nullptr;
    // which session is currently selected
    QString currentChatSessionId = "";
    // members per session (mainly for groups). key: chatSessionId, value: member list
    QHash<QString, QList<UserInfo>>* memberList = nullptr;

    // Pending friend requests.
    // * FriendEvent rather than UserInfo, because settling one needs the event_id.
    QList<FriendEvent>* applyList = nullptr;

    // recent messages per session. key: chatSessionId, value: message list
    QHash<QString, QList<Message>>* recentMessages = nullptr;

    // unread count per session. key: chatSessionId, value: count
    QHash<QString, int>* unreadMessageCount = nullptr;

    // user search results
    QList<SearchHit>* searchUserResult = nullptr;

    // history search results
    QList<Message>* searchMessageResult = nullptr;

    // Speech-to-text cache. key: the voice fileId, value: the recognised text.
    // * The backend speech service does not cache results (it only caches the vendor
    //   access token), so every call to /service/speech/recognition really does spend one
    //   unit of a finite daily quota -- the server code says exactly that.
    //   Re-converting the same clip has no reason to cost twice, so it is cached here and
    //   written to ChatClient.json, which means it survives a restart.
    QHash<QString, QString>* speechTextCache = nullptr;

    // File cache. key: fileId, value: bytes.
    // * Avatars and image/file/voice messages only ever carry a file id, so the content
    //   has to be fetched separately. Without this cache every list refresh re-downloads.
    QHash<QString, QByteArray>* fileCache = nullptr;

    // DataCenter owns the NetClient instance.
    network::NetClient netClient;

public:
    // Create the data file
    void initDataFile();
    // Save data to the file
    void saveDataFile();
    // Load data from the file into memory
    void loadDataFile();
    // Clear the unread count
    void clearUnread(const QString& chatSessionId);
    // Increment the unread count
    void addUnread(const QString& chatSessionId);
    // Read the unread count
    int getUnread(const QString& chatSessionId);

    // The current login session id
    const QString& getLoginSessionId() const {
        return loginSessionId;
    }

    // Initialise the websocket held by netclient.
    void initWebsocket();
    void closeWebsocket();

    //////////////////////////////////////////////////////
    /// File cache
    //////////////////////////////////////////////////////
    bool hasFile(const QString& fileId) const;
    QByteArray getFile(const QString& fileId) const;
    void cacheFile(const QString& fileId, const QByteArray& content);
    // Icon for an avatarId; the default avatar when it is not cached.
    QIcon iconForAvatar(const QString& avatarId, bool isGroup) const;

    //////////////////////////////////////////////////////
    /// Speech-to-text cache
    //////////////////////////////////////////////////////
    bool hasSpeechText(const QString& fileId) const;
    QString getSpeechText(const QString& fileId) const;
    void cacheSpeechText(const QString& fileId, const QString& text);

    //////////////////////////////////////////////////////
    /// Core operations
    //////////////////////////////////////////////////////

    // Fetch the current user profile. Asynchronous: it only sends the request.
    void getMyselfAsync();
    UserInfo* getMyself();
    void resetMyself(std::shared_ptr<chat_im::GetUserInfoRsp> resp);

    // Fetch the friend list
    void getFriendListAsync();
    QList<UserInfo>* getFriendList();
    void resetFriendList(const QList<chat_im::UserInfo>& friendListPB, bool partial);

    // Fetch the session list
    void getChatSessionListAsync();
    QList<ChatSessionInfo>* getChatSessionList();
    void resetChatSessionList(const QList<chat_im::ChatSessionInfo>& chatSessionListPB, bool partial);

    // Fetch pending friend requests
    void getApplyListAsync();
    QList<FriendEvent>* getApplyList();
    void resetApplyList(const QList<chat_im::FriendEvent>& eventListPB, bool partial);

    // Fetch recent messages
    void getRecentMessageListAsync(const QString& chatSessionId, bool updateUI);
    QList<Message>* getRecentMessageList(const QString& chatSessionId);
    void resetRecentMessageList(const QString& chatSessionId, const QList<chat_im::MessageInfo>& msgList);

    // Send a message
    void sendTextMessageAsync(const QString& chatSessionId, const QString& content);
    void sendImageMessageAsync(const QString& chatSessionId, const QByteArray& content);
    void sendFileMessageAsync(const QString& chatSessionId, const QString& fileName, const QByteArray& content);
    void sendSpeechMessageAsync(const QString& chatSessionid, const QByteArray& content);

    // Change the nickname
    void changeNicknameAsync(const QString& nickname);
    void resetNickname(const QString& nickname);

    // Change the signature
    void changeDescriptionAsync(const QString& desc);
    void resetDescription(const QString& desc);

    // Request an SMS verification code.
    // * No verify_code_id any more: the follow-up calls take the phone and the code only.
    void getVerifyCodeAsync(const QString& phone);

    // Change the bound phone number
    void changePhoneAsync(const QString& phone, const QString& verifyCode);
    void resetPhone(const QString& phone);

    // Change the avatar
    void changeAvatarAsync(const QByteArray& imageBytes);
    void resetAvatar(const QString& avatarId, const QByteArray& avatar);

    // Remove a friend
    void deleteFriendAsync(const QString& userId);
    void removeFriend(const QString& userId);

    // Send a friend request
    void addFriendApplyAsync(const QString& userId);

    // Settle a friend request. * Takes an eventId, not the applicant userId.
    void acceptFriendApplyAsync(const QString& eventId);
    void rejectFriendApplyAsync(const QString& eventId);
    FriendEvent removeFromApplyList(const QString& eventId);

    // Create a group chat
    void createGroupChatSessionAsync(const QString& name, const QList<QString>& userIdList);

    // Fetch a session member list
    void getMemberListAsync(const QString& chatSessionId);
    QList<UserInfo>* getMemberList(const QString& chatSessionId);
    void resetMemberList(const QString& chatSessionId, const QList<chat_im::UserInfo>& memberList);

    // Search for users
    void searchUserAsync(const QString& searchKey);
    QList<SearchHit>* getSearchUserResult();
    void resetSearchUserResult(const QList<chat_im::SearchHit>& hits);

    // Search message history
    void searchMessageAsync(const QString& searchKey);
    void searchMessageByTimeAsync(const QDateTime& begTime, const QDateTime& endTime);
    QList<Message>* getSearchMessageResult();
    void resetSearchMessageResult(const QList<chat_im::MessageInfo>& msgList);

    // Login and registration
    void userLoginAsync(const QString& username, const QString& password);
    void resetLoginSessionId(const QString& loginSessionId);
    void userRegisterAsync(const QString& username, const QString& password, const QString& nickname);
    void phoneLoginAsync(const QString& phone, const QString& verifyCode);
    void phoneRegisterAsync(const QString& phone, const QString& verifyCode);
    // Log out. The server revokes the session and drops the websocket on its next sweep.
    void logoutAsync();
    // Local cleanup, no network call. Also used when the session expires.
    void clearLoginState();

    // Fetch a single file
    void getSingleFileAsync(const QString& fileId);

    // Speech to text
    void speechConvertTextAsync(const QString& fileId, const QByteArray& content);


    //////////////////////////////////////////////////////////////////
    /// Helpers
    //////////////////////////////////////////////////////////////////

    // Find a session by session id
    ChatSessionInfo* findChatSessionById(const QString& chatSessionId);
    // Find a session by peer user id
    ChatSessionInfo* findChatSessionByUserId(const QString& userId);
    // Move a session to the head of the list
    void topChatSessionInfo(const ChatSessionInfo& chatSessionInfo);
    // Find a friend by user id
    UserInfo* findFriendById(const QString& userId);

    // * Complete a UserInfo that holds only a userId, from what is known locally.
    //   The MessageInfo the transmit service emits fills in user_id and nothing else
    //   (transmit/source/transmit_service.hpp:114), and the gateway copies that message
    //   into the websocket push verbatim. So history read via get_recent has a complete
    //   sender while a live push has a blank name and a default avatar.
    //   Resolution order here: self -> friend list -> session members -> pending requests,
    //   filling only empty fields and never overwriting one the server sent.
    //   Returns false when the person is not known locally, so the caller can decide
    //   whether to fetch that session member list.
    bool completeUserInfo(UserInfo& user);

    // Get / set the currently selected session
    void setCurrentChatSessionId(const QString& chatSessionId);
    const QString& getCurrentChatSessionId();

    // Append a message to DataCenter
    void addMessage(const Message& message);

signals:
    // Signals
    void getMyselfDone();
    void getFriendListDone();
    void getChatSessionListDone();
    void getApplyListDone();
    void getRecentMessageListDone(const QString& chatSessionId);
    void getRecentMessageListDoneNoUI(const QString& chatSessionId);
    // * Unlike the reference client, this carries the message the server acknowledged:
    //   the sender gets no push for their own message, so new_message is the only source.
    void sendMessageDone(const model::Message& message);
    void updateLastMessage(const QString& chatSessionId);
    void receiveMessageDone(const model::Message& lastMessage);
    void changeNicknameDone();
    void changeDescriptionDone();
    void getVerifyCodeDone();
    void getVerifyCodeFailed(const QString& reason);
    void changePhoneDone();
    void changeAvatarDone();
    void deleteFriendDone();
    void clearCurrentSession();
    void addFriendApplyDone();
    void addFriendApplyFailed(const QString& reason);
    void receiveFriendApplyDone();
    void acceptFriendApplyDone();
    void rejectFriendApplyDone();
    void receiveFriendProcessDone(const QString& nickname, bool agree);
    void createGroupChatSessionDone();
    void receiveSessionCreateDone();
    void getMemberListDone(const QString& chatSessionId);
    void searchUserDone();
    void searchMessageDone();
    void userLoginDone(bool ok, const QString& reason);
    void userRegisterDone(bool ok, const QString& reason);
    void phoneLoginDone(bool ok, const QString& reason);
    void phoneRegisterDone(bool ok, const QString& reason);
    void logoutDone();
    void getSingleFileDone(const QString& fileId, const QByteArray& fileContent);
    void speechConvertTextDone(const QString& fileId, const QString& text);
    void speechConvertTextFailed(const QString& fileId, const QString& reason);

    // Session expired (HTTP 401 / websocket auth failure). Return to the login screen.
    void sessionExpired();
    // An operation failed and the user needs to be told
    void operationFailed(const QString& reason);
    // The list loaded but is incomplete (partial). Render it, but say something is missing.
    void partialData(const QString& reason);
};

}  // end namespace

#endif // DATACENTER_H
