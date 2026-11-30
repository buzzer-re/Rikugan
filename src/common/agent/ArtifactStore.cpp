#include "common/agent/ArtifactStore.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QStringDecoder>

#include "common/tools/Tool.h"
#include "common/util/Files.h"
#include "common/util/Log.h"

namespace rk {

namespace {

int idNumber(const QString& id) { return id.startsWith(QLatin1String("A-")) ? id.mid(2).toInt() : 0; }

// Only portable characters in the file's own name: the shown name can be anything the model wrote.
QString safeFileName(const QString& name) {
    static const QRegularExpression bad(QStringLiteral("[^A-Za-z0-9._-]+"));
    QString s = name;
    s.replace(bad, QStringLiteral("_"));
    while (s.startsWith(QLatin1Char('.'))) s.remove(0, 1);
    return s.left(80).isEmpty() ? QStringLiteral("artifact") : s.left(80);
}

QString withCopyNumber(const QString& name, int n) {
    const int dot = name.lastIndexOf(QLatin1Char('.'));
    if (dot <= 0) return QStringLiteral("%1 (%2)").arg(name).arg(n);
    return QStringLiteral("%1 (%2)%3").arg(name.left(dot)).arg(n).arg(name.mid(dot));
}

}  // namespace

QJsonObject SavedArtifact::toJson() const {
    QJsonObject o{{"id", id},           {"name", name},    {"kind", kind},       {"sha256", sha256},
                  {"size", double(size)}, {"created_at", double(createdAt)}, {"file", QFileInfo(file).fileName()}};
    if (!description.isEmpty()) o.insert(QStringLiteral("description"), description);
    if (address) o.insert(QStringLiteral("address"), hex(*address));
    if (!findingIds.isEmpty()) o.insert(QStringLiteral("finding_ids"), QJsonArray::fromStringList(findingIds));
    if (!chatId.isEmpty()) o.insert(QStringLiteral("chat_id"), chatId);
    return o;
}

SavedArtifact SavedArtifact::fromJson(const QJsonObject& o, const QString& itemsDir) {
    auto s = [&](const char* k) { return o.value(QLatin1String(k)).toString(); };
    SavedArtifact a;
    a.id = s("id");
    a.name = s("name");
    a.kind = s("kind").isEmpty() ? QStringLiteral("other") : s("kind");
    a.description = s("description");
    a.sha256 = s("sha256");
    a.size = qint64(o.value(QLatin1String("size")).toDouble());
    a.createdAt = qint64(o.value(QLatin1String("created_at")).toDouble());
    bool ok = false;
    const qulonglong addr = s("address").toULongLong(&ok, 16);
    if (ok) a.address = addr;
    for (const QJsonValue& v : o.value(QLatin1String("finding_ids")).toArray()) a.findingIds << v.toString();
    a.chatId = s("chat_id");
    // the index names only a file inside items/: a damaged index cannot point the viewer elsewhere
    const QString file = QFileInfo(s("file")).fileName();
    a.file = file.isEmpty() ? QString() : itemsDir + QLatin1Char('/') + file;
    return a;
}

bool SavedArtifact::looksBinary(const QByteArray& data) {
    if (data.contains('\0')) return true;
    QStringDecoder dec(QStringDecoder::Utf8);
    const QString text = dec(data);
    return dec.hasError() || (text.isEmpty() && !data.isEmpty());
}

QString humanSize(qint64 bytes) {
    if (bytes < 1024) return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024 * 1024) return QStringLiteral("%1 KB").arg(double(bytes) / 1024, 0, 'f', 1);
    return QStringLiteral("%1 MB").arg(double(bytes) / (1024 * 1024), 0, 'f', 1);
}

QString hexDump(const QByteArray& data, qint64 base) {
    QString out;
    out.reserve(int(data.size() / 16 + 1) * 78);
    for (qsizetype row = 0; row < data.size(); row += 16) {
        out += QStringLiteral("%1  ").arg(quint64(base + row), 8, 16, QLatin1Char('0'));
        QString ascii;
        for (qsizetype i = 0; i < 16; ++i) {
            if (row + i < data.size()) {
                const auto b = uchar(data.at(row + i));
                out += QStringLiteral("%1 ").arg(uint(b), 2, 16, QLatin1Char('0'));
                ascii += b >= 0x20 && b < 0x7f ? QChar(b) : QLatin1Char('.');
            } else {
                out += QStringLiteral("   ");
            }
            if (i == 7) out += QLatin1Char(' ');
        }
        out += QStringLiteral(" |") + ascii + QStringLiteral("|\n");
    }
    return out;
}

const QStringList& ArtifactStore::kinds() {
    static const QStringList k{"report", "yara", "script", "config", "payload", "other"};
    return k;
}

ArtifactStore::ArtifactStore(QString dir) : dir_(std::move(dir)) {
    notifier_ = ChangeNotifier::create();
    const QString index = dir_ + QStringLiteral("/index.json");
    if (!QFileInfo::exists(index)) return;
    bool ok = false;
    const QByteArray data = readFile(index, &ok);
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(data, &err);
    if (!ok || err.error != QJsonParseError::NoError || !doc.isObject()) {
        const QString aside = index + QStringLiteral(".bad-") + QString::number(QDateTime::currentMSecsSinceEpoch());
        QFile::rename(index, aside);
        log(QStringLiteral("Rikugan: the artifact index %1 could not be read; it was kept as %2").arg(index, aside));
        return;
    }
    const QJsonObject root = doc.object();
    nextId_ = std::max(1, root.value(QLatin1String("next_id")).toInt());
    const QString itemsDir = dir_ + QStringLiteral("/items");
    for (const QJsonValue& v : root.value(QLatin1String("artifacts")).toArray()) {
        SavedArtifact a = SavedArtifact::fromJson(v.toObject(), itemsDir);
        if (a.id.isEmpty() || a.file.isEmpty()) continue;
        nextId_ = std::max(nextId_, idNumber(a.id) + 1);
        items_ << a;
    }
}

ArtifactStore::~ArtifactStore() { ChangeNotifier::dispose(notifier_); }

void ArtifactStore::saveIndexLocked() {
    QJsonArray arr;
    for (const SavedArtifact& a : std::as_const(items_)) arr.append(a.toJson());
    const QJsonObject root{{"version", 1}, {"next_id", nextId_}, {"artifacts", arr}};
    QString error;
    if (!writeFileAtomic(dir_ + QStringLiteral("/index.json"), QJsonDocument(root).toJson(QJsonDocument::Indented), 0600, &error))
        log(QStringLiteral("Rikugan: cannot save the artifact index in %1: %2").arg(dir_, error));
}

std::optional<SavedArtifact> ArtifactStore::save(SavedArtifact a, const QByteArray& data, QString* error) {
    a.name = a.name.trimmed();
    if (a.name.isEmpty()) {
        *error = QStringLiteral("the artifact needs a name");
        return std::nullopt;
    }
    if (data.size() > kMaxArtifact) {
        *error = QStringLiteral("%1 bytes is more than the 64 MB an artifact may hold").arg(data.size());
        return std::nullopt;
    }
    if (!kinds().contains(a.kind)) a.kind = QStringLiteral("other");
    {
        std::lock_guard<std::mutex> g(mu_);
        qint64 total = 0;
        for (const SavedArtifact& e : std::as_const(items_)) total += e.size;
        if (total + data.size() > kMaxTotal) {
            *error = QStringLiteral("this database's artifacts would pass 2 GB; delete some on the Artifacts page first");
            return std::nullopt;
        }
        const QString base = a.name;
        for (int n = 2;; ++n) {
            bool taken = false;
            for (const SavedArtifact& e : std::as_const(items_)) taken |= e.name.compare(a.name, Qt::CaseInsensitive) == 0;
            if (!taken) break;
            a.name = withCopyNumber(base, n);
        }
        a.id = QStringLiteral("A-%1").arg(nextId_);
        a.file = dir_ + QStringLiteral("/items/") + a.id + QLatin1Char('-') + safeFileName(a.name);
        a.size = data.size();
        a.sha256 = QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
        a.createdAt = QDateTime::currentMSecsSinceEpoch();
        if (!ensureDir(dir_ + QStringLiteral("/items")) || !writeFileAtomic(a.file, data, 0600, error)) {
            if (error->isEmpty()) *error = QStringLiteral("cannot create %1").arg(dir_ + QStringLiteral("/items"));
            return std::nullopt;
        }
        ++nextId_;
        items_ << a;
        saveIndexLocked();
    }
    ChangeNotifier::post(notifier_, a.id);
    return a;
}

std::optional<SavedArtifact> ArtifactStore::get(const QString& id) const {
    std::lock_guard<std::mutex> g(mu_);
    for (const SavedArtifact& a : items_)
        if (a.id.compare(id, Qt::CaseInsensitive) == 0) return a;
    return std::nullopt;
}

QList<SavedArtifact> ArtifactStore::list() const {
    std::lock_guard<std::mutex> g(mu_);
    return QList<SavedArtifact>(items_.crbegin(), items_.crend());
}

qint64 ArtifactStore::totalSize() const {
    std::lock_guard<std::mutex> g(mu_);
    qint64 total = 0;
    for (const SavedArtifact& a : items_) total += a.size;
    return total;
}

bool ArtifactStore::remove(const QString& id) {
    QString found;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (qsizetype i = 0; i < items_.size(); ++i) {
            if (items_[i].id.compare(id, Qt::CaseInsensitive) != 0) continue;
            found = items_[i].id;
            if (!QFile::remove(items_[i].file) && QFileInfo::exists(items_[i].file))
                log(QStringLiteral("Rikugan: cannot delete the artifact file %1").arg(items_[i].file));
            items_.removeAt(i);
            saveIndexLocked();
            break;
        }
    }
    if (found.isEmpty()) return false;
    ChangeNotifier::post(notifier_, found);
    return true;
}

}  // namespace rk
