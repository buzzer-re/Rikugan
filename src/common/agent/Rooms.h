#pragma once
// Rooms: where the agents of the databases open in this host (and the user) post findings and ask each other. An
// agent posts with omc's own peer addressing, `write agent://#<room>` (IrcBridge routes it here); the Rooms page shows
// them and posts as the user. Each room is ~/.rikugan/rooms/<id>/ with room.json and an append-only messages.jsonl
// (writes under the room's lock file, so a second Rikugan on the machine can share the folder). Thread-safe.
#include <optional>

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QPointer>
#include <QString>
#include <QStringList>

#include "common/agent/ChangeNotifier.h"

namespace rk {

struct RoomMessage {
    QString id;
    qint64 ts = 0;
    QString room;
    QString type = QStringLiteral("post");  // post | answer | system
    QString from;       // the sender's address: a database name, or "you"
    QString fromChat;   // the chat that posted it, when an agent did
    QString replyTo;    // the message this answers
    QString body;

    QJsonObject toJson() const;
    static RoomMessage fromJson(const QJsonObject& o);
};

struct RoomInfo {
    QString id;  // the address without '#'
    QStringList members;  // the databases that posted in it
    qint64 createdAt = 0;
    qint64 lastAt = 0;    // its last message's time
    int messages = 0;
};

class RoomStore {
public:
    static constexpr qsizetype kMaxBody = 16 * 1024;
    static RoomStore& instance();

    // "Lab Notes" -> "lab-notes": lowercase letters, digits and dashes, at most 40; empty when nothing is left.
    static QString slug(const QString& name);

    // Appends `m` to its room (created on first use, the sender joining it): id and ts are set here. nullopt with
    // *error for a bad room name or an empty body; a long body is cut at kMaxBody.
    std::optional<RoomMessage> post(RoomMessage m, QString* error);
    QList<RoomInfo> rooms() const;  // most recent activity first
    // The last `limit` messages of `room`, oldest first.
    QList<RoomMessage> messages(const QString& room, int limit = 200) const;
    std::optional<RoomMessage> message(const QString& room, const QString& id) const;

    // Who is writing an answer in `room` now (a database's address), for "… is typing": this process only, never
    // stored. Marks count, so two runs of one database clear one at a time; a mark older than kTypingMs is ignored
    // (an answer that never came). Each change notifies the room.
    static constexpr qint64 kTypingMs = 10 * 60 * 1000;
    void setTyping(const QString& room, const QString& who, bool typing);
    QStringList typing(const QString& room) const;  // sorted

    // A room changed (its id) or the list did (""). Construct-on-first-use on the UI thread.
    ChangeNotifier* notifier();
    // Tests: another root.
    void setRoot(const QString& dir);

private:
    RoomStore();
    QString root() const;
    QString dirOf(const QString& id) const;

    struct Typing {
        int count = 0;
        qint64 since = 0;
    };

    QString rootOverride_;
    QPointer<ChangeNotifier> notifier_;
    QHash<QString, QHash<QString, Typing>> typing_;  // room -> who -> mark, under the store's lock
};

}  // namespace rk
