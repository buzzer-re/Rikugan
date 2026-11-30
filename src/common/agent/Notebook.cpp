#include "common/agent/Notebook.h"

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMetaObject>
#include <QThread>

#include "common/tools/Tool.h"
#include "common/util/Files.h"
#include "common/util/Log.h"
#include "common/util/ModuleLifetime.h"

namespace rk {

namespace {

qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }

QString norm(const QString& s) { return s.simplified().toLower(); }

int idNumber(const QString& id) { return id.startsWith(QLatin1String("F-")) ? id.mid(2).toInt() : 0; }

}  // namespace

QJsonObject NotebookFinding::toJson() const {
    QJsonObject o{{"id", id},
                  {"summary", summary},
                  {"category", category},
                  {"confidence", confidence},
                  {"status", status},
                  {"created_at", createdAt},
                  {"updated_at", updatedAt}};
    if (address) o.insert(QStringLiteral("address"), hex(*address));
    if (!functionName.isEmpty()) o.insert(QStringLiteral("function"), functionName);
    if (!evidence.isEmpty()) o.insert(QStringLiteral("evidence"), evidence);
    if (!verdictReason.isEmpty()) o.insert(QStringLiteral("verdict_reason"), verdictReason);
    if (!verdictModel.isEmpty()) o.insert(QStringLiteral("verdict_model"), verdictModel);
    if (verdictConfidence > 0) o.insert(QStringLiteral("verdict_confidence"), verdictConfidence);
    if (verifiedAt) o.insert(QStringLiteral("verified_at"), verifiedAt);
    if (!chatId.isEmpty()) o.insert(QStringLiteral("chat_id"), chatId);
    if (!sharedRooms.isEmpty()) o.insert(QStringLiteral("shared_rooms"), QJsonArray::fromStringList(sharedRooms));
    return o;
}

NotebookFinding NotebookFinding::fromJson(const QJsonObject& o) {
    NotebookFinding f;
    auto s = [&](const char* k) { return o.value(QLatin1String(k)).toString(); };
    f.id = s("id");
    f.summary = s("summary");
    if (!s("category").isEmpty()) f.category = s("category");
    f.functionName = s("function");
    f.evidence = s("evidence");
    qint64 a = 0;
    if (parsePythonInt(s("address"), &a)) f.address = uint64_t(a);
    f.confidence = o.value(QLatin1String("confidence")).toDouble(0.6);
    if (!s("status").isEmpty()) f.status = s("status");
    f.verdictReason = s("verdict_reason");
    f.verdictModel = s("verdict_model");
    f.verdictConfidence = o.value(QLatin1String("verdict_confidence")).toDouble();
    f.chatId = s("chat_id");
    f.createdAt = qint64(o.value(QLatin1String("created_at")).toDouble());
    f.updatedAt = qint64(o.value(QLatin1String("updated_at")).toDouble());
    f.verifiedAt = qint64(o.value(QLatin1String("verified_at")).toDouble());
    for (const QJsonValue& v : o.value(QLatin1String("shared_rooms")).toArray()) f.sharedRooms << v.toString();
    return f;
}

Notebook::Notebook(QString path) : path_(std::move(path)) {
    notifier_ = new NotebookNotifier(uiAnchor());
    if (!QFileInfo::exists(path_)) return;
    bool ok = false;
    const QByteArray data = readFile(path_, &ok);
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(data, &err);
    if (!ok || err.error != QJsonParseError::NoError || !doc.isObject()) {
        // never overwrite what could not be read: keep it beside a fresh notebook
        const QString aside = path_ + QStringLiteral(".bad-") + QString::number(nowMs());
        QFile::rename(path_, aside);
        log(QStringLiteral("Rikugan: the notebook %1 could not be read; it was kept as %2").arg(path_, aside));
        return;
    }
    const QJsonObject root = doc.object();
    nextId_ = std::max(1, root.value(QLatin1String("next_id")).toInt());
    for (const QJsonValue& v : root.value(QLatin1String("findings")).toArray()) {
        NotebookFinding f = NotebookFinding::fromJson(v.toObject());
        if (f.id.isEmpty() || f.summary.isEmpty()) continue;
        // a verification that was running when the host closed did not finish
        if (f.status == QLatin1String("verifying")) f.status = QStringLiteral("draft");
        nextId_ = std::max(nextId_, idNumber(f.id) + 1);
        findings_ << f;
    }
}

Notebook::~Notebook() {
    // the database closes on the UI thread, the notifier's; a deleteLater here could run inside Qt's own teardown
    // (the last reference dropped while QApplication clears its posted events) and wait on the lock Qt holds
    if (!notifier_) return;
    if (notifier_->thread() == QThread::currentThread()) delete notifier_.data();
    else notifier_->deleteLater();
}

void Notebook::saveLocked() {
    QJsonArray arr;
    for (const NotebookFinding& f : std::as_const(findings_)) arr.append(f.toJson());
    QString error;
    // next_id: a deleted finding's id is never given to another one, so a chat that cites it never points elsewhere
    const QJsonObject root{{"version", 1}, {"next_id", nextId_}, {"findings", arr}};
    if (!writeFileAtomic(path_, QJsonDocument(root).toJson(QJsonDocument::Indented), 0600, &error))
        log(QStringLiteral("Rikugan: cannot save the notebook %1: %2").arg(path_, error));
}

void Notebook::notify(const QString& id) {
    QPointer<NotebookNotifier> n = notifier_;
    QMetaObject::invokeMethod(uiAnchor(), [n, id] {
        if (n) Q_EMIT n->changed(id);
    }, Qt::QueuedConnection);
}

NotebookFinding Notebook::record(NotebookFinding f, bool* merged) {
    NotebookFinding out;
    {
        std::lock_guard<std::mutex> g(mu_);
        const qint64 now = nowMs();
        for (NotebookFinding& e : findings_) {
            const bool samePlace = e.address || f.address ? e.address == f.address
                                                           : norm(e.functionName) == norm(f.functionName);
            if (e.category != f.category || !samePlace || norm(e.summary) != norm(f.summary)) continue;
            e.summary = f.summary;
            if (!f.evidence.isEmpty()) e.evidence = f.evidence;
            if (!f.functionName.isEmpty()) e.functionName = f.functionName;
            e.confidence = f.confidence;
            e.status = QStringLiteral("draft");
            e.verdictReason.clear();
            e.verdictModel.clear();
            e.verdictConfidence = 0;
            e.verifiedAt = 0;
            e.updatedAt = now;
            if (merged) *merged = true;
            out = e;
            saveLocked();
            break;
        }
        if (out.id.isEmpty()) {
            f.id = QStringLiteral("F-%1").arg(nextId_++);
            f.status = QStringLiteral("draft");
            f.createdAt = f.updatedAt = now;
            findings_ << f;
            if (merged) *merged = false;
            out = f;
            saveLocked();
        }
    }
    notify(out.id);
    return out;
}

std::optional<NotebookFinding> Notebook::get(const QString& id) const {
    std::lock_guard<std::mutex> g(mu_);
    for (const NotebookFinding& f : findings_)
        if (f.id.compare(id, Qt::CaseInsensitive) == 0) return f;
    return std::nullopt;
}

QList<NotebookFinding> Notebook::list(const QString& status, const QString& query) const {
    std::lock_guard<std::mutex> g(mu_);
    QList<NotebookFinding> out;
    const QString q = query.trimmed().toLower();
    for (auto it = findings_.crbegin(); it != findings_.crend(); ++it) {
        if (!status.isEmpty() && it->status != status) continue;
        if (!q.isEmpty()) {
            const QString hay = QStringList{it->id, it->summary, it->category, it->functionName, it->evidence,
                                            it->address ? hex(*it->address) : QString()}
                                    .join(QLatin1Char('\n'))
                                    .toLower();
            if (!hay.contains(q)) continue;
        }
        out << *it;
    }
    return out;
}

bool Notebook::update(const QString& id, const std::function<void(NotebookFinding&)>& fn) {
    QString found;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (NotebookFinding& f : findings_) {
            if (f.id.compare(id, Qt::CaseInsensitive) != 0) continue;
            fn(f);
            f.updatedAt = nowMs();
            found = f.id;
            saveLocked();
            break;
        }
    }
    if (found.isEmpty()) return false;
    notify(found);
    return true;
}

bool Notebook::remove(const QString& id) {
    QString found;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (qsizetype i = 0; i < findings_.size(); ++i) {
            if (findings_[i].id.compare(id, Qt::CaseInsensitive) != 0) continue;
            found = findings_[i].id;
            findings_.removeAt(i);
            saveLocked();
            break;
        }
    }
    if (found.isEmpty()) return false;
    notify(found);
    return true;
}

}  // namespace rk
