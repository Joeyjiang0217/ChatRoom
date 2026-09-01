#pragma once

#include <QString>
#include <QIcon>
#include <QUuid>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QDebug>

#include "base.qpb.h"
#include "gateway.qpb.h"
#include "user.qpb.h"
#include "friend.qpb.h"
#include "file.qpb.h"
#include "notify.qpb.h"
#include "speech.qpb.h"
#include "message.qpb.h"
#include "transmit.qpb.h"

// The project namespace
namespace model {

//////////////////////////////////////////////////////
/// Small helpers used across the client
//////////////////////////////////////////////////////

static inline QString getFileName(const QString& path) {
    QFileInfo fileInfo(path);
    return fileInfo.fileName();
}

// A macro for tagging log output with file:line.
#define TAG QString("[%1:%2]").arg(model::getFileName(__FILE__), QString::number(__LINE__))

// qDebug inserts a space after each string, hence noquote().
#define LOG() qDebug().noquote() << TAG

// * Server timestamps are always MILLISECONDS (base.proto: timestamp, apply_time and
//   create_time are all int64 ms). Reading them as seconds shows every message as 1970.
static inline QString formatTime(int64_t msTimestamp) {
    QDateTime dateTime = QDateTime::fromMSecsSinceEpoch(msTimestamp);
    return dateTime.toString("MM-dd HH:mm:ss");
}

// Current time in milliseconds
static inline int64_t getTime() {
    return QDateTime::currentMSecsSinceEpoch();
}

// Generate a request id.
// * The gateway validates request_id: at most 64 bytes and no control characters, or it
//   silently replaces yours with a server-generated UUID. A braceless UUID is 36 bytes.
static inline QString makeRequestId() {
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

// Turn a QByteArray into a QIcon
static inline QIcon makeIcon(const QByteArray& byteArray) {
    QPixmap pixmap;
    pixmap.loadFromData(byteArray);
    QIcon icon(pixmap);
    return icon;
}

// Default avatar
static inline QIcon defaultAvatar() {
    return QIcon(":/resource/image/defaultAvatar.png");
}

static inline QIcon defaultGroupAvatar() {
    return QIcon(":/resource/image/groupAvatar.png");
}

// File helpers.
// Read a whole file into a QByteArray
static inline QByteArray loadFileToByteArray(const QString& path) {
    QFile file(path);
    bool ok = file.open(QFile::ReadOnly);
    if (!ok) {
        LOG() << "could not open the file for reading";
        return QByteArray();
    }
    QByteArray content = file.readAll();
    file.close();
    return content;
}

// Write a QByteArray to a file
static inline void writeByteArrayToFile(const QString& path, const QByteArray& content) {
    QFile file(path);
    bool ok = file.open(QFile::WriteOnly);
    if (!ok) {
        LOG() << "could not open the file for writing";
        return;
    }
    file.write(content);
    file.flush();
    file.close();
}

//////////////////////////////////////////////////////
/// User profile
//////////////////////////////////////////////////////

class UserInfo {
public:
    QString userId = "";			// user id
    QString nickname = "";			// display name
    QString description = ""; 		// signature / bio
    QString phone = "";				// phone number
    QString avatarId = "";			// the avatar FILE id -- not a URL, and not the image bytes
    QIcon avatar;					// resolved by DataCenter, which fetches avatarId from the file service

    // Convert the protobuf UserInfo into ours.
    // * UserInfo.avatar_id is a FILE id; the bytes have to be fetched separately from
    //   /service/file/get_single_file. The default avatar goes in here, and the real one
    //   is filled in later by DataCenter::resolveAvatars().
    void load(const chat_im::UserInfo& userInfo) {
        this->userId = userInfo.userId();
        this->nickname = userInfo.nickname();
        this->phone = userInfo.phone();
        this->description = userInfo.description();
        this->avatarId = userInfo.avatarId();
        this->avatar = defaultAvatar();
    }
};

//////////////////////////////////////////////////////
/// Search results
//////////////////////////////////////////////////////

// * Search does not filter out people who are already friends -- it annotates each hit
//   with the current relation, so the UI shows a different button per state.
enum RelationState {
    RELATION_STRANGER = 0,		// a stranger, so a friend request is possible
    RELATION_FRIEND = 1,		// already a friend
    RELATION_APPLIED_BY_ME = 2,	// I already applied; waiting on them
    RELATION_APPLIED_TO_ME = 3	// they applied to me; waiting on me
};

class SearchHit {
public:
    UserInfo user;
    RelationState state = RELATION_STRANGER;

    void load(const chat_im::SearchHit& hit) {
        this->user.load(hit.user());
        switch (hit.state()) {
        case chat_im::RelationStateGadget::RelationState::FRIEND:
            this->state = RELATION_FRIEND; break;
        case chat_im::RelationStateGadget::RelationState::APPLIED_BY_ME:
            this->state = RELATION_APPLIED_BY_ME; break;
        case chat_im::RelationStateGadget::RelationState::APPLIED_TO_ME:
            this->state = RELATION_APPLIED_TO_ME; break;
        default:
            this->state = RELATION_STRANGER; break;
        }
    }
};

//////////////////////////////////////////////////////
/// Friend request event
//////////////////////////////////////////////////////

// The reference backend settled friend requests by the applicant user id.
// This one uses event_id: FriendAddProcessReq has no user_id field at all,
// so the apply list must keep the event_id, not just a UserInfo.
class FriendEvent {
public:
    QString eventId = "";		// id of this request event; passed back unchanged when settling it
    UserInfo applicant;			// who applied
    int64_t applyTime = 0;		// when they applied (ms)

    void load(const chat_im::FriendEvent& event) {
        this->eventId = event.eventId();
        this->applicant.load(event.applicant());
        this->applyTime = event.applyTime();
    }
};

//////////////////////////////////////////////////////
/// Messages
//////////////////////////////////////////////////////

enum MessageType {
    TEXT_TYPE,		// text
    IMAGE_TYPE, 	// image
    FILE_TYPE, 		// file
    SPEECH_TYPE 	// voice
};

class Message {
public:
    QString messageId = "";				// message id
    QString chatSessionId = "";			// id of the session this message belongs to
    int64_t timestamp = 0;				// raw timestamp (ms), used for ordering and paging cursors
    QString time = "";					// formatted time, e.g. 06-07 12:00:00
    MessageType messageType = TEXT_TYPE;// message type
    UserInfo sender;					// sender profile
    QByteArray content;					// body: utf8 for text; empty for image/file/voice, which are fetched by fileId
    QString fileId = "";				// file id, meaningful for image / file / voice messages
    QString fileName = ""; 				// file name, meaningful only for a file message
    int64_t fileSize = 0;				// file size, meaningful only for a file message

    // extraInfo currently only carries the file name, for a file message.
    static Message makeMessage(MessageType messageType, const QString& chatSessionId, const UserInfo& sender,
                               const QByteArray& content, const QString& extraInfo) {
        Message message;
        message.messageId = makeId();
        message.chatSessionId = chatSessionId;
        message.sender = sender;
        message.timestamp = getTime();
        message.time = formatTime(message.timestamp);
        message.messageType = messageType;
        message.content = content;
        if (messageType == FILE_TYPE) {
            message.fileName = extraInfo;
            message.fileSize = content.size();
        }
        return message;
    }

    // * MessageContent is a pure oneof with no separate message_type field, so the type
    //   comes from the oneof branch -- the two cannot disagree, having one source.
    // * And Image/File/SpeechMessage carry only a file_id, never the bytes: the file has
    //   to be uploaded first, and the resulting id put in the message.
    void load(const chat_im::MessageInfo& messageInfo) {
        this->messageId = messageInfo.messageId();
        this->chatSessionId = messageInfo.chatSessionId();
        this->timestamp = messageInfo.timestamp();
        this->time = formatTime(this->timestamp);
        this->sender.load(messageInfo.sender());

        const chat_im::MessageContent& content = messageInfo.content();
        if (content.hasText()) {
            this->messageType = TEXT_TYPE;
            this->content = content.text().content().toUtf8();
        } else if (content.hasImage()) {
            this->messageType = IMAGE_TYPE;
            this->fileId = content.image().fileId();
        } else if (content.hasFile()) {
            this->messageType = FILE_TYPE;
            this->fileId = content.file().fileId();
            this->fileName = content.file().fileName();
            this->fileSize = content.file().fileSize();
        } else if (content.hasSpeech()) {
            this->messageType = SPEECH_TYPE;
            this->fileId = content.speech().fileId();
        } else {
            // No oneof branch set. Ignore what we do not recognise rather than crashing.
            LOG() << "message content oneof is empty, ignored. messageId=" << this->messageId;
        }
    }

private:
    // Generates a unique messageId (only for locally constructed messages)
    static QString makeId() {
        return "M" + QUuid::createUuid().toString().sliced(25, 12);
    }
};

//////////////////////////////////////////////////////
/// Chat session
//////////////////////////////////////////////////////

class ChatSessionInfo {
public:
    QString chatSessionId = "";	  		// session id
    QString chatSessionName = "";		// display name: the peer nickname for a 1:1, or the group name
    Message lastMessage;				// the most recent message
    QString avatarId = "";				// file id of the session avatar
    QIcon avatar;						// resolved by DataCenter from avatarId
    QString userId = "";				// the peer user id for a 1:1 chat; empty for a group
    bool isGroup = false;				// whether this is a group chat
    bool hasLastMessage = false;		// whether a "last message" actually exists

    // * For a 1:1 session the name and avatar_id are filled in PER RECIPIENT: the same
    //   session is called "Bob" for Alice and "Alice" for Bob. So one user view of a
    //   session must never be cached and reused for another user.
    void load(const chat_im::ChatSessionInfo& chatSessionInfo) {
        this->chatSessionId = chatSessionInfo.chatSessionId();
        this->chatSessionName = chatSessionInfo.name();
        this->avatarId = chatSessionInfo.avatarId();
        this->isGroup = (chatSessionInfo.kind() == chat_im::SessionKindGadget::SessionKind::GROUP);
        this->userId = this->isGroup ? QString("") : chatSessionInfo.peerId();

        if (chatSessionInfo.hasLastMessage()) {
            this->lastMessage.load(chatSessionInfo.lastMessage());
            this->hasLastMessage = true;
        } else {
            this->hasLastMessage = false;
        }

        // Default avatar for now; the real image is filled in by DataCenter
        this->avatar = this->isGroup ? defaultGroupAvatar() : defaultAvatar();
    }
};


}  // end model
