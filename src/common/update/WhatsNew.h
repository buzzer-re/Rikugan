#pragma once
// The release notes the What's new window (ui/changelog/ChangelogWindow.h) pops up, each once: those of the version now
// running, the first time it starts after an update (or after an earlier Rikugan, which kept no record), and those of a
// newer release, the first time the updater offers it. ~/.rikugan/update.json remembers both ("notesSeen",
// "notesOffered").
#include <QString>
#include <QUrl>

namespace rk::update {

// This version's notes (docs/releases/v<version>.md, compiled into the plugin); empty when the build has none.
QString installedNotes();
// The GitHub page of a release: <releases>/tag/v<version>.
QUrl releasePage(const QString& version);

// Whether a start of `current` shows its notes: when the version that last started differs from it. With no record,
// only when an earlier Rikugan left its folder (2.0 recorded nothing): a first install shows none.
bool notesDue(const QString& lastSeen, const QString& current, bool earlierInstall);

// Plugin init, before anything creates ~/.rikugan: notesDue() for this start; this version is recorded as seen.
bool takeInstalledNotes();

// True the first time a newer release's notes are offered (recorded), false every time after.
bool takeOfferedNotes(const QString& version);

}  // namespace rk::update
