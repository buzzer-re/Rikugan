#include "common/agent/Peers.h"

#include <map>
#include <memory>
#include <mutex>

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QJsonArray>
#include <QMetaObject>
#include <QPointer>
#include <QRandomGenerator>
#include <QTimer>

#include "common/agent/ChangeNotifier.h"
#include "common/config/Paths.h"
#include "common/util/Files.h"
#include "common/util/Log.h"
#include "common/util/ModuleLifetime.h"

namespace rk::peers {

namespace {

constexpr int kPublishDelayMs = 150;  // changes within this time are written once

struct Known {
    qint64 mtime = 0;
    Peer peer;
};

struct State {
    std::mutex mu;
    QString root;  // override (tests)
    QString id, host;
    qint64 startedAt = 0;
    std::unique_ptr<ProcessLock> lock;
    PresenceSource source;
    Handler handler;
    std::map<QString, Known> others;  // by id: the live ones as last read
    QPointer<QFileSystemWatcher> watcher;
    QPointer<QTimer> publishTimer;
    QPointer<ChangeNotifier> notifier;
    quint32 sent = 0;  // inbox file names: a counter after the time, so two messages in one millisecond keep their order
};

State& state() {
    static State* s = new State;  // never destroyed: workers may send during static destruction
    return *s;
}

QString rootDir() {
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    return s.root.isEmpty() ? paths::home() + QStringLiteral("/peers") : s.root;
}

QString presencePath(const QString& root, const QString& id) { return root + QLatin1Char('/') + id + QStringLiteral(".json"); }
QString lockPath(const QString& root, const QString& id) { return root + QLatin1Char('/') + id + QStringLiteral(".lock"); }
QString inboxPath(const QString& root, const QString& id) { return root + QLatin1Char('/') + id + QStringLiteral(".inbox"); }

Database databaseFrom(const QJsonObject& o) {
    return {o.value(QStringLiteral("id")).toString(), o.value(QStringLiteral("base")).toString(),
            o.value(QStringLiteral("file")).toString(), qint64(o.value(QStringLiteral("openedAt")).toDouble())};
}

Chat chatFrom(const QJsonObject& o) {
    Chat c;
    c.db = o.value(QStringLiteral("db")).toString();
    c.chat = o.value(QStringLiteral("chat")).toString();
    c.handle = o.value(QStringLiteral("handle")).toString();
    c.title = o.value(QStringLiteral("title")).toString();
    c.state = o.value(QStringLiteral("state")).toString();
    for (const QJsonValue& v : o.value(QStringLiteral("answering")).toArray()) c.answering << v.toString();
    return c;
}

Peer peerFrom(const QString& id, const QJsonObject& o) {
    Peer p;
    p.id = id;
    p.host = o.value(QStringLiteral("host")).toString();
    for (const QJsonValue& v : o.value(QStringLiteral("databases")).toArray()) p.databases << databaseFrom(v.toObject());
    for (const QJsonValue& v : o.value(QStringLiteral("chats")).toArray()) p.chats << chatFrom(v.toObject());
    return p;
}

// What a process that is gone left: its presence, inbox and lock.
void removeLeftovers(const QString& root, const QString& id) {
    QFile::remove(presencePath(root, id));
    QDir(inboxPath(root, id)).removeRecursively();
    QFile::remove(lockPath(root, id));
}

// The live others, read again where their presence changed; the ones that are gone are cleaned up. UI thread.
void refresh() {
    const QString root = rootDir();
    QString self;
    {
        State& s = state();
        std::lock_guard<std::mutex> g(s.mu);
        self = s.id;
    }
    std::map<QString, Known> before;
    {
        State& s = state();
        std::lock_guard<std::mutex> g(s.mu);
        before = s.others;
    }
    std::map<QString, Known> now;
    const QDir dir(root);
    for (const QFileInfo& fi : dir.entryInfoList({QStringLiteral("*.json")}, QDir::Files)) {
        const QString id = fi.completeBaseName();
        if (id == self) continue;
        if (!ProcessLock::heldElsewhere(lockPath(root, id))) {
            removeLeftovers(root, id);  // its process ended
            continue;
        }
        const qint64 mtime = fi.lastModified().toMSecsSinceEpoch();
        if (const auto it = before.find(id); it != before.end() && it->second.mtime == mtime) {
            now.emplace(id, it->second);
            continue;
        }
        bool ok = false;
        const QJsonObject o = readJsonObject(fi.absoluteFilePath(), &ok);
        if (!ok) continue;  // being replaced: its next change reads it
        now.emplace(id, Known{mtime, peerFrom(id, o)});
    }
    // an inbox or lock whose presence is gone, of a process that ended before writing it or after removing it
    for (const QFileInfo& fi : dir.entryInfoList({QStringLiteral("*.lock")}, QDir::Files)) {
        const QString id = fi.completeBaseName();
        if (id != self && !now.count(id) && !QFileInfo::exists(presencePath(root, id)) && !ProcessLock::heldElsewhere(fi.absoluteFilePath()))
            removeLeftovers(root, id);
    }
    QPointer<ChangeNotifier> n;
    {
        State& s = state();
        std::lock_guard<std::mutex> g(s.mu);
        bool same = s.others.size() == now.size();
        for (auto a = s.others.begin(), b = now.begin(); same && a != s.others.end(); ++a, ++b)
            same = a->first == b->first && a->second.mtime == b->second.mtime;
        s.others = std::move(now);
        if (!same) n = s.notifier;
    }
    if (n) ChangeNotifier::post(n, QString());
}

// The messages waiting in this process's inbox, oldest first, each removed as it is taken. UI thread.
void drain() {
    QString root, self;
    Handler handler;
    {
        State& s = state();
        std::lock_guard<std::mutex> g(s.mu);
        self = s.id;
        handler = s.handler;
    }
    if (self.isEmpty()) return;
    root = rootDir();
    const QDir inbox(inboxPath(root, self));
    QStringList names = inbox.entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name);
    for (const QString& name : std::as_const(names)) {
        const QString path = inbox.filePath(name);
        bool ok = false;
        const QJsonObject msg = readJsonObject(path, &ok);
        QFile::remove(path);
        if (!ok) {
            log(QStringLiteral("Rikugan: a message from another Rikugan could not be read (%1)").arg(name));
            continue;
        }
        if (handler) handler(msg);
    }
}

// Writes this process's presence now. UI thread.
void publish() {
    QString id, host;
    qint64 startedAt = 0;
    PresenceSource source;
    {
        State& s = state();
        std::lock_guard<std::mutex> g(s.mu);
        if (s.id.isEmpty()) return;
        id = s.id;
        host = s.host;
        startedAt = s.startedAt;
        source = s.source;
    }
    QJsonObject o = source ? source() : QJsonObject();
    o.insert(QStringLiteral("id"), id);
    o.insert(QStringLiteral("host"), host);
    o.insert(QStringLiteral("pid"), double(QCoreApplication::applicationPid()));
    o.insert(QStringLiteral("startedAt"), double(startedAt));
    QString error;
    if (!writeFileAtomic(presencePath(rootDir(), id), compactJson(o), 0600, &error))
        log(QStringLiteral("Rikugan: cannot publish this Rikugan to the others on this machine: %1").arg(error));
}

}  // namespace

const Chat* Peer::chat(const QString& db, const QString& chatId) const {
    for (const Chat& c : chats)
        if (c.db == db && c.chat == chatId) return &c;
    return nullptr;
}

bool Peer::hasDatabase(const QString& db) const {
    for (const Database& d : databases)
        if (d.id == db) return true;
    return false;
}

void start(const QString& host) {
    State& s = state();
    {
        std::lock_guard<std::mutex> g(s.mu);
        if (!s.id.isEmpty()) return;
    }
    const QString root = rootDir();
    ensureDir(root);
    QString id;
    auto lock = std::make_unique<ProcessLock>();
    for (int i = 0; i < 8 && id.isEmpty(); ++i) {
        const QString candidate = QStringLiteral("%1-%2").arg(QCoreApplication::applicationPid())
                                      .arg(QRandomGenerator::global()->generate() & 0xffffff, 6, 16, QLatin1Char('0'));
        if (lock->acquire(lockPath(root, candidate))) id = candidate;
    }
    if (id.isEmpty()) {
        log(QStringLiteral("Rikugan: cannot take a lock in %1: rooms reach only this process's chats").arg(root));
        return;
    }
    ensureDir(inboxPath(root, id));
    {
        std::lock_guard<std::mutex> g(s.mu);
        s.id = id;
        s.host = host;
        s.startedAt = QDateTime::currentMSecsSinceEpoch();
        s.lock = std::move(lock);
    }
    auto* watcher = new QFileSystemWatcher(uiAnchor());
    watcher->addPath(root);
    watcher->addPath(inboxPath(root, id));
    const QString inbox = inboxPath(root, id);
    QObject::connect(watcher, &QFileSystemWatcher::directoryChanged, watcher, [inbox](const QString& path) {
        if (QDir::cleanPath(path) == QDir::cleanPath(inbox)) drain();
        else refresh();
    });
    auto* timer = new QTimer(uiAnchor());
    timer->setSingleShot(true);
    timer->setInterval(kPublishDelayMs);
    QObject::connect(timer, &QTimer::timeout, timer, [] { publish(); });
    {
        std::lock_guard<std::mutex> g(s.mu);
        s.watcher = watcher;
        s.publishTimer = timer;
    }
    publish();
    refresh();
    drain();  // what was sent before the watcher saw the inbox
}

void stop() {
    State& s = state();
    QString id;
    QPointer<QFileSystemWatcher> watcher;
    QPointer<QTimer> timer;
    std::unique_ptr<ProcessLock> lock;
    {
        std::lock_guard<std::mutex> g(s.mu);
        id = std::exchange(s.id, QString());
        watcher = s.watcher;
        timer = s.publishTimer;
        lock = std::move(s.lock);
        s.others.clear();
    }
    if (id.isEmpty()) return;
    delete watcher.data();
    delete timer.data();
    const QString root = rootDir();
    QFile::remove(presencePath(root, id));
    QDir(inboxPath(root, id)).removeRecursively();
    lock.reset();  // released: nobody mistakes a half-removed process for a live one
    QFile::remove(lockPath(root, id));
}

bool running() {
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    return !s.id.isEmpty();
}

QString selfId() {
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    return s.id;
}

QString hostLabel(const QString& host) {
    if (host == QLatin1String("ida")) return QStringLiteral("IDA Pro");
    if (host == QLatin1String("binja")) return QStringLiteral("Binary Ninja");
    return host;
}

void setPresenceSource(PresenceSource source) {
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    s.source = std::move(source);
}

void changed() {
    QMetaObject::invokeMethod(uiAnchor(), [] {
        QPointer<QTimer> t;
        {
            State& s = state();
            std::lock_guard<std::mutex> g(s.mu);
            t = s.publishTimer;
        }
        if (t && !t->isActive()) t->start();
    }, Qt::QueuedConnection);
}

void refreshNow() {
    if (running()) refresh();
}

std::vector<Peer> others() {
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    std::vector<Peer> out;
    out.reserve(s.others.size());
    for (const auto& [id, k] : s.others) out.push_back(k.peer);
    return out;
}

std::optional<Peer> ownerOf(const QString& dbId) {
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    for (const auto& [id, k] : s.others)
        if (k.peer.hasDatabase(dbId)) return k.peer;
    return std::nullopt;
}

bool send(const QString& peerId, const QJsonObject& message) {
    const QString root = rootDir();
    if (peerId.isEmpty() || !ProcessLock::heldElsewhere(lockPath(root, peerId))) {
        // it ended without a word: the others are read again on the UI thread, so it stops being listed
        QMetaObject::invokeMethod(uiAnchor(), [] { refreshNow(); }, Qt::QueuedConnection);
        return false;
    }
    quint32 n = 0;
    QString self;
    {
        State& s = state();
        std::lock_guard<std::mutex> g(s.mu);
        n = ++s.sent;
        self = s.id;
    }
    QJsonObject m = message;
    m.insert(QStringLiteral("fromPeer"), self);
    const QString name = QStringLiteral("%1-%2-%3.json")
                             .arg(QDateTime::currentMSecsSinceEpoch(), 13, 10, QLatin1Char('0'))
                             .arg(self)
                             .arg(n, 8, 10, QLatin1Char('0'));
    QString error;
    if (writeFileAtomic(inboxPath(root, peerId) + QLatin1Char('/') + name, compactJson(m), 0600, &error)) return true;
    log(QStringLiteral("Rikugan: a message to another Rikugan was not sent: %1").arg(error));
    return false;
}

void broadcast(const QJsonObject& message) {
    for (const Peer& p : others()) send(p.id, message);
}

void setHandler(Handler handler) {
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    s.handler = std::move(handler);
}

ChangeNotifier* notifier() {
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    if (!s.notifier) s.notifier = ChangeNotifier::create();
    return s.notifier.data();
}

void setRoot(const QString& dir) {
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    s.root = dir;
}

}  // namespace rk::peers
