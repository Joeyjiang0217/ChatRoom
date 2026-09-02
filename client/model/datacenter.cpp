#include "datacenter.h"
#include <QStandardPaths>
#include <QFile>
#include <QDir>
#include <QJsonObject>
#include <QJsonDocument>

namespace model {

DataCenter* DataCenter::instance = nullptr;

DataCenter *DataCenter::getInstance()
{
    if (instance == nullptr) {
        instance = new DataCenter();
    }
    return instance;
}

DataCenter::~DataCenter()
{
    // Release every member.
    // Deleting a nullptr is explicitly legal in C++ and has no effect.
    delete myself;
    delete friendList;
    delete chatSessionList;
    delete memberList;
    delete applyList;
    delete recentMessages;
    delete unreadMessageCount;
    delete searchUserResult;
    delete searchMessageResult;
    delete fileCache;
    delete speechTextCache;
}

DataCenter::DataCenter() : netClient(this)
{
    // Only the hash members are instantiated here; the QList members stay null on purpose,
    // so that nullptr can mean "not loaded yet".
    recentMessages = new QHash<QString, QList<Message>>();
    memberList = new QHash<QString, QList<UserInfo>>();
    unreadMessageCount = new QHash<QString, int>();
    fileCache = new QHash<QString, QByteArray>();
    speechTextCache = new QHash<QString, QString>();

    // Load persisted data
    loadDataFile();
}

void DataCenter::initDataFile()
{
    // Build the file path; the data lives under appData
    QString basePath = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QString filePath = basePath + "/ChatClient.json";
    LOG() << "filePath=" << filePath;

    QDir dir;
    if (!dir.exists(basePath)) {
        dir.mkpath(basePath);
    }

    QFile file(filePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        LOG() << "could not open the file:" << file.errorString();
        return;
    }
    QString data = "{\n\n}";
    file.write(data.toUtf8());
    file.close();
}

void DataCenter::saveDataFile()
{
    QString filePath = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/ChatClient.json";

    QFile file(filePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        LOG() << "could not open the file:" << file.errorString();
        return;
    }

    QJsonObject jsonObj;
    jsonObj["loginSessionId"] = loginSessionId;

    QJsonObject jsonUnread;
    for (auto it = unreadMessageCount->begin(); it != unreadMessageCount->end(); ++it) {
        jsonUnread[it.key()] = it.value();
    }
    jsonObj["unread"] = jsonUnread;

    // The speech-to-text cache is persisted too, so a restart costs no vendor calls
    QJsonObject jsonSpeech;
    for (auto it = speechTextCache->begin(); it != speechTextCache->end(); ++it) {
        jsonSpeech[it.key()] = it.value();
    }
    jsonObj["speechText"] = jsonSpeech;

    QJsonDocument jsonDoc(jsonObj);
    QString s = jsonDoc.toJson();
    file.write(s.toUtf8());

    file.close();
}

// Called when DataCenter is constructed
void DataCenter::loadDataFile()
{
    QString filePath = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/ChatClient.json";

    QFileInfo fileInfo(filePath);
    if (!fileInfo.exists()) {
        initDataFile();
    }

    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        LOG() << "could not open the file:" << file.errorString();
        return;
    }

    QJsonDocument jsonDoc = QJsonDocument::fromJson(file.readAll());
    if (jsonDoc.isNull()) {
        LOG() << "could not parse the JSON file: malformed";
        file.close();
        return;
    }

    QJsonObject jsonObj = jsonDoc.object();
    this->loginSessionId = jsonObj["loginSessionId"].toString();
    LOG() << "loginSessionId=" << (this->loginSessionId.isEmpty() ? "(none)" : "(stored)");

    this->unreadMessageCount->clear();
    QJsonObject jsonUnread = jsonObj["unread"].toObject();
    for (auto it = jsonUnread.begin(); it != jsonUnread.end(); ++it) {
        this->unreadMessageCount->insert(it.key(), it.value().toInt());
    }

    this->speechTextCache->clear();
    QJsonObject jsonSpeech = jsonObj["speechText"].toObject();
    for (auto it = jsonSpeech.begin(); it != jsonSpeech.end(); ++it) {
        this->speechTextCache->insert(it.key(), it.value().toString());
    }
    LOG() << "speech-to-text cache: " << this->speechTextCache->size() << " entries";

    file.close();
}

void DataCenter::clearUnread(const QString &chatSessionId)
{
    (*unreadMessageCount)[chatSessionId] = 0;
    saveDataFile();
}

void DataCenter::addUnread(const QString &chatSessionId)
{
    ++(*unreadMessageCount)[chatSessionId];
    saveDataFile();
}

int DataCenter::getUnread(const QString &chatSessionId)
{
    return (*unreadMessageCount)[chatSessionId];
}

void DataCenter::initWebsocket()
{
    netClient.initWebsocket();
}

void DataCenter::closeWebsocket()
{
    netClient.closeWebsocket();
}

//////////////////////////////////////////////////////
/// File cache
//////////////////////////////////////////////////////

bool DataCenter::hasFile(const QString &fileId) const
{
    return !fileId.isEmpty() && fileCache->contains(fileId);
}

QByteArray DataCenter::getFile(const QString &fileId) const
{
    return fileCache->value(fileId);
}

void DataCenter::cacheFile(const QString &fileId, const QByteArray &content)
{
    if (fileId.isEmpty()) {
        return;
    }
    fileCache->insert(fileId, content);
}

bool DataCenter::hasSpeechText(const QString &fileId) const
{
    return !fileId.isEmpty() && speechTextCache->contains(fileId);
}

QString DataCenter::getSpeechText(const QString &fileId) const
{
    return speechTextCache->value(fileId);
}

void DataCenter::cacheSpeechText(const QString &fileId, const QString &text)
{
    if (fileId.isEmpty() || text.isEmpty()) {
        return;
    }
    speechTextCache->insert(fileId, text);
    saveDataFile();   // Persist immediately, so a hard kill does not waste a vendor call
}

QIcon DataCenter::iconForAvatar(const QString &avatarId, bool isGroup) const
{
    if (hasFile(avatarId)) {
        QByteArray bytes = getFile(avatarId);
        if (!bytes.isEmpty()) {
            return makeIcon(bytes);
        }
    }
    return isGroup ? defaultGroupAvatar() : defaultAvatar();
}

//////////////////////////////////////////////////////
/// Own profile
//////////////////////////////////////////////////////

void DataCenter::getMyselfAsync()
{
    // DataCenter only handles DATA; the network work goes through NetClient
    netClient.getMyself(loginSessionId);
}

UserInfo *DataCenter::getMyself()
{
    return myself;
}

void DataCenter::resetMyself(std::shared_ptr<chat_im::GetUserInfoRsp> resp)
{
    if (myself == nullptr) {
        myself = new UserInfo();
    }
    myself->load(resp->userInfo());
    myself->avatar = iconForAvatar(myself->avatarId, false);
}

//////////////////////////////////////////////////////
/// Friend list
//////////////////////////////////////////////////////

void DataCenter::getFriendListAsync()
{
    netClient.getFriendList(loginSessionId);
}

QList<UserInfo> *DataCenter::getFriendList()
{
    return friendList;
}

void DataCenter::resetFriendList(const QList<chat_im::UserInfo> &friendListPB, bool partial)
{
    (void)partial;   // partial is surfaced by NetClient as its own signal; render normally here
    if (friendList == nullptr) {
        friendList = new QList<UserInfo>();
    }
    friendList->clear();

    for (const auto& f : friendListPB) {
        UserInfo userInfo;
        userInfo.load(f);
        userInfo.avatar = iconForAvatar(userInfo.avatarId, false);
        friendList->push_back(userInfo);
    }
}

//////////////////////////////////////////////////////
/// Session list
//////////////////////////////////////////////////////

void DataCenter::getChatSessionListAsync()
{
    netClient.getChatSessionList(loginSessionId);
}

QList<ChatSessionInfo> *DataCenter::getChatSessionList()
{
    return chatSessionList;
}

void DataCenter::resetChatSessionList(const QList<chat_im::ChatSessionInfo> &chatSessionListPB, bool partial)
{
    (void)partial;
    if (chatSessionList == nullptr) {
        chatSessionList = new QList<ChatSessionInfo>();
    }
    chatSessionList->clear();

    for (const auto& c : chatSessionListPB) {
        ChatSessionInfo chatSessionInfo;
        chatSessionInfo.load(c);
        chatSessionInfo.avatar = iconForAvatar(chatSessionInfo.avatarId, chatSessionInfo.isGroup);
        chatSessionInfo.lastMessage.sender.avatar =
            iconForAvatar(chatSessionInfo.lastMessage.sender.avatarId, false);
        chatSessionList->push_back(chatSessionInfo);
    }
}

//////////////////////////////////////////////////////
/// Pending friend requests
//////////////////////////////////////////////////////

void DataCenter::getApplyListAsync()
{
    netClient.getApplyList(loginSessionId);
}

QList<FriendEvent> *DataCenter::getApplyList()
{
    return applyList;
}

void DataCenter::resetApplyList(const QList<chat_im::FriendEvent> &eventListPB, bool partial)
{
    (void)partial;
    if (applyList == nullptr) {
        applyList = new QList<FriendEvent>();
    }
    applyList->clear();

    for (const auto& e : eventListPB) {
        FriendEvent event;
        event.load(e);
        event.applicant.avatar = iconForAvatar(event.applicant.avatarId, false);
        applyList->push_back(event);
    }
}

FriendEvent DataCenter::removeFromApplyList(const QString &eventId)
{
    if (applyList == nullptr) {
        return FriendEvent();
    }

    for (auto it = applyList->begin(); it != applyList->end(); ++it) {
        if (it->eventId == eventId) {
            FriendEvent toDelete = *it;
            applyList->erase(it);
            return toDelete;
        }
    }
    return FriendEvent();
}

//////////////////////////////////////////////////////
/// Messages
//////////////////////////////////////////////////////

void DataCenter::getRecentMessageListAsync(const QString &chatSessionId, bool updateUI)
{
    netClient.getRecentMessageList(loginSessionId, chatSessionId, updateUI);
}

QList<Message> *DataCenter::getRecentMessageList(const QString &chatSessionId)
{
    if (!recentMessages->contains(chatSessionId)) {
        return nullptr;
    }
    return &(*recentMessages)[chatSessionId];
}

void DataCenter::resetRecentMessageList(const QString &chatSessionId, const QList<chat_im::MessageInfo> &msgList)
{
    // Must be a reference, otherwise the hash contents are not modified
    QList<Message>& messageList = (*recentMessages)[chatSessionId];
    messageList.clear();

    // The server returns oldest-first, so insert in order
    for (const auto& m : msgList) {
        Message message;
        message.load(m);
        message.sender.avatar = iconForAvatar(message.sender.avatarId, false);
        messageList.push_back(message);
    }
}

void DataCenter::sendTextMessageAsync(const QString &chatSessionId, const QString &content)
{
    netClient.sendMessage(loginSessionId, chatSessionId, MessageType::TEXT_TYPE, content.toUtf8(), "");
}

void DataCenter::sendImageMessageAsync(const QString &chatSessionId, const QByteArray &content)
{
    netClient.sendMessage(loginSessionId, chatSessionId, MessageType::IMAGE_TYPE, content, "");
}

void DataCenter::sendFileMessageAsync(const QString &chatSessionId, const QString &fileName, const QByteArray &content)
{
    netClient.sendMessage(loginSessionId, chatSessionId, MessageType::FILE_TYPE, content, fileName);
}

void DataCenter::sendSpeechMessageAsync(const QString &chatSessionid, const QByteArray &content)
{
    netClient.sendMessage(loginSessionId, chatSessionid, MessageType::SPEECH_TYPE, content, "");
}

//////////////////////////////////////////////////////
/// Profile changes
//////////////////////////////////////////////////////

void DataCenter::changeNicknameAsync(const QString &nickname)
{
    netClient.changeNickname(loginSessionId, nickname);
}

void DataCenter::resetNickname(const QString &nickname)
{
    if (myself == nullptr) {
        return;
    }
    myself->nickname = nickname;
}

void DataCenter::changeDescriptionAsync(const QString &desc)
{
    netClient.changeDescription(loginSessionId, desc);
}

void DataCenter::resetDescription(const QString &desc)
{
    if (myself == nullptr) {
        return;
    }
    myself->description = desc;
}

void DataCenter::getVerifyCodeAsync(const QString &phone)
{
    // No loginSessionId needed -- there is no session yet during a phone login
    netClient.getVerifyCode(phone);
}

void DataCenter::changePhoneAsync(const QString &phone, const QString &verifyCode)
{
    netClient.changePhone(loginSessionId, phone, verifyCode);
}

void DataCenter::resetPhone(const QString &phone)
{
    if (myself == nullptr) {
        return;
    }
    myself->phone = phone;
}

void DataCenter::changeAvatarAsync(const QByteArray &imageBytes)
{
    netClient.changeAvatar(loginSessionId, imageBytes);
}

void DataCenter::resetAvatar(const QString& avatarId, const QByteArray &avatar)
{
    cacheFile(avatarId, avatar);
    if (myself == nullptr) {
        return;
    }
    myself->avatarId = avatarId;
    myself->avatar = makeIcon(avatar);
}

//////////////////////////////////////////////////////
/// Friend relationships
//////////////////////////////////////////////////////

void DataCenter::deleteFriendAsync(const QString &userId)
{
    netClient.deleteFriend(loginSessionId, userId);
}

void DataCenter::removeFriend(const QString &userId)
{
    if (friendList == nullptr) {
        return;
    }
    friendList->removeIf([=](const UserInfo& userInfo) {
        return userInfo.userId == userId;
    });

    // * Removing a friend KEEPS the session here: the history stays readable and only the
    //   relationship ends. So the session is not deleted; the UI is only asked to refresh
    if (chatSessionList == nullptr) {
        return;
    }
    for (const auto& info : *chatSessionList) {
        if (!info.isGroup && info.userId == userId && info.chatSessionId == this->currentChatSessionId) {
            emit this->clearCurrentSession();
            break;
        }
    }
}

void DataCenter::addFriendApplyAsync(const QString &userId)
{
    netClient.addFriendApply(loginSessionId, userId);
}

void DataCenter::acceptFriendApplyAsync(const QString &eventId)
{
    netClient.acceptFriendApply(loginSessionId, eventId);
}

void DataCenter::rejectFriendApplyAsync(const QString &eventId)
{
    netClient.rejectFriendApply(loginSessionId, eventId);
}

void DataCenter::createGroupChatSessionAsync(const QString& name, const QList<QString> &userIdList)
{
    netClient.createGroupChatSession(loginSessionId, name, userIdList);
}

//////////////////////////////////////////////////////
/// Session members
//////////////////////////////////////////////////////

void DataCenter::getMemberListAsync(const QString &chatSessionId)
{
    netClient.getMemberList(loginSessionId, chatSessionId);
}

QList<UserInfo> *DataCenter::getMemberList(const QString& chatSessionId)
{
    if (!this->memberList->contains(chatSessionId)) {
        return nullptr;
    }
    return &(*this->memberList)[chatSessionId];
}

void DataCenter::resetMemberList(const QString &chatSessionId, const QList<chat_im::UserInfo> &memberList)
{
    QList<UserInfo>& currentMemberList = (*this->memberList)[chatSessionId];
    currentMemberList.clear();

    for (const auto& m : memberList) {
        UserInfo userInfo;
        userInfo.load(m);
        userInfo.avatar = iconForAvatar(userInfo.avatarId, false);
        currentMemberList.push_back(userInfo);
    }
}

//////////////////////////////////////////////////////
/// Search
//////////////////////////////////////////////////////

void DataCenter::searchUserAsync(const QString &searchKey)
{
    netClient.searchUser(loginSessionId, searchKey);
}

QList<SearchHit> *DataCenter::getSearchUserResult()
{
    return searchUserResult;
}

void DataCenter::resetSearchUserResult(const QList<chat_im::SearchHit> &hits)
{
    if (searchUserResult == nullptr) {
        searchUserResult = new QList<SearchHit>();
    }
    searchUserResult->clear();

    for (const auto& h : hits) {
        SearchHit hit;
        hit.load(h);
        hit.user.avatar = iconForAvatar(hit.user.avatarId, false);
        searchUserResult->push_back(hit);
    }
}

void DataCenter::searchMessageAsync(const QString &searchKey)
{
    netClient.searchMessage(loginSessionId, this->currentChatSessionId, searchKey);
}

void DataCenter::searchMessageByTimeAsync(const QDateTime &begTime, const QDateTime &endTime)
{
    netClient.searchMessageByTime(loginSessionId, currentChatSessionId, begTime, endTime);
}

QList<Message> *DataCenter::getSearchMessageResult()
{
    return searchMessageResult;
}

void DataCenter::resetSearchMessageResult(const QList<chat_im::MessageInfo> &msgList)
{
    if (this->searchMessageResult == nullptr) {
        this->searchMessageResult = new QList<Message>();
    }
    this->searchMessageResult->clear();

    for (const auto& m : msgList) {
        Message message;
        message.load(m);
        message.sender.avatar = iconForAvatar(message.sender.avatarId, false);
        searchMessageResult->push_back(message);
    }
}

//////////////////////////////////////////////////////
/// Login / registration / logout
//////////////////////////////////////////////////////

void DataCenter::userLoginAsync(const QString &username, const QString &password)
{
    netClient.userLogin(username, password);
}

void DataCenter::resetLoginSessionId(const QString &loginSessionId)
{
    this->loginSessionId = loginSessionId;
    // The session id changed, so persist it
    saveDataFile();
}

void DataCenter::userRegisterAsync(const QString &username, const QString &password, const QString& nickname)
{
    netClient.userRegister(username, password, nickname);
}

void DataCenter::phoneLoginAsync(const QString &phone, const QString &verifyCode)
{
    netClient.phoneLogin(phone, verifyCode);
}

void DataCenter::phoneRegisterAsync(const QString &phone, const QString &verifyCode)
{
    netClient.phoneRegister(phone, verifyCode);
}

void DataCenter::logoutAsync()
{
    netClient.logout(loginSessionId);
}

void DataCenter::clearLoginState()
{
    closeWebsocket();

    loginSessionId = "";
    currentChatSessionId = "";

    delete myself;              myself = nullptr;
    delete friendList;          friendList = nullptr;
    delete chatSessionList;     chatSessionList = nullptr;
    delete applyList;           applyList = nullptr;
    delete searchUserResult;    searchUserResult = nullptr;
    delete searchMessageResult; searchMessageResult = nullptr;

    recentMessages->clear();
    memberList->clear();
    // * The file cache holds the previous account avatars and chat images, so clear it
    fileCache->clear();
    // The speech-to-text cache is the same kind of content, and must not be left for
    // whoever logs in next. (Cleared on logout / expiry only -- a plain restart keeps it.)
    speechTextCache->clear();

    saveDataFile();
}

//////////////////////////////////////////////////////
/// Files / speech
//////////////////////////////////////////////////////

void DataCenter::getSingleFileAsync(const QString &fileId)
{
    netClient.getSingleFile(loginSessionId, fileId);
}

void DataCenter::speechConvertTextAsync(const QString& fileId, const QByteArray &content)
{
    // * A cache hit answers without touching the network.
    //   A voice clip fileId is stable and the recognised text does not change, so there is
    //   no reason to spend the vendor daily quota twice on the same audio.
    if (hasSpeechText(fileId)) {
        LOG() << "[speech to text] served from the local cache, no backend call. fileId=" << fileId;
        emit speechConvertTextDone(fileId, getSpeechText(fileId));
        return;
    }
    netClient.speechConvertText(loginSessionId, fileId, content);
}

//////////////////////////////////////////////////////
/// Helpers
//////////////////////////////////////////////////////

ChatSessionInfo *DataCenter::findChatSessionById(const QString &chatSessionId)
{
    if (chatSessionList == nullptr) {
        return nullptr;
    }
    for (auto& info : *chatSessionList) {
        if (info.chatSessionId == chatSessionId) {
            return &info;
        }
    }
    return nullptr;
}

ChatSessionInfo *DataCenter::findChatSessionByUserId(const QString &userId)
{
    if (chatSessionList == nullptr) {
        return nullptr;
    }
    for (auto& info : *chatSessionList) {
        if (!info.isGroup && info.userId == userId) {
            return &info;
        }
    }
    return nullptr;
}

void DataCenter::topChatSessionInfo(const ChatSessionInfo &chatSessionInfo)
{
    if (chatSessionList == nullptr) {
        return;
    }

    // 1. Find the element in the list
    auto it = chatSessionList->begin();
    for (; it != chatSessionList->end(); ++it) {
        if (it->chatSessionId == chatSessionInfo.chatSessionId) {
            break;
        }
    }

    if (it == chatSessionList->end()) {
        return;
    }

    // 2. Copy it out, then erase it
    ChatSessionInfo backup = *it;
    chatSessionList->erase(it);

    // 3. Insert the copy at the head
    chatSessionList->push_front(backup);
}

UserInfo* DataCenter::findFriendById(const QString &userId)
{
    if (this->friendList == nullptr) {
        return nullptr;
    }
    for (auto& f : *friendList) {
        if (f.userId == userId) {
            return &f;
        }
    }
    return nullptr;
}

bool DataCenter::completeUserInfo(UserInfo &user)
{
    if (user.userId.isEmpty()) {
        return false;
    }
    // Already complete, so leave it alone
    if (!user.nickname.isEmpty() && !user.avatarId.isEmpty()) {
        return true;
    }

    // Fill only the empty fields: whatever the server sent wins
    auto fillFrom = [&user](const UserInfo& known) {
        if (user.nickname.isEmpty())    user.nickname    = known.nickname;
        if (user.description.isEmpty()) user.description = known.description;
        if (user.phone.isEmpty())       user.phone       = known.phone;
        if (user.avatarId.isEmpty())    user.avatarId    = known.avatarId;
    };

    // 1. It is me
    if (myself != nullptr && myself->userId == user.userId) {
        fillFrom(*myself);
        return true;
    }

    // 2. The friend list -- this covers every 1:1 conversation
    UserInfo* f = findFriendById(user.userId);
    if (f != nullptr) {
        fillFrom(*f);
        return true;
    }

    // 3. Session member lists -- a group sender need not be a friend
    for (auto it = memberList->begin(); it != memberList->end(); ++it) {
        for (const auto& m : it.value()) {
            if (m.userId == user.userId) {
                fillFrom(m);
                return true;
            }
        }
    }

    // 4. Pending friend requests may hold them too
    if (applyList != nullptr) {
        for (const auto& e : *applyList) {
            if (e.applicant.userId == user.userId) {
                fillFrom(e.applicant);
                return true;
            }
        }
    }

    // Genuinely unknown locally. Fall back to a name derived from the id rather than
    // leaving it blank -- part of an id reads better than an unsigned message.
    if (user.nickname.isEmpty()) {
        user.nickname = tr("用户 ") + user.userId.left(8);
    }
    return false;
}

void DataCenter::setCurrentChatSessionId(const QString &chatSessionId)
{
    this->currentChatSessionId = chatSessionId;
}

const QString &DataCenter::getCurrentChatSessionId()
{
    return this->currentChatSessionId;
}

void DataCenter::addMessage(const Message &message)
{
    QList<Message>& messageList = (*recentMessages)[message.chatSessionId];
    messageList.push_back(message);
}


}  // end namespace
