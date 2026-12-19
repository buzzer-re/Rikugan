#pragma once
// What's new in Rikugan: a release's notes with their pictures (ChangelogView), over the host's main window. It pops up
// by itself once per version (update/WhatsNew.h): the running version's notes the first time it starts after an update,
// and a newer release's notes, with Update and Later, the first time the updater offers it. Ctrl+K › What's new and the
// update line's Release notes open it too. One window at a time, never modal; deleted when closed and at unload. UI
// thread.
#include <QDialog>
#include <QUrl>

#include "common/update/Update.h"

QT_FORWARD_DECLARE_CLASS(QLabel)
QT_FORWARD_DECLARE_CLASS(QPushButton)

namespace rk::ui {

class ChangelogView;

class ChangelogWindow : public QDialog {
    Q_OBJECT
public:
    // The running version's notes. `near`: a widget of the window to show it over (default: the host's main window).
    static ChangelogWindow* showInstalled(QWidget* near = nullptr);
    // A newer release's notes, downloaded from the release (Release::notes).
    static ChangelogWindow* showRelease(const update::Release& release, QWidget* near = nullptr);
    // Plugin init, after Updater::start(): pops up this version's notes when `installedDue` (takeInstalledNotes()) once
    // the host's main window shows with no dialog over it, and a newer release's notes the first time it is offered.
    static void startAtLaunch(bool installedDue);

    ChangelogView* view() const { return view_; }
    QString version() const { return version_; }

private:
    explicit ChangelogWindow(QWidget* parent);
    static ChangelogWindow* instanceFor(QWidget* near);
    void present(const QString& version, const QUrl& page, bool release);
    void sync();
    void restyle();

    QString version_;
    QUrl page_;
    bool release_ = false;  // a release's notes from GitHub (else the running version's, compiled in)
    QLabel* title_ = nullptr;
    QLabel* subtitle_ = nullptr;
    ChangelogView* view_ = nullptr;
    QPushButton* github_ = nullptr;
    QPushButton* later_ = nullptr;
    QPushButton* update_ = nullptr;
    QPushButton* close_ = nullptr;
};

}  // namespace rk::ui
