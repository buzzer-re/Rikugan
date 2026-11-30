#pragma once
// A database's artifacts: what the agent produced and saved for the user (reports, YARA rules, scripts, extracted
// configurations, carved payloads). Each is an immutable file under <sessions>/<db id>/artifacts/items/ with its
// metadata in artifacts/index.json. Saving the same name again keeps both ("name (2)"). Thread-safe.
//
// (Oversized tool results are something else: tools/Artifacts.h keeps them in the scratch directory for omc's read.)
#include <mutex>
#include <optional>

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QPointer>
#include <QString>
#include <QStringList>

#include "common/agent/ChangeNotifier.h"

namespace rk {

struct SavedArtifact {
    QString id;    // A-<n>
    QString name;  // as shown, unique in the database
    QString kind = QStringLiteral("other");  // report | yara | script | config | payload | other
    QString description;
    QString sha256;
    qint64 size = 0;
    qint64 createdAt = 0;
    std::optional<uint64_t> address;
    QStringList findingIds;
    QString chatId;
    QString file;  // absolute path of its bytes

    QJsonObject toJson() const;
    static SavedArtifact fromJson(const QJsonObject& o, const QString& itemsDir);
    // Text (UTF-8 without NUL) or bytes: decides the viewer and read_artifact's output.
    static bool looksBinary(const QByteArray& data);
};

// "2.1 KB"
QString humanSize(qint64 bytes);
// 16 bytes per line: "00000010  48 65 6c 6c ...  |Hell...|", offsets counted from `base`.
QString hexDump(const QByteArray& data, qint64 base);

class ArtifactStore {
public:
    static constexpr qint64 kMaxArtifact = 64LL * 1024 * 1024;
    static constexpr qint64 kMaxTotal = 2LL * 1024 * 1024 * 1024;
    static const QStringList& kinds();

    // `dir` holds index.json and items/. Construct on the UI thread (the notifier lives there).
    explicit ArtifactStore(QString dir);
    ~ArtifactStore();
    ArtifactStore(const ArtifactStore&) = delete;
    ArtifactStore& operator=(const ArtifactStore&) = delete;

    // Stores `data` with the metadata of `a` (name, kind, description, address, findingIds, chatId); id, file, size,
    // sha256 and createdAt are set here. nullopt with *error when it is too large or cannot be written.
    std::optional<SavedArtifact> save(SavedArtifact a, const QByteArray& data, QString* error);
    std::optional<SavedArtifact> get(const QString& id) const;
    QList<SavedArtifact> list() const;  // newest first
    bool remove(const QString& id);
    qint64 totalSize() const;

    ChangeNotifier* notifier() const { return notifier_.data(); }
    QString dir() const { return dir_; }

private:
    void saveIndexLocked();

    QString dir_;
    mutable std::mutex mu_;
    QList<SavedArtifact> items_;  // oldest first
    int nextId_ = 1;
    QPointer<ChangeNotifier> notifier_;
};

}  // namespace rk
