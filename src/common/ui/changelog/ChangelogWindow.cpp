#include "common/ui/changelog/ChangelogWindow.h"

#include <functional>

#include <QApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QHBoxLayout>
#include <QLabel>
#include <QMainWindow>
#include <QMetaObject>
#include <QPointer>
#include <QPushButton>
#include <QScreen>
#include <QTimer>
#include <QUuid>
#include <QVBoxLayout>

#include "common/ui/Theme.h"
#include "common/ui/changelog/ChangelogView.h"
#include "common/update/Updater.h"
#include "common/update/WhatsNew.h"
#include "common/util/ModuleLifetime.h"

namespace rk::ui {

using update::Updater;

namespace {

QPointer<ChangelogWindow> g_window;

// The host's main window: the active one when it is a main window, else the first visible one.
QWidget* hostWindow() {
    if (QWidget* a = QApplication::activeWindow(); a && qobject_cast<QMainWindow*>(a)) return a;
    const QWidgetList tops = QApplication::topLevelWidgets();
    for (QWidget* w : tops)
        if (w->isVisible() && qobject_cast<QMainWindow*>(w)) return w;
    return nullptr;
}

// `fn` once the host's main window shows with no dialog over it (the host's start dialogs, a license prompt); gives up
// after ten minutes.
void whenHostReady(const std::function<void()>& fn, int tries = 600) {
    QTimer::singleShot(tries == 600 ? 3000 : 1000, uiAnchor(), [fn, tries] {
        if (hostWindow() && !QApplication::activeModalWidget()) fn();
        else if (tries > 1) whenHostReady(fn, tries - 1);
    });
}

QString notesOrFallback(const QString& notes, const QString& version, const QUrl& page, const QString& error) {
    if (!notes.trimmed().isEmpty()) return notes;
    const QString why = error.isEmpty() ? QObject::tr("this build carries none") : error;
    return QObject::tr("The notes of Rikugan %1 are not available here (%2).\n\n[Read them on GitHub](%3)")
        .arg(version, why, page.toString(QUrl::FullyEncoded));
}

}  // namespace

ChangelogWindow::ChangelogWindow(QWidget* parent) : QDialog(parent) {
    setObjectName(QStringLiteral("rk_root"));
    setAttribute(Qt::WA_StyledBackground);
    setAttribute(Qt::WA_DeleteOnClose);
    setModal(false);
    auto* col = new QVBoxLayout(this);
    col->setContentsMargins(0, 0, 0, 0);
    col->setSpacing(0);
    auto* head = new QWidget(this);
    head->setObjectName(QStringLiteral("rk_changelog_head"));
    auto* headCol = new QVBoxLayout(head);
    headCol->setContentsMargins(22, 18, 22, 14);
    headCol->setSpacing(4);
    title_ = new QLabel(head);
    subtitle_ = new QLabel(head);
    subtitle_->setWordWrap(true);
    headCol->addWidget(title_);
    headCol->addWidget(subtitle_);
    col->addWidget(head);
    view_ = new ChangelogView(this);
    col->addWidget(view_, 1);
    auto* foot = new QWidget(this);
    foot->setObjectName(QStringLiteral("rk_changelog_foot"));
    auto* row = new QHBoxLayout(foot);
    row->setContentsMargins(16, 10, 16, 12);
    row->setSpacing(8);
    github_ = new QPushButton(tr("Open on GitHub"), foot);
    row->addWidget(github_);
    row->addStretch(1);
    later_ = new QPushButton(tr("Later"), foot);
    update_ = new QPushButton(tr("Update"), foot);
    update_->setProperty("rkPrimary", true);
    close_ = new QPushButton(tr("Close"), foot);
    close_->setProperty("rkPrimary", true);
    for (QPushButton* b : {github_, later_, update_, close_}) {
        b->setCursor(Qt::PointingHandCursor);
        b->setAutoDefault(false);
        if (b != github_) row->addWidget(b);
    }
    col->addWidget(foot);
    connect(github_, &QPushButton::clicked, this, [this] { QDesktopServices::openUrl(page_); });
    connect(close_, &QPushButton::clicked, this, &QDialog::close);
    connect(later_, &QPushButton::clicked, this, [this] {
        Updater::instance().later();
        close();
    });
    connect(update_, &QPushButton::clicked, this, [this] {
        Updater::instance().installAvailable();  // the panel's update line shows the progress
        close();
    });
    connect(&Updater::instance(), &Updater::changed, this, &ChangelogWindow::sync);
    connect(&ThemeNotifier::instance(), &ThemeNotifier::changed, this, &ChangelogWindow::restyle);
    restyle();
}

void ChangelogWindow::restyle() {
    const Theme& t = theme();
    setStyleSheet(themeStylesheet() +
                  QStringLiteral("#rk_root { background: %1; } #rk_changelog_head { background: %2; border-bottom: 1px solid %3; }"
                                 "#rk_changelog_foot { background: %2; border-top: 1px solid %3; }")
                      .arg(t.bg.name(), t.bg2.name(), t.line.name()));
    QFont big = t.uiBold;
    big.setPointSizeF(big.pointSizeF() * 1.45);
    title_->setFont(big);
    subtitle_->setFont(t.ui);
    QPalette pal = subtitle_->palette();
    pal.setColor(QPalette::WindowText, t.fg2);
    subtitle_->setPalette(pal);
    pal = title_->palette();
    pal.setColor(QPalette::WindowText, t.fg);
    title_->setPalette(pal);
}

ChangelogWindow* ChangelogWindow::instanceFor(QWidget* near) {
    if (g_window) return g_window;
    QWidget* parent = near ? near->window() : hostWindow();
    auto* w = new ChangelogWindow(parent);
    g_window = w;
    // IDA unloads the plugin while its main window lives on: the window goes with the module
    QObject::connect(uiAnchor(), &QObject::destroyed, w, [w] { delete w; });
    QSize size(980, 820);
    if (parent) size = size.boundedTo(parent->size() * 0.8);
    else if (const QScreen* s = QApplication::primaryScreen()) size = size.boundedTo(s->availableSize() * 0.8);
    w->resize(size.expandedTo(QSize(560, 420)));
    return w;
}

void ChangelogWindow::present(const QString& version, const QUrl& page, bool release) {
    version_ = version;
    page_ = page;
    release_ = release;
    setWindowTitle(tr("What's new in Rikugan %1").arg(version));
    title_->setText(tr("What's new in Rikugan %1").arg(version));
    sync();
    show();
    raise();
    activateWindow();
}

void ChangelogWindow::sync() {
    const Updater& u = Updater::instance();
    const bool offered = release_ && u.state() == Updater::State::Available && u.release().version == version_;
    QString sub;
    if (!release_) sub = tr("You are running this version.");
    else if (offered) sub = tr("Available now; you have Rikugan %1.").arg(update::currentVersion());
    else if (u.state() == Updater::State::Installing && u.release().version == version_) sub = u.message();
    else if (u.state() == Updater::State::Installed && u.release().version == version_)
        sub = tr("Installed. Restart %1 to use it.").arg(update::hostName(u.package()));
    else sub = tr("You have Rikugan %1.").arg(update::currentVersion());
    subtitle_->setText(sub);
    later_->setVisible(offered);
    update_->setVisible(offered);
    close_->setVisible(!offered);
    (offered ? update_ : close_)->setDefault(true);
}

ChangelogWindow* ChangelogWindow::showInstalled(QWidget* near) {
    ChangelogWindow* w = instanceFor(near);
    const QString version = update::currentVersion();
    if (w->version_ != version || w->release_) {
        const QUrl page = update::releasePage(version);
        w->view_->setNotes(notesOrFallback(update::installedNotes(), version, page, {}));
        w->present(version, page, false);
    } else {
        w->show();
        w->raise();
        w->activateWindow();
    }
    return w;
}

ChangelogWindow* ChangelogWindow::showRelease(const update::Release& release, QWidget* near) {
    ChangelogWindow* w = instanceFor(near);
    if (w->version_ == release.version && w->release_) {
        w->show();
        w->raise();
        w->activateWindow();
        return w;
    }
    w->view_->setNotes(tr("Loading the notes of Rikugan %1\u2026").arg(release.version));
    w->present(release.version, release.page, true);
    QPointer<ChangelogWindow> self(w);
    const QString work = QDir(QDir::tempPath()).filePath(QStringLiteral("rikugan-notes-") +
                                                         QUuid::createUuid().toString(QUuid::Id128).left(12) + QStringLiteral(".md"));
    spawnThread([self, release, work] {
        QString error;
        QString text;
        if (update::download(release.notes, work, &error)) {
            QFile f(work);
            if (f.open(QIODevice::ReadOnly)) text = QString::fromUtf8(f.read(1 << 20));
        }
        QFile::remove(work);
        QMetaObject::invokeMethod(uiAnchor(), [self, release, text, error] {
            if (!self || self->version_ != release.version || !self->release_) return;
            self->view_->setNotes(notesOrFallback(text, release.version, release.page, error));
        }, Qt::QueuedConnection);
    });
    return w;
}

void ChangelogWindow::startAtLaunch(bool installedDue) {
    static bool started = false;
    if (started || !qobject_cast<QApplication*>(QCoreApplication::instance())) return;
    started = true;
    QObject::connect(&Updater::instance(), &Updater::changed, uiAnchor(), [] {
        const Updater& u = Updater::instance();
        if (u.state() != Updater::State::Available || u.dismissed() || !update::takeOfferedNotes(u.release().version)) return;
        const update::Release r = u.release();
        whenHostReady([r] { showRelease(r); });
    });
    if (installedDue && !update::installedNotes().isEmpty()) whenHostReady([] { showInstalled(); });
}

}  // namespace rk::ui
