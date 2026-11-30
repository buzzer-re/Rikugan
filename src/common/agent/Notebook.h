#pragma once
// A database's findings: facts the agent established about the binary, each tied to an address or a function, with
// the agent's own confidence and a status a read-only verifier sets (FindingVerifier): draft, verifying, verified or
// rejected. Stored in <sessions>/<db id>/notebook.json, rewritten atomically after each change. Thread-safe.
#include <functional>
#include <mutex>
#include <optional>

#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>

namespace rk {

struct NotebookFinding {
    QString id;  // F-<n>
    QString summary;
    QString category = QStringLiteral("general");
    QString functionName;
    QString evidence;
    std::optional<uint64_t> address;
    double confidence = 0.6;  // the agent's
    QString status = QStringLiteral("draft");  // draft | verifying | verified | rejected
    QString verdictReason, verdictModel;
    double verdictConfidence = 0;
    QString chatId;  // the chat that recorded it
    qint64 createdAt = 0, updatedAt = 0, verifiedAt = 0;
    QStringList sharedRooms;

    QJsonObject toJson() const;
    static NotebookFinding fromJson(const QJsonObject& o);
};

// Lives on the UI thread: changed(id) after every change ("" when several changed at once).
class NotebookNotifier : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;
Q_SIGNALS:
    void changed(const QString& id);
};

class Notebook {
public:
    // Reads `path` when it exists. An unreadable file is moved aside (notebook.json.bad-<time>) and the notebook
    // starts empty. Construct on the UI thread (the notifier lives there).
    explicit Notebook(QString path);
    ~Notebook();
    Notebook(const Notebook&) = delete;
    Notebook& operator=(const Notebook&) = delete;

    // Adds `f` with a new id, or updates the finding it repeats (same category, same address, or same function when
    // neither has an address, and the same summary): that one goes back to draft and keeps its id. *merged says which.
    NotebookFinding record(NotebookFinding f, bool* merged = nullptr);
    std::optional<NotebookFinding> get(const QString& id) const;
    // Newest first. `status` empty: every status; `query`: case-insensitive match on id, summary, category,
    // function, address and evidence.
    QList<NotebookFinding> list(const QString& status = {}, const QString& query = {}) const;
    // Changes a finding in place (updatedAt is set); false when there is no such id.
    bool update(const QString& id, const std::function<void(NotebookFinding&)>& fn);
    bool remove(const QString& id);

    NotebookNotifier* notifier() const { return notifier_.data(); }
    QString path() const { return path_; }

private:
    void saveLocked();
    void notify(const QString& id);

    QString path_;
    mutable std::mutex mu_;
    QList<NotebookFinding> findings_;  // oldest first
    int nextId_ = 1;
    QPointer<NotebookNotifier> notifier_;
};

}  // namespace rk
