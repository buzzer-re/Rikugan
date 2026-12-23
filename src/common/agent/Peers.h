#pragma once
// The other Rikugan processes on this machine (another IDA, a Binary Ninja), for rooms between all of them. Each
// process that has started publishes its presence in ~/.rikugan/peers/<id>.json: its host, its open databases and their
// chats (handle, title, whether it works, the rooms it answers in). It holds an OS lock on <id>.lock while it runs, so a
// process that ended, even by a crash, is told apart from a live one, and its files are removed by whoever sees that.
// Each process has an inbox, <id>.inbox/: a message for it is a JSON file written there atomically, and the process
// notices it with a file watcher (no polling, no socket). The rooms themselves stay in RoomStore, shared by everyone.
// Thread-safe unless noted.
#include <functional>
#include <optional>
#include <vector>

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

namespace rk {

class ChangeNotifier;

namespace peers {

struct Database {
    QString id;        // its database id
    QString base;      // its address before collisions are numbered (irc::databaseAddress)
    QString file;      // the input file's path
    qint64 openedAt = 0;
};

struct Chat {
    QString db, chat;  // database and chat ids
    QString handle, title;
    QString state;     // "running" | "open" | "closed"
    QStringList answering;  // the rooms it writes an answer in (irc::typing)
};

struct Peer {
    QString id;    // "<pid>-<random>"
    QString host;  // "ida" | "binja" | another host's name
    QList<Database> databases;
    QList<Chat> chats;

    const Chat* chat(const QString& db, const QString& chat) const;
    bool hasDatabase(const QString& db) const;
};

// Plugin init, UI thread: this process publishes itself as `host` and takes messages. Removes what processes that are
// gone left behind. No-op when already started.
void start(const QString& host);
// Unload: its presence, inbox and lock go away. UI thread.
void stop();
bool running();
QString selfId();
// "IDA Pro", "Binary Ninja", or the name as given.
QString hostLabel(const QString& host);

// What this process publishes besides its id and host: {"databases": [...], "chats": [...]} (Database and Chat as
// JSON), read on the UI thread whenever the presence is written.
using PresenceSource = std::function<QJsonObject()>;
void setPresenceSource(PresenceSource source);
// Something in the presence changed: written again shortly (several changes write once). Any thread.
void changed();

// The other live processes, as last read (a snapshot; refreshed on the UI thread when their presence changes).
std::vector<Peer> others();
// Reads them again now, dropping those whose process ended (a crash changes no file, so nothing else notices it). UI
// thread: when a list of chats is about to be shown.
void refreshNow();
// The process that has `dbId` open, when another one does.
std::optional<Peer> ownerOf(const QString& dbId);

// Drops `message` in that process's inbox. False when it is not alive or the file cannot be written.
bool send(const QString& peerId, const QJsonObject& message);
// The same to every other live process.
void broadcast(const QJsonObject& message);
// What this process does with a message from another one. UI thread.
using Handler = std::function<void(const QJsonObject& message)>;
void setHandler(Handler handler);

// The others changed (one came, went, or published). Construct-on-first-use on the UI thread.
ChangeNotifier* notifier();

// Tests: another folder (before start).
void setRoot(const QString& dir);

}  // namespace peers
}  // namespace rk
