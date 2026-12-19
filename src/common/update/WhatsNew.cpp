#include "common/update/WhatsNew.h"

#include <QDir>
#include <QJsonObject>

#include "common/config/Paths.h"
#include "common/update/Update.h"
#include "common/util/Embedded.h"
#include "common/util/Files.h"

namespace rk::update {

namespace {

QString statePath() { return paths::home() + QStringLiteral("/update.json"); }

// Sets `key` to `value` in update.json; false when it already was.
bool record(const QString& key, const QString& value) {
    QJsonObject o = readJsonObject(statePath());
    if (o.value(key).toString() == value) return false;
    o.insert(key, value);
    writeFileAtomic(statePath(), compactJson(o));
    return true;
}

}  // namespace

QString installedNotes() {
    return embeddedText(QStringLiteral("docs/releases/v%1.md").arg(currentVersion()).toStdString());
}

QUrl releasePage(const QString& version) {
    QUrl u = releasesUrl();
    u.setPath(u.path() + QStringLiteral("/tag/v") + version);
    return u;
}

bool notesDue(const QString& lastSeen, const QString& current, bool earlierInstall) {
    if (lastSeen.isEmpty()) return earlierInstall;
    return lastSeen != current;
}

bool takeInstalledNotes() {
    const bool earlier = QDir(paths::home()).exists();
    const QString seen = readJsonObject(statePath()).value(QStringLiteral("notesSeen")).toString();
    const QString current = currentVersion();
    const bool due = notesDue(seen, current, earlier);
    if (seen != current) record(QStringLiteral("notesSeen"), current);
    return due;
}

bool takeOfferedNotes(const QString& version) { return record(QStringLiteral("notesOffered"), version); }

}  // namespace rk::update
