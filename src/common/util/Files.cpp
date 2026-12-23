#include "common/util/Files.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>

#include "common/util/Env.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace rk {

bool ensureDir(const QString& path) { return QDir().mkpath(path); }

QString expandHome(const QString& path) {
    if (path == QLatin1String("~")) return homeDir();
    if (path.startsWith(QLatin1String("~/"))) return homeDir() + path.mid(1);
    return path;
}

bool writeFileAtomic(const QString& path, const QByteArray& data, int mode, QString* error) {
    ensureDir(QFileInfo(path).absolutePath());
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        if (error) *error = f.errorString();
        return false;
    }
#ifndef _WIN32
    if (mode) ::fchmod(f.handle(), mode_t(mode));
#endif  // Windows: files under the user profile inherit its ACL (the user, SYSTEM and administrators only)
    if (f.write(data) != data.size() || !f.commit()) {
        if (error) *error = f.errorString();
        return false;
    }
    return true;
}

QByteArray readFile(const QString& path, bool* ok) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (ok) *ok = false;
        return {};
    }
    if (ok) *ok = true;
    return f.readAll();
}

#ifdef _WIN32
namespace {
HANDLE openLockFile(const QString& path, DWORD disposition) {
    return CreateFileW(reinterpret_cast<const wchar_t*>(QDir::toNativeSeparators(path).utf16()), GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
}
bool lockNow(HANDLE h) {
    OVERLAPPED ov{};
    return LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov) != 0;
}
}  // namespace

bool ProcessLock::acquire(const QString& path) {
    release();
    ensureDir(QFileInfo(path).absolutePath());
    HANDLE h = openLockFile(path, OPEN_ALWAYS);
    if (h == INVALID_HANDLE_VALUE) return false;
    if (!lockNow(h)) {
        CloseHandle(h);
        return false;
    }
    handle_ = reinterpret_cast<long long>(h);
    return true;
}

void ProcessLock::release() {
    if (handle_ == kNone) return;
    HANDLE h = reinterpret_cast<HANDLE>(handle_);
    OVERLAPPED ov{};
    UnlockFileEx(h, 0, 1, 0, &ov);
    CloseHandle(h);
    handle_ = kNone;
}

bool ProcessLock::heldElsewhere(const QString& path) {
    HANDLE h = openLockFile(path, OPEN_EXISTING);
    if (h == INVALID_HANDLE_VALUE) return false;
    const bool free = lockNow(h);
    if (free) {
        OVERLAPPED ov{};
        UnlockFileEx(h, 0, 1, 0, &ov);
    }
    CloseHandle(h);
    return !free;
}
#else
bool ProcessLock::acquire(const QString& path) {
    release();
    ensureDir(QFileInfo(path).absolutePath());
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        return false;
    }
    handle_ = fd;
    return true;
}

void ProcessLock::release() {
    if (handle_ == kNone) return;
    ::flock(int(handle_), LOCK_UN);
    ::close(int(handle_));
    handle_ = kNone;
}

bool ProcessLock::heldElsewhere(const QString& path) {
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    const bool free = ::flock(fd, LOCK_EX | LOCK_NB) == 0;
    if (free) ::flock(fd, LOCK_UN);
    ::close(fd);
    return !free;
}
#endif

QJsonObject readJsonObject(const QString& path, bool* ok) {
    bool r = false;
    QByteArray data = readFile(path, &r);
    QJsonParseError err{};
    QJsonDocument doc = r ? QJsonDocument::fromJson(data, &err) : QJsonDocument();
    bool good = r && err.error == QJsonParseError::NoError && doc.isObject();
    if (ok) *ok = good;
    return good ? doc.object() : QJsonObject();
}

}  // namespace rk
