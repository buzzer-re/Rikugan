#pragma once
// Rooms: shared conversations between chats of the databases open in this host, and the user. A room's members are
// chats, each known by its handle (a readable name such as "amber-fox", ChatIndex); the user is always in every room.
// An agent posts with omc's own peer addressing, `write agent://#<room>` (IrcBridge routes it here); the Rooms page
// shows the rooms, creates them with the chats the user invites, and posts as the user. Each room is
// ~/.rikugan/rooms/<id>/ with room.json and an append-only messages.jsonl (writes under the room's lock file, so a
// second Rikugan on the machine can share the folder). Thread-safe.
#include <functional>
#include <optional>

#include <QHash>
#include <QPair>
#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QPointer>
#include <QString>
#include <QStringList>

#include "common/agent/ChangeNotifier.h"

namespace rk {

struct RoomMessage {
    QString id;
    qint64 ts = 0;
    QString room;
    // post | answer | system | direct (a message one member chat sent another inside a conversation the room started:
    // shown in the room, delivered to nobody else, since its recipient got it directly)
    QString type = QStringLiteral("post");
    QString from;       // the sender: a chat's handle, or "you"
    QString fromChat;   // the chat that posted it, when an agent did
    QString to;         // a direct message's recipient (its handle)
    QString replyTo;    // the message this answers
    QString body;
    // How many messages deep from the user the run that sent it was (ChatContext::runDepth; the user's posts: 0): a
    // chat it wakes runs one deeper.
    int hop = 0;

    QJsonObject toJson() const;
    static RoomMessage fromJson(const QJsonObject& o);
};

// A chat in a room (room.json's "members").
struct RoomMember {
    QString name;     // the chat's handle
    QString db;       // its database's id
    QString address;  // its database's address when it was invited (irc::databaseAddress)
    QString chat;     // its chat id
    QString title;    // its chat's title when it was invited
    // The newest message of the room its chat has been given (its `ts`): the later ones by others are its unread
    // messages, delivered when its session opens or a run of it starts (IrcBridge). An invited chat starts at the
    // room's newest message.
    qint64 delivered = 0;

    bool sameChat(const RoomMember& o) const { return db == o.db && chat == o.chat; }
    QJsonObject toJson() const;
    static RoomMember fromJson(const QJsonObject& o);
};

struct RoomInfo {
    QString id;  // the address without '#'
    QList<RoomMember> members;  // the chats in it (the user always is, never listed)
    QString createdBy;          // a handle, or "you"
    qint64 createdAt = 0;
    qint64 lastAt = 0;    // its last message's time
    int messages = 0;
    // Chats the user removed ("<db>/<chat>"): such a chat does not join again by posting; inviting it again does.
    QStringList removed;

    const RoomMember* member(const QString& db, const QString& chat) const;
    bool wasRemoved(const QString& db, const QString& chat) const;
};

class RoomStore {
public:
    static constexpr qsizetype kMaxBody = 16 * 1024;
    static RoomStore& instance();

    // "Lab Notes" -> "lab-notes": lowercase letters, digits and dashes, at most 40; empty when nothing is left.
    static QString slug(const QString& name);

    // A new room with these members. nullopt with *error for a bad name or a room that exists already.
    std::optional<RoomInfo> create(const QString& room, const QString& createdBy, const QList<RoomMember>& members, QString* error);
    // Adds the chats not in the room yet (each starts at the room's newest message). nullopt with *error when there is
    // no such room.
    std::optional<RoomInfo> invite(const QString& room, const QList<RoomMember>& members, QString* error);
    // Takes a chat out of the room: it gets nothing more from it, and cannot post its way back in.
    std::optional<RoomInfo> remove(const QString& room, const QString& db, const QString& chat, QString* error);
    std::optional<RoomInfo> room(const QString& room) const;
    // Appends `m` to its room, which must exist: id and ts are set here (ts is the time, but always later than the
    // room's previous message, so it orders the log). nullopt with *error for a missing room or an empty body; a long
    // body is cut at kMaxBody.
    std::optional<RoomMessage> post(RoomMessage m, QString* error);
    QList<RoomInfo> rooms() const;  // most recent activity first
    // The rooms a chat is in (room.json only: no log is read; messages and lastAt are not filled).
    QList<RoomInfo> roomsWith(const QString& db, const QString& chat) const;
    // Every room's members' handles, lowercase (room.json only: no log is read).
    QSet<QString> memberNames() const;
    // The members a body names as `@handle` (case-insensitive, a whole token), lowercase, in order, no repeats.
    static QStringList mentions(const QString& body, const RoomInfo& room);
    // The last `limit` messages of `room`, oldest first.
    QList<RoomMessage> messages(const QString& room, int limit = 200) const;
    std::optional<RoomMessage> message(const QString& room, const QString& id) const;

    // A member's unread messages: those after its `delivered` mark that it did not send itself, oldest first.
    QList<RoomMessage> unread(const QString& room, const QString& db, const QString& chat) const;
    // How many there are (the Rooms page's "N waiting"). Reads the log: not for a hot path.
    int unreadCount(const QString& room, const RoomMember& m) const;
    // The chat has been given the room's messages up to `ts`: its mark moves forward, never back.
    void markDelivered(const QString& room, const QString& db, const QString& chat, qint64 ts);

    // Something shown about `room` changed that the store does not hold (who is typing, irc::typing), or another
    // Rikugan process wrote it: the room's watchers redraw it.
    void changed(const QString& room);
    // Called after this process writes a room (created, members changed, a message posted, a mark moved), off the
    // store's lock: the other Rikugan processes are told to redraw it (IrcBridge). Set once at start.
    void setOnWrite(std::function<void(const QString& room)> fn);

    // A room changed (its id) or the list did (""). Construct-on-first-use on the UI thread.
    ChangeNotifier* notifier();
    // Tests: another root.
    void setRoot(const QString& dir);

private:
    RoomStore();
    QString root() const;
    QString dirOf(const QString& id) const;
    // room.json read, changed by `fn(info, newest message ts)` and written when it returns true, under the room's lock
    template <typename F>
    std::optional<RoomInfo> change(const QString& room, QString* error, F&& fn);
    qint64 lastTsLocked(const QString& id);  // the store's lock held
    void wrote(const QString& id);           // after a write: onWrite_ (no lock held)

    QString rootOverride_;
    QPointer<ChangeNotifier> notifier_;
    std::function<void(const QString&)> onWrite_;
    // room -> (its log's size, its newest message's ts), under the store's lock: another process's append changes the
    // size, and the log is read again
    QHash<QString, QPair<qint64, qint64>> lastTs_;
};

}  // namespace rk
