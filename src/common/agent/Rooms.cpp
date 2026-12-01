#include "common/agent/Rooms.h"

#include <algorithm>
#include <mutex>

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QRegularExpression>
#include <QUuid>

#include "common/config/Paths.h"
#include "common/util/Files.h"
#include "common/util/Log.h"

namespace rk {

namespace {

constexpr qint64 kTail = 4 * 1024 * 1024;  // what a reader takes from the end of a room's log
std::mutex g_mu;                           // this process's writers; the lock file covers other processes

QString str(const QJsonObject& o, const char* k) { return o.value(QLatin1String(k)).toString(); }

// The messages in the log's last kTail bytes, oldest first. A damaged line is skipped: the others still read.
QList<RoomMessage> readLog(const QString& file) {
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly)) return {};
    const qint64 size = f.size();
    const bool cut = size > kTail;
    if (cut) f.seek(size - kTail);
    QList<QByteArray> lines = f.readAll().split('\n');
    if (cut && !lines.isEmpty()) lines.removeFirst();  // a partial line
    QList<RoomMessage> out;
    for (const QByteArray& line : lines) {
        if (line.trimmed().isEmpty()) continue;
        const QJsonDocument d = QJsonDocument::fromJson(line);
        if (!d.isObject()) continue;
        RoomMessage m = RoomMessage::fromJson(d.object());
        if (m.id.isEmpty() || m.body.isEmpty()) continue;
        out << m;
    }
    return out;
}

}  // namespace

QJsonObject RoomMessage::toJson() const {
    QJsonObject o{{"id", id}, {"ts", double(ts)}, {"room", room}, {"type", type}, {"from", from}, {"body", body}};
    if (!fromChat.isEmpty()) o.insert(QStringLiteral("from_chat"), fromChat);
    if (!replyTo.isEmpty()) o.insert(QStringLiteral("reply_to"), replyTo);
    return o;
}

RoomMessage RoomMessage::fromJson(const QJsonObject& o) {
    RoomMessage m;
    m.id = str(o, "id");
    m.ts = qint64(o.value(QLatin1String("ts")).toDouble());
    m.room = str(o, "room");
    m.type = str(o, "type").isEmpty() ? QStringLiteral("post") : str(o, "type");
    m.from = str(o, "from");
    m.fromChat = str(o, "from_chat");
    m.replyTo = str(o, "reply_to");
    m.body = str(o, "body");
    return m;
}

RoomStore& RoomStore::instance() {
    static RoomStore* s = new RoomStore;  // never destroyed: workers may post during static destruction
    return *s;
}

RoomStore::RoomStore() = default;

QString RoomStore::slug(const QString& name) {
    static const QRegularExpression bad(QStringLiteral("[^a-z0-9]+"));
    QString s = name.trimmed().toLower();
    if (s.startsWith(QLatin1Char('#'))) s.remove(0, 1);
    s.replace(bad, QStringLiteral("-"));
    while (s.startsWith(QLatin1Char('-'))) s.remove(0, 1);
    s.truncate(40);
    while (s.endsWith(QLatin1Char('-'))) s.chop(1);
    return s;
}

void RoomStore::setRoot(const QString& dir) {
    std::lock_guard<std::mutex> g(g_mu);
    rootOverride_ = dir;
}

QString RoomStore::root() const { return rootOverride_.isEmpty() ? paths::home() + QStringLiteral("/rooms") : rootOverride_; }

QString RoomStore::dirOf(const QString& id) const { return root() + QLatin1Char('/') + id; }

ChangeNotifier* RoomStore::notifier() {
    std::lock_guard<std::mutex> g(g_mu);
    if (!notifier_) notifier_ = ChangeNotifier::create();
    return notifier_.data();
}

std::optional<RoomMessage> RoomStore::post(RoomMessage m, QString* error) {
    const QString id = slug(m.room);
    if (id.isEmpty()) {
        *error = QStringLiteral("a room name needs letters or digits (e.g. #loader-family)");
        return std::nullopt;
    }
    m.body = m.body.trimmed();
    if (m.body.isEmpty()) {
        *error = QStringLiteral("the message is empty");
        return std::nullopt;
    }
    if (m.body.size() > kMaxBody) m.body = m.body.left(kMaxBody) + QStringLiteral("\n[... cut at %1 characters]").arg(kMaxBody);
    m.room = id;
    m.id = QUuid::createUuid().toString(QUuid::Id128).left(12);
    m.ts = QDateTime::currentMSecsSinceEpoch();
    QPointer<ChangeNotifier> n;
    {
        std::lock_guard<std::mutex> g(g_mu);
        const QString dir = dirOf(id);
        if (!ensureDir(dir)) {
            *error = QStringLiteral("cannot create %1").arg(dir);
            return std::nullopt;
        }
        QFile::setPermissions(dir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        QLockFile lock(dir + QStringLiteral("/.lock"));
        lock.setStaleLockTime(10000);
        if (!lock.tryLock(5000)) {
            *error = QStringLiteral("the room is busy (its lock file is held)");
            return std::nullopt;
        }
        // room.json: created once, the sender joins
        bool ok = false;
        QJsonObject info = readJsonObject(dir + QStringLiteral("/room.json"), &ok);
        if (!ok) info = QJsonObject{{"id", id}, {"created_at", double(m.ts)}};
        QJsonArray members = info.value(QStringLiteral("members")).toArray();
        if (m.from != QLatin1String("you") && !m.from.isEmpty() && !members.contains(m.from)) {
            members.append(m.from);
            info.insert(QStringLiteral("members"), members);
            ok = false;
        }
        if (!ok && !writeFileAtomic(dir + QStringLiteral("/room.json"), QJsonDocument(info).toJson(QJsonDocument::Compact), 0600, error))
            return std::nullopt;
        QFile log(dir + QStringLiteral("/messages.jsonl"));
        if (!log.open(QIODevice::Append)) {
            *error = QStringLiteral("cannot write %1: %2").arg(log.fileName(), log.errorString());
            return std::nullopt;
        }
        log.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        const QByteArray line = QJsonDocument(m.toJson()).toJson(QJsonDocument::Compact) + '\n';
        if (log.write(line) != line.size() || !log.flush()) {
            *error = QStringLiteral("cannot write %1: %2").arg(log.fileName(), log.errorString());
            return std::nullopt;
        }
        // its answer is here: the sender is no longer typing in this room
        if (auto it = typing_.find(id); it != typing_.end()) {
            it->remove(m.from);
            if (it->isEmpty()) typing_.erase(it);
        }
        n = notifier_;
    }
    if (n) ChangeNotifier::post(n, id);
    return m;
}

QList<RoomInfo> RoomStore::rooms() const {
    QString dir;
    {
        std::lock_guard<std::mutex> g(g_mu);
        dir = root();
    }
    QList<RoomInfo> out;
    for (const QFileInfo& fi : QDir(dir).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool ok = false;
        const QJsonObject info = readJsonObject(fi.absoluteFilePath() + QStringLiteral("/room.json"), &ok);
        if (!ok || slug(fi.fileName()) != fi.fileName()) continue;
        RoomInfo r;
        r.id = fi.fileName();
        r.createdAt = qint64(info.value(QLatin1String("created_at")).toDouble());
        for (const QJsonValue& v : info.value(QLatin1String("members")).toArray()) r.members << v.toString();
        const QList<RoomMessage> log = readLog(fi.absoluteFilePath() + QStringLiteral("/messages.jsonl"));
        r.messages = int(log.size());
        r.lastAt = log.isEmpty() ? r.createdAt : log.last().ts;
        out << r;
    }
    std::sort(out.begin(), out.end(), [](const RoomInfo& a, const RoomInfo& b) { return a.lastAt > b.lastAt; });
    return out;
}

QList<RoomMessage> RoomStore::messages(const QString& room, int limit) const {
    const QString id = slug(room);
    if (id.isEmpty()) return {};
    QString file;
    {
        std::lock_guard<std::mutex> g(g_mu);
        file = dirOf(id) + QStringLiteral("/messages.jsonl");
    }
    QList<RoomMessage> out = readLog(file);
    if (limit > 0 && out.size() > limit) out = out.mid(out.size() - limit);
    return out;
}

std::optional<RoomMessage> RoomStore::message(const QString& room, const QString& id) const {
    for (const RoomMessage& m : messages(room, 0))
        if (m.id == id) return m;
    return std::nullopt;
}

void RoomStore::setTyping(const QString& room, const QString& who, bool typing) {
    const QString id = slug(room);
    if (id.isEmpty() || who.isEmpty()) return;
    QPointer<ChangeNotifier> n;
    {
        std::lock_guard<std::mutex> g(g_mu);
        QHash<QString, Typing>& in = typing_[id];
        Typing& t = in[who];
        const bool was = t.count > 0;
        if (typing) {
            ++t.count;
            t.since = QDateTime::currentMSecsSinceEpoch();
        } else if (t.count > 0) {
            --t.count;
        }
        const bool now = t.count > 0;
        if (!now) in.remove(who);
        if (in.isEmpty()) typing_.remove(id);
        if (was == now) return;
        n = notifier_;
    }
    if (n) ChangeNotifier::post(n, id);
}

QStringList RoomStore::typing(const QString& room) const {
    const QString id = slug(room);
    const qint64 oldest = QDateTime::currentMSecsSinceEpoch() - kTypingMs;
    QStringList out;
    std::lock_guard<std::mutex> g(g_mu);
    const auto it = typing_.constFind(id);
    if (it == typing_.constEnd()) return out;
    for (auto t = it->constBegin(); t != it->constEnd(); ++t)
        if (t->count > 0 && t->since >= oldest) out << t.key();
    out.sort(Qt::CaseInsensitive);
    return out;
}

}  // namespace rk
