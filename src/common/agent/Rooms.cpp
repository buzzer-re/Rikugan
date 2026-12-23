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

constexpr QLatin1String kRoomFile("/room.json");

RoomInfo infoFrom(const QString& id, const QJsonObject& o) {
    RoomInfo r;
    r.id = id;
    r.createdAt = qint64(o.value(QLatin1String("created_at")).toDouble());
    r.createdBy = str(o, "created_by");
    for (const QJsonValue& v : o.value(QLatin1String("members")).toArray()) {
        const RoomMember m = RoomMember::fromJson(v.toObject());
        if (!m.name.isEmpty() && !m.chat.isEmpty()) r.members << m;
    }
    for (const QJsonValue& v : o.value(QLatin1String("removed")).toArray()) r.removed << v.toString();
    return r;
}

QJsonObject infoJson(const RoomInfo& r) {
    QJsonArray members;
    for (const RoomMember& m : r.members) members.append(m.toJson());
    QJsonObject o{{"id", r.id}, {"created_at", double(r.createdAt)}, {"created_by", r.createdBy}, {"members", members}};
    if (!r.removed.isEmpty()) o.insert(QStringLiteral("removed"), QJsonArray::fromStringList(r.removed));
    return o;
}

QString chatKey(const QString& db, const QString& chat) { return db + QLatin1Char('/') + chat; }

// Runs `fn` with the room's folder locked (this process's writers and the lock file). False with *error when the
// folder cannot be made or the lock is held.
template <typename F>
bool locked(const QString& dir, bool make, QString* error, F&& fn) {
    if (make) {
        if (!ensureDir(dir)) {
            *error = QStringLiteral("cannot create %1").arg(dir);
            return false;
        }
        QFile::setPermissions(dir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    }
    QLockFile lock(dir + QStringLiteral("/.lock"));
    lock.setStaleLockTime(10000);
    if (!lock.tryLock(5000)) {
        *error = QStringLiteral("the room is busy (its lock file is held)");
        return false;
    }
    return fn();
}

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
    if (!to.isEmpty()) o.insert(QStringLiteral("to"), to);
    if (!replyTo.isEmpty()) o.insert(QStringLiteral("reply_to"), replyTo);
    if (hop > 0) o.insert(QStringLiteral("hop"), hop);
    return o;
}

QJsonObject RoomMember::toJson() const {
    return QJsonObject{{"name", name}, {"db", db}, {"address", address}, {"chat", chat}, {"title", title}, {"delivered", double(delivered)}};
}

RoomMember RoomMember::fromJson(const QJsonObject& o) {
    RoomMember m{str(o, "name"), str(o, "db"), str(o, "address"), str(o, "chat"), str(o, "title")};
    m.delivered = qint64(o.value(QLatin1String("delivered")).toDouble());
    return m;
}

const RoomMember* RoomInfo::member(const QString& db, const QString& chat) const {
    for (const RoomMember& m : members)
        if (m.db == db && m.chat == chat) return &m;
    return nullptr;
}

bool RoomInfo::wasRemoved(const QString& db, const QString& chat) const { return removed.contains(chatKey(db, chat)); }

RoomMessage RoomMessage::fromJson(const QJsonObject& o) {
    RoomMessage m;
    m.id = str(o, "id");
    m.ts = qint64(o.value(QLatin1String("ts")).toDouble());
    m.room = str(o, "room");
    m.type = str(o, "type").isEmpty() ? QStringLiteral("post") : str(o, "type");
    m.from = str(o, "from");
    m.fromChat = str(o, "from_chat");
    m.to = str(o, "to");
    m.replyTo = str(o, "reply_to");
    m.hop = o.value(QLatin1String("hop")).toInt();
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

std::optional<RoomInfo> RoomStore::create(const QString& room, const QString& createdBy, const QList<RoomMember>& members, QString* error) {
    const QString id = slug(room);
    if (id.isEmpty()) {
        *error = QStringLiteral("a room name needs letters or digits (e.g. #loader-family)");
        return std::nullopt;
    }
    RoomInfo info;
    info.id = id;
    info.createdBy = createdBy;
    info.createdAt = info.lastAt = QDateTime::currentMSecsSinceEpoch();
    for (RoomMember m : members)
        if (!info.member(m.db, m.chat)) {
            m.delivered = info.createdAt - 1;  // every message of the room is after its creation
            info.members << m;
        }
    QPointer<ChangeNotifier> n;
    {
        std::lock_guard<std::mutex> g(g_mu);
        const QString dir = dirOf(id);
        const bool ok = locked(dir, true, error, [&] {
            if (QFileInfo::exists(dir + kRoomFile)) {
                *error = QStringLiteral("#%1 exists already").arg(id);
                return false;
            }
            return writeFileAtomic(dir + kRoomFile, QJsonDocument(infoJson(info)).toJson(QJsonDocument::Compact), 0600, error);
        });
        if (!ok) return std::nullopt;
        n = notifier_;
    }
    if (n) ChangeNotifier::post(n, id);
    wrote(id);
    return info;
}

void RoomStore::setOnWrite(std::function<void(const QString& room)> fn) {
    std::lock_guard<std::mutex> g(g_mu);
    onWrite_ = std::move(fn);
}

void RoomStore::wrote(const QString& id) {
    std::function<void(const QString&)> fn;
    {
        std::lock_guard<std::mutex> g(g_mu);
        fn = onWrite_;
    }
    if (fn) fn(id);
}

template <typename F>
std::optional<RoomInfo> RoomStore::change(const QString& room, QString* error, F&& fn) {
    const QString id = slug(room);
    std::optional<RoomInfo> out;
    QPointer<ChangeNotifier> n;
    bool changed = false;
    {
        std::lock_guard<std::mutex> g(g_mu);
        const QString dir = dirOf(id);
        if (id.isEmpty() || !QFileInfo::exists(dir + kRoomFile)) {
            *error = QStringLiteral("there is no room #%1").arg(id);
            return std::nullopt;
        }
        const bool ok = locked(dir, false, error, [&] {
            bool read = false;
            RoomInfo info = infoFrom(id, readJsonObject(dir + kRoomFile, &read));
            if (!read) {
                *error = QStringLiteral("#%1's room.json cannot be read").arg(id);
                return false;
            }
            changed = fn(info, lastTsLocked(id));
            out = info;
            return !changed || writeFileAtomic(dir + kRoomFile, QJsonDocument(infoJson(info)).toJson(QJsonDocument::Compact), 0600, error);
        });
        if (!ok) return std::nullopt;
        if (changed) n = notifier_;
    }
    if (n) ChangeNotifier::post(n, id);
    if (changed) wrote(id);
    return out;
}

std::optional<RoomInfo> RoomStore::invite(const QString& room, const QList<RoomMember>& members, QString* error) {
    return change(room, error, [&](RoomInfo& info, qint64 last) {
        bool changed = false;
        for (RoomMember m : members) {
            changed |= info.removed.removeAll(chatKey(m.db, m.chat)) > 0;
            if (info.member(m.db, m.chat)) continue;
            m.delivered = std::max(last, info.createdAt - 1);  // it starts with what is said from now on
            info.members << m;
            changed = true;
        }
        return changed;
    });
}

std::optional<RoomInfo> RoomStore::remove(const QString& room, const QString& db, const QString& chat, QString* error) {
    return change(room, error, [&](RoomInfo& info, qint64) {
        info.members.removeIf([&](const RoomMember& m) { return m.db == db && m.chat == chat; });
        if (!info.wasRemoved(db, chat)) info.removed << chatKey(db, chat);
        return true;
    });
}

void RoomStore::markDelivered(const QString& room, const QString& db, const QString& chat, qint64 ts) {
    QString error;
    change(room, &error, [&](RoomInfo& info, qint64) {
        for (RoomMember& m : info.members)
            if (m.db == db && m.chat == chat && ts > m.delivered) {
                m.delivered = ts;
                return true;
            }
        return false;
    });
}

// What a member has not been given: the others' messages after its mark. A direct message is nobody's to receive from
// the room (its recipient got it directly).
static bool unreadBy(const RoomMessage& msg, const RoomMember& m) {
    return msg.ts > m.delivered && msg.type != QLatin1String("direct") && msg.fromChat != m.chat &&
           msg.from.compare(m.name, Qt::CaseInsensitive) != 0;
}

QList<RoomMessage> RoomStore::unread(const QString& room, const QString& db, const QString& chat) const {
    const std::optional<RoomInfo> info = this->room(room);
    const RoomMember* m = info ? info->member(db, chat) : nullptr;
    if (!m) return {};
    QList<RoomMessage> out;
    for (const RoomMessage& msg : messages(room, 0))
        if (unreadBy(msg, *m)) out << msg;
    return out;
}

int RoomStore::unreadCount(const QString& room, const RoomMember& m) const {
    int n = 0;
    for (const RoomMessage& msg : messages(room, 0)) n += unreadBy(msg, m);
    return n;
}

QStringList RoomStore::mentions(const QString& body, const RoomInfo& room) {
    static const QRegularExpression at(QStringLiteral("(?<![\\w@])@([A-Za-z0-9][A-Za-z0-9-]*[A-Za-z0-9])"));
    QStringList out;
    for (auto it = at.globalMatch(body); it.hasNext();) {
        const QString name = it.next().captured(1).toLower();
        if (out.contains(name)) continue;
        for (const RoomMember& m : room.members)
            if (m.name.compare(name, Qt::CaseInsensitive) == 0) {
                out << name;
                break;
            }
    }
    return out;
}

// The newest message's ts of a room (g_mu held): read from the log, then kept while the log's size stays what this
// process last saw (another process's append changes it).
qint64 RoomStore::lastTsLocked(const QString& id) {
    const QString file = dirOf(id) + QStringLiteral("/messages.jsonl");
    const qint64 size = QFileInfo(file).size();
    if (const auto it = lastTs_.constFind(id); it != lastTs_.constEnd() && it->first == size) return it->second;
    const QList<RoomMessage> log = readLog(file);
    qint64 last = 0;
    for (const RoomMessage& m : log) last = std::max(last, m.ts);
    lastTs_.insert(id, {size, last});
    return last;
}

std::optional<RoomInfo> RoomStore::room(const QString& room) const {
    const QString id = slug(room);
    if (id.isEmpty()) return std::nullopt;
    QString file;
    {
        std::lock_guard<std::mutex> g(g_mu);
        file = dirOf(id) + kRoomFile;
    }
    bool ok = false;
    const QJsonObject o = readJsonObject(file, &ok);
    if (!ok) return std::nullopt;
    return infoFrom(id, o);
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
    QPointer<ChangeNotifier> n;
    {
        std::lock_guard<std::mutex> g(g_mu);
        const QString dir = dirOf(id);
        if (!QFileInfo::exists(dir + kRoomFile)) {
            *error = QStringLiteral("there is no room #%1").arg(id);
            return std::nullopt;
        }
        const bool ok = locked(dir, false, error, [&] {
            // later than the room's last message, read under the room's lock (another process may have just posted):
            // a member's delivered mark then names exactly what it has had
            m.ts = std::max(QDateTime::currentMSecsSinceEpoch(), lastTsLocked(id) + 1);
            QFile log(dir + QStringLiteral("/messages.jsonl"));
            if (!log.open(QIODevice::Append)) {
                *error = QStringLiteral("cannot write %1: %2").arg(log.fileName(), log.errorString());
                return false;
            }
            log.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            const QByteArray line = QJsonDocument(m.toJson()).toJson(QJsonDocument::Compact) + '\n';
            if (log.write(line) != line.size() || !log.flush()) {
                *error = QStringLiteral("cannot write %1: %2").arg(log.fileName(), log.errorString());
                return false;
            }
            return true;
        });
        if (!ok) return std::nullopt;
        lastTs_.insert(id, {QFileInfo(dir + QStringLiteral("/messages.jsonl")).size(), m.ts});
        n = notifier_;
    }
    if (n) ChangeNotifier::post(n, id);
    wrote(id);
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
        const QJsonObject info = readJsonObject(fi.absoluteFilePath() + kRoomFile, &ok);
        if (!ok || slug(fi.fileName()) != fi.fileName()) continue;
        RoomInfo r = infoFrom(fi.fileName(), info);
        const QList<RoomMessage> log = readLog(fi.absoluteFilePath() + QStringLiteral("/messages.jsonl"));
        r.messages = int(log.size());
        r.lastAt = log.isEmpty() ? r.createdAt : log.last().ts;
        out << r;
    }
    std::sort(out.begin(), out.end(), [](const RoomInfo& a, const RoomInfo& b) { return a.lastAt > b.lastAt; });
    return out;
}

QList<RoomInfo> RoomStore::roomsWith(const QString& db, const QString& chat) const {
    QString dir;
    {
        std::lock_guard<std::mutex> g(g_mu);
        dir = root();
    }
    QList<RoomInfo> out;
    for (const QFileInfo& fi : QDir(dir).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool ok = false;
        const QJsonObject info = readJsonObject(fi.absoluteFilePath() + kRoomFile, &ok);
        if (!ok || slug(fi.fileName()) != fi.fileName()) continue;
        RoomInfo r = infoFrom(fi.fileName(), info);
        if (r.member(db, chat)) out << r;
    }
    return out;
}

QSet<QString> RoomStore::memberNames() const {
    QString dir;
    {
        std::lock_guard<std::mutex> g(g_mu);
        dir = root();
    }
    QSet<QString> out;
    for (const QFileInfo& fi : QDir(dir).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool ok = false;
        const QJsonObject info = readJsonObject(fi.absoluteFilePath() + kRoomFile, &ok);
        if (!ok) continue;
        for (const RoomMember& m : infoFrom(fi.fileName(), info).members) out.insert(m.name.toLower());
    }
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

void RoomStore::changed(const QString& room) {
    QPointer<ChangeNotifier> n;
    {
        std::lock_guard<std::mutex> g(g_mu);
        n = notifier_;
    }
    if (n) ChangeNotifier::post(n, slug(room));
}

}  // namespace rk
