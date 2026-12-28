#pragma once
// Small file helpers shared by every module.
#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

namespace rk {

// Writes `data` to a temporary file next to `path` and renames it over `path`. `mode` is a POSIX
// permission (0 keeps the default umask result). Creates missing parent directories.
bool writeFileAtomic(const QString& path, const QByteArray& data, int mode = 0, QString* error = nullptr);

// Whole file, or an empty array (and *ok = false) when it can't be read.
QByteArray readFile(const QString& path, bool* ok = nullptr);

// A JSON object from a file; an empty object when the file is missing or isn't an object.
QJsonObject readJsonObject(const QString& path, bool* ok = nullptr);

bool ensureDir(const QString& path);

// "~/x" -> "$HOME/x"
QString expandHome(const QString& path);

// An exclusive OS lock on a file, held while this object lives (flock on Linux and macOS, LockFileEx on Windows): the
// OS releases it when the process ends, crashes included, so another process can tell whether its holder is alive.
class ProcessLock {
public:
    ProcessLock() = default;
    ~ProcessLock() { release(); }
    ProcessLock(const ProcessLock&) = delete;
    ProcessLock& operator=(const ProcessLock&) = delete;

    // Takes the lock on `path` (created when missing) without waiting. False when another process holds it.
    bool acquire(const QString& path);
    void release();
    bool held() const { return handle_ != kNone; }

    // Whether some other process holds a lock on `path` now (false when nobody does or the file is gone).
    static bool heldElsewhere(const QString& path);

private:
    static constexpr long long kNone = -1;  // also INVALID_HANDLE_VALUE
    long long handle_ = kNone;              // a file descriptor, or a Windows HANDLE
};

// One-line compact JSON.
inline QByteArray compactJson(const QJsonObject& o) { return QJsonDocument(o).toJson(QJsonDocument::Compact); }

}  // namespace rk
