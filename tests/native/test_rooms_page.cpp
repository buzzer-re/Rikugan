// The Rooms page as the user drives it (offscreen): the members panel beside a room's messages (each member's state and
// its waiting messages), a member's menu (Open chat turns the panel to that chat, of any open database; Remove takes
// it out of room.json), the invite picker (nothing ticked at first, Select all / none, what OK says, members fixed),
// check boxes that draw in a dark palette as in a light one, the note under the composer, the messages following
// their end, "@" completing members in the composer, mentions and direct messages in the stream. Screenshots of the
// page, both pickers, the mention list and a conversation in a dark palette go to /tmp/rooms-ui for review.
#include <QAction>
#include <QApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTextDocument>
#include <QToolButton>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QtTest>

#include "FakeHost.h"
#include "TestEnv.h"
#include "common/agent/ChatIndex.h"
#include "common/agent/ChatSession.h"
#include "common/agent/Databases.h"
#include "common/agent/DbContext.h"
#include "common/agent/IrcBridge.h"
#include "common/agent/Rooms.h"
#include "common/ui/ChatHub.h"
#include "common/ui/PanelCore.h"
#include "common/ui/Theme.h"
#include "common/ui/console/Palette.h"
#include "common/ui/rooms/RoomInviteDialog.h"
#include "common/ui/rooms/RoomLook.h"
#include "common/ui/rooms/RoomMembersPanel.h"
#include "common/ui/rooms/RoomsPage.h"
#include "common/ui/transcript/TranscriptModel.h"
#include "common/ui/transcript/TranscriptView.h"

namespace {

class PageHost : public rktest::FakeHost {
public:
    explicit PageHost(QString id) : id_(std::move(id)) {}
    QString databaseInstanceId() override { return id_; }

private:
    QString id_;
};

const QString kShots = QStringLiteral("/tmp/rooms-ui");
constexpr auto kRoom = "loader-family";

QPalette darkPalette() {
    QPalette p;
    const QColor window("#1f2023"), base("#17181a"), text("#d8dadf"), button("#2b2d31"), muted("#6c7079");
    for (const QPalette::ColorGroup g : {QPalette::Active, QPalette::Inactive, QPalette::Disabled}) {
        const bool off = g == QPalette::Disabled;
        p.setColor(g, QPalette::Window, window);
        p.setColor(g, QPalette::WindowText, off ? muted : text);
        p.setColor(g, QPalette::Base, base);
        p.setColor(g, QPalette::AlternateBase, window);
        p.setColor(g, QPalette::Text, off ? muted : text);
        p.setColor(g, QPalette::Button, button);
        p.setColor(g, QPalette::ButtonText, off ? muted : text);
        p.setColor(g, QPalette::Highlight, QColor("#3d6fb4"));
        p.setColor(g, QPalette::HighlightedText, Qt::white);
        p.setColor(g, QPalette::ToolTipBase, window);
        p.setColor(g, QPalette::ToolTipText, text);
        p.setColor(g, QPalette::PlaceholderText, muted);
        p.setColor(g, QPalette::Mid, QColor("#3a3c41"));
        p.setColor(g, QPalette::Dark, QColor("#111214"));
        p.setColor(g, QPalette::Light, QColor("#45484e"));
    }
    return p;
}

// The app in a palette, its theme derived from it, until the scope ends.
class PaletteScope {
public:
    explicit PaletteScope(const QPalette& p) : saved_(QApplication::palette()) {
        QApplication::setPalette(p);
        rk::ui::refreshTheme();
    }
    ~PaletteScope() {
        QApplication::setPalette(saved_);
        rk::ui::refreshTheme();
    }

private:
    QPalette saved_;
};

// The panel's top level as the plugin has it: "rk_root" with the theme's stylesheet.
struct Root {
    QWidget widget;
    explicit Root(QWidget* child) {
        widget.setObjectName(QStringLiteral("rk_root"));
        widget.setStyleSheet(rk::ui::themeStylesheet());
        auto* l = new QVBoxLayout(&widget);
        l->setContentsMargins(0, 0, 0, 0);
        l->addWidget(child);
    }
};

rk::ui::RoomInviteDialog* openPicker(QWidget* page) {
    for (auto* d : page->findChildren<rk::ui::RoomInviteDialog*>())
        if (d->isVisible()) return d;
    return nullptr;
}

QStringList chatsOf(const QList<rk::RoomMember>& members) {
    QStringList out;
    for (const rk::RoomMember& m : members) out << m.db + '/' + m.chat;
    out.sort();
    return out;
}

QStringList everyChat() { return chatsOf(rk::irc::openChats()); }

QStringList chosenChats(const rk::ui::RoomInviteDialog* picker) {
    QStringList out;
    for (const auto& [db, chat] : picker->chosen()) out << db + '/' + chat;
    out.sort();
    return out;
}

// Every chat row of a picker.
QList<QTreeWidgetItem*> chatRows(QTreeWidget* list) {
    QList<QTreeWidgetItem*> out;
    for (QTreeWidgetItemIterator it(list); *it; ++it)
        if ((*it)->parent()) out << *it;
    return out;
}

QTreeWidgetItem* rowOf(QTreeWidget* list, const QString& chatId) {
    for (QTreeWidgetItem* item : chatRows(list))
        if (item->data(0, Qt::UserRole + 1).toString() == chatId) return item;
    return nullptr;
}

void save(QWidget* w, const QString& name) {
    QDir().mkpath(kShots);
    QVERIFY(w->grab().save(kShots + '/' + name));
}

// The members panel's row of `handle`, -1 when there is none.
int memberRow(rk::ui::RoomMembersPanel* panel, const QString& handle) {
    const QStringList rows = panel->rows();
    for (int i = 0; i < rows.size(); ++i)
        if (rows[i].startsWith(handle + QStringLiteral(" \u2014 "))) return i;
    return -1;
}

}  // namespace

class RoomsPageTest : public QObject {
    Q_OBJECT

    QTemporaryDir dir;
    std::shared_ptr<rk::DbContext> a, b;
    rk::RoomMember online, offline, runner, lost, deleted;

    std::shared_ptr<rk::DbContext> makeDb(const QString& id, const QString& file) {
        auto h = std::make_unique<PageHost>(id);
        h->dbPath = dir.filePath(file);
        return rk::DbContext::create(std::move(h));
    }

    // A chat with a title (a used one: it can be invited), as a room member with its handle.
    static rk::RoomMember usedChat(const std::shared_ptr<rk::DbContext>& db, const QString& title) {
        rk::ChatEntry e = db->chats->create();
        e.title = title;
        db->chats->update(e);
        return *rk::irc::memberOf(db->dbId, e.chatId);
    }

    static rk::ChatSession* sessionOf(const rk::RoomMember& m) { return rk::ui::ChatHub::instance().chats(m.db).value(m.chat).session; }

    // A page showing the room, its members read.
    static void showRoom(rk::ui::RoomsPage& page, const QString& id) {
        page.resize(1180, 720);
        page.show();
        page.setShown(true);
        QVERIFY(rktest::waitFor([&] {
            page.selectRoom(id);
            return page.selectedRoom() == id;
        }, 5000));
    }

    // A message in `room` as `from` wrote it, stored only: no chat is woken. Its id, or the error.
    static QString store(const QString& room, const QString& from, const QString& body, const QString& type = "post", const QString& to = {}) {
        rk::RoomMessage m;
        m.room = room;
        m.from = from;
        m.body = body;
        m.type = type;
        m.to = to;
        QString error;
        const std::optional<rk::RoomMessage> posted = rk::RoomStore::instance().post(m, &error);
        return posted ? posted->id : error;
    }

    // A page in a dark palette as the plugin has it, showing `id`.
    static void showDark(rk::ui::RoomsPage* page, Root& root, const QString& id) {
        root.widget.resize(1180, 720);
        root.widget.show();
        page->setShown(true);
        QVERIFY(rktest::waitFor([&] {
            page->selectRoom(id);
            return page->selectedRoom() == id;
        }, 5000));
    }

    static QString roomJson(const QString& dirPath, const QString& id) {
        QFile f(dirPath + "/rooms/" + id + "/room.json");
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    }

private Q_SLOTS:
    void initTestCase() {
        QVERIFY(dir.isValid());
        rk::RoomStore::instance().setRoot(dir.filePath("rooms"));
        // the bridge is on where the host holds several databases
        rk::databases::setTabOpener([](const QString&, const std::shared_ptr<rk::CancelToken>&, QString*) { return nullptr; });
        a = makeDb("rooms-page-a", "alpha.bndb");
        b = makeDb("rooms-page-b", "beta.bndb");
        rk::ui::ChatHub& hub = rk::ui::ChatHub::instance();

        online = usedChat(a, "Unpack the loader stub");
        runner = usedChat(a, "Decrypt the config blob");
        offline = usedChat(b, "Trace the C2 protocol");
        deleted = usedChat(b, "Old scratch notes");
        {
            auto gone = makeDb("rooms-page-gone", "gamma.bndb");
            lost = usedChat(gone, "Patch the license check");
            gone->stopBackgroundWork();
        }
        b->chats->remove(deleted.chat);  // once every handle is given: a deleted chat's may be given again
        QVERIFY(rktest::waitFor([] { return !rk::databases::find("rooms-page-gone"); }, 5000));
        hub.add(a, *a->chats->find(online.chat)).session->ensureOpen();
        hub.add(a, *a->chats->find(runner.chat));
        QVERIFY(rktest::waitFor([&] { return rk::irc::stateOf(online) == rk::irc::MemberState::Open; }, 10000));

        QString error;
        QVERIFY2(rk::RoomStore::instance().create(kRoom, "you", {online, runner, offline, lost, deleted}, &error), qPrintable(error));
        const auto post = [&](const QString& from, const QString& body, const QString& replyTo = {}) {
            rk::RoomMessage m;
            m.room = kRoom;
            m.from = from;
            m.body = body;
            m.replyTo = replyTo;
            if (!replyTo.isEmpty()) m.type = QStringLiteral("answer");
            const std::optional<rk::RoomMessage> posted = rk::RoomStore::instance().post(m, &error);
            return posted ? posted->id : QString();
        };
        post(online.name, "The loader's stub at 0x401a20 XORs the next stage with 0x5A, then jumps to it.");
        const QString question = post("you", "Does the config blob in alpha use the same key?");
        post(runner.name, "Not the same: it derives the key from the volume serial. Decrypting it now.", question);
        // the open chats have had them (delivered when they came); the others have them waiting
        const qint64 last = rk::RoomStore::instance().messages(kRoom, 1).first().ts;
        rk::RoomStore::instance().markDelivered(kRoom, online.db, online.chat, last);
        rk::RoomStore::instance().markDelivered(kRoom, runner.db, runner.chat, last);
    }

    void cleanupTestCase() {
        rk::ui::ChatHub::instance().closeDatabase(a->dbId);
        rk::ui::ChatHub::instance().closeDatabase(b->dbId);
        rk::databases::setTabOpener(nullptr);
        rk::RoomStore::instance().setRoot({});
    }

    // Each member with where it is now and what waits for it; you first. The page as the user sees it while one
    // member works, in a dark palette.
    void membersShowStateAndWaiting() {
        rk::ChatSession* busy = sessionOf(runner);
        QVERIFY(busy);
        busy->sendPrompt(R"(batch:[["slow_tool",{}]])");
        QVERIFY(rktest::waitFor([&] { return rk::irc::stateOf(runner) == rk::irc::MemberState::Running; }, 10000));

        const PaletteScope dark(darkPalette());
        auto* page = new rk::ui::RoomsPage;
        Root root(page);
        root.widget.resize(1180, 720);
        root.widget.show();
        page->setShown(true);
        QVERIFY(rktest::waitFor([&] {
            page->selectRoom(kRoom);
            return page->selectedRoom() == QLatin1String(kRoom);
        }, 5000));
        auto* panel = page->findChild<rk::ui::RoomMembersPanel*>();
        QVERIFY(panel && panel->isVisible());
        // the run's start reaches the page through the hub's signals
        QVERIFY2(rktest::waitFor([&] { return panel->rows().size() == 6 && panel->rows().join('\n').contains(runner.name + " \u2014 Working"); }, 5000),
                 qPrintable(panel->rows().join('\n')));
        const QStringList rows = panel->rows();
        QVERIFY2(rows.first().startsWith("You \u2014 "), qPrintable(rows.first()));
        const auto row = [&](const rk::RoomMember& m) { return rows.value(memberRow(panel, m.name)); };
        QCOMPARE(row(online), online.name + " \u2014 Online \u2014 Unpack the loader stub \u00b7 alpha.bndb");
        QCOMPARE(row(runner), runner.name + " \u2014 Working \u2014 Decrypt the config blob \u00b7 alpha.bndb");
        QCOMPARE(row(offline), offline.name + " \u2014 Offline \u2014 Trace the C2 protocol \u00b7 beta.bndb \u2014 3 waiting");
        QCOMPARE(row(lost), lost.name + " \u2014 Database closed \u2014 Patch the license check \u00b7 gamma.bndb \u2014 3 waiting");
        QCOMPARE(row(deleted), deleted.name + " \u2014 Chat deleted \u2014 Old scratch notes \u00b7 beta.bndb");
        QVERIFY(page->findChild<QToolButton*>("roomsMembersButton")->text().contains("6"));
        QTest::qWait(150);  // laid out
        save(&root.widget, "rooms-page.png");

        busy->stop();
        QVERIFY2(rktest::waitFor([&] { return panel->rows().join('\n').contains(runner.name + " \u2014 Online"); }, 15000),
                 qPrintable(panel->rows().join('\n')));
        QVERIFY(rktest::waitFor([&] { return !busy->busy(); }, 10000));
    }

    // + New room with every chat makes a room of exactly the open chats; a one-chat room's Invite… adds the rest, its
    // member checked and fixed and not chosen again; the members panel lists each handle with its database.
    void newRoomAndInvite() {
        rk::ui::RoomsPage page;
        showRoom(page, kRoom);
        const QStringList every = everyChat();
        QVERIFY2(every.size() >= 3, qPrintable(every.join(',')));
        page.findChild<QToolButton*>("roomsNew")->click();
        rk::ui::RoomInviteDialog* picker = openPicker(&page);
        QVERIFY(picker);
        QCOMPARE(picker->windowTitle(), QString("New room"));
        auto* ok = picker->findChild<QPushButton*>("roomsInviteOk");
        QVERIFY(picker->chosen().isEmpty());  // the user ticks the chats: none at first
        QCOMPARE(ok->text(), QString("Create room"));
        picker->findChild<QPushButton*>("roomsInviteSelectAll")->click();
        QCOMPARE(chosenChats(picker), every);
        QCOMPARE(ok->text(), QString("Create room with %1 chats").arg(every.size()));
        QVERIFY(!ok->isEnabled());  // no name yet
        picker->findChild<QLineEdit*>("roomsInviteName")->setText("All Hands");
        QVERIFY(ok->isEnabled());
        ok->click();
        std::optional<rk::RoomInfo> info = rk::RoomStore::instance().room("all-hands");
        QVERIFY(info);
        QCOMPARE(chatsOf(info->members), every);
        QCOMPARE(info->createdBy, QString("you"));
        QVERIFY(rktest::waitFor([&] { return page.selectedRoom() == QLatin1String("all-hands"); }, 5000));
        auto* panel = page.findChild<rk::ui::RoomMembersPanel*>();
        QVERIFY2(rktest::waitFor([&] {
                     const QString rows = panel->rows().join('\n');
                     return rows.contains(offline.name + " \u2014 Offline \u2014 Trace the C2 protocol \u00b7 beta.bndb") &&
                            rows.contains(online.name + " \u2014 Online \u2014 Unpack the loader stub \u00b7 alpha.bndb");
                 }, 5000),
                 qPrintable(panel->rows().join('\n')));
        QVERIFY(page.noteText().contains(QString("Created #all-hands with %1 chats").arg(every.size())));

        // a room of one chat, then Invite… brings in the rest
        page.findChild<QToolButton*>("roomsNew")->click();
        picker = openPicker(&page);
        QVERIFY(picker);
        picker->findChild<QLineEdit*>("roomsInviteName")->setText("pair-up");
        QVERIFY(picker->chosen().isEmpty());
        QVERIFY(!picker->findChild<QPushButton*>("roomsInviteOk")->isEnabled());  // named, but no chat ticked
        auto* list = picker->findChild<QTreeWidget*>("roomsInviteList");
        rowOf(list, offline.chat)->setCheckState(0, Qt::Checked);
        QVERIFY(picker->chosen() == (QList<QPair<QString, QString>>{{offline.db, offline.chat}}));
        ok = picker->findChild<QPushButton*>("roomsInviteOk");
        QCOMPARE(ok->text(), QString("Create room with 1 chat"));
        ok->click();
        QCOMPARE(rk::RoomStore::instance().room("pair-up")->members.size(), 1);
        QVERIFY(rktest::waitFor([&] { return page.selectedRoom() == QLatin1String("pair-up"); }, 5000));
        page.findChild<QToolButton*>("roomsInvite")->click();
        picker = openPicker(&page);
        QVERIFY(picker);
        QCOMPARE(picker->windowTitle(), QString("Invite to #pair-up"));
        list = picker->findChild<QTreeWidget*>("roomsInviteList");
        QTreeWidgetItem* member = rowOf(list, offline.chat);
        QVERIFY(member && member->checkState(0) == Qt::Checked && !(member->flags() & Qt::ItemIsEnabled));
        QCOMPARE(member->text(2), QString("already in the room"));
        QVERIFY(picker->chosen().isEmpty());
        picker->findChild<QPushButton*>("roomsInviteSelectAll")->click();
        QCOMPARE(int(picker->chosen().size()), int(every.size()) - 1);  // the member is not chosen again
        ok = picker->findChild<QPushButton*>("roomsInviteOk");
        QCOMPARE(ok->text(), QString("Invite %1 chats").arg(every.size() - 1));
        ok->click();
        info = rk::RoomStore::instance().room("pair-up");
        QCOMPARE(chatsOf(info->members), every);
        QVERIFY2(page.noteText().startsWith(QString("Invited %1 chats into #pair-up").arg(every.size() - 1)), qPrintable(page.noteText()));
    }

    // Select all / Select none (the chats the filter shows), what OK says and when it is off; members fixed. Both
    // pickers in a dark palette for review.
    void pickerButtonsAndOk() {
        const PaletteScope dark(darkPalette());
        auto* page = new rk::ui::RoomsPage;
        Root root(page);
        root.widget.resize(1180, 720);
        root.widget.show();
        page->setShown(true);
        QVERIFY(rktest::waitFor([&] {
            page->selectRoom(kRoom);
            return page->selectedRoom() == QLatin1String(kRoom);
        }, 5000));
        const QStringList every = everyChat();

        page->findChild<QToolButton*>("roomsNew")->click();
        rk::ui::RoomInviteDialog* picker = openPicker(page);
        QVERIFY(picker);
        auto* ok = picker->findChild<QPushButton*>("roomsInviteOk");
        auto* all = picker->findChild<QPushButton*>("roomsInviteSelectAll");
        auto* none = picker->findChild<QPushButton*>("roomsInviteSelectNone");
        auto* list = picker->findChild<QTreeWidget*>("roomsInviteList");
        picker->findChild<QLineEdit*>("roomsInviteName")->setText("triage");
        QVERIFY(picker->chosen().isEmpty());  // none at first
        QCOMPARE(ok->text(), QString("Create room"));
        QVERIFY(!ok->isEnabled());  // a room needs a chat besides you
        QCOMPARE(ok->toolTip(), QString("Check the chats to put in the room"));
        all->click();
        QCOMPARE(int(picker->chosen().size()), int(every.size()));
        // the filter narrows what Select none touches
        auto* filter = picker->findChild<QLineEdit*>("roomsInviteFilter");
        filter->setText("c2 PROTOCOL");
        int shown = 0;
        for (QTreeWidgetItem* item : chatRows(list)) shown += item->isHidden() ? 0 : 1;
        QCOMPARE(shown, 1);
        QVERIFY(!rowOf(list, offline.chat)->isHidden());
        none->click();
        QCOMPARE(int(picker->chosen().size()), int(every.size()) - 1);
        QCOMPARE(ok->text(), QString("Create room with %1 chats").arg(every.size() - 1));
        filter->clear();
        QVERIFY(!rowOf(list, online.chat)->isHidden());
        rowOf(list, runner.chat)->setCheckState(0, Qt::Unchecked);
        QTest::qWait(100);
        save(picker, "invite-new-room.png");
        picker->reject();

        page->findChild<QToolButton*>("roomsInvite")->click();
        picker = openPicker(page);
        QVERIFY(picker);
        ok = picker->findChild<QPushButton*>("roomsInviteOk");
        list = picker->findChild<QTreeWidget*>("roomsInviteList");
        // the room's members show checked, fixed and said to be in it; nothing else is ticked at first
        for (const rk::RoomMember& m : {online, runner, offline}) {
            QTreeWidgetItem* item = rowOf(list, m.chat);
            QVERIFY2(item && item->checkState(0) == Qt::Checked && !(item->flags() & Qt::ItemIsEnabled), qPrintable(m.name));
            QCOMPARE(item->text(2), QString("already in the room"));
        }
        QVERIFY(picker->chosen().isEmpty());
        QCOMPARE(ok->text(), QString("Invite"));
        QVERIFY(!ok->isEnabled());
        const int outside = int(every.size()) - 3;
        picker->findChild<QPushButton*>("roomsInviteSelectAll")->click();
        QCOMPARE(int(picker->chosen().size()), outside);
        if (outside) QCOMPARE(ok->text(), outside == 1 ? QString("Invite 1 chat") : QString("Invite %1 chats").arg(outside));
        picker->findChild<QPushButton*>("roomsInviteSelectNone")->click();
        QCOMPARE(ok->text(), QString("Invite"));
        QVERIFY(!ok->isEnabled());
        for (const rk::RoomMember& m : {online, runner, offline}) QVERIFY(rowOf(list, m.chat)->checkState(0) == Qt::Checked);
        picker->findChild<QPushButton*>("roomsInviteSelectAll")->click();
        QCOMPARE(ok->isEnabled(), outside > 0);
        QTest::qWait(100);
        save(picker, "invite-to-room.png");
        picker->reject();
    }

    // A checked box and an unchecked one look different, and the unchecked one stands out from the row, in a dark
    // palette as in a light one (the host style's box outline vanishes on a dark base).
    void checkBoxesDraw() {
        for (const bool darkMode : {true, false}) {
            const PaletteScope scope(darkMode ? darkPalette() : QPalette(QColor("#efefef"), QColor("#ffffff")));
            QVERIFY(rk::ui::theme().dark == darkMode);
            auto* host = new QWidget;
            Root root(host);
            root.widget.resize(700, 500);
            root.widget.show();
            rk::ui::RoomInviteDialog picker(nullptr, host);
            picker.show();
            auto* list = picker.findChild<QTreeWidget*>("roomsInviteList");
            picker.findChild<QPushButton*>("roomsInviteSelectNone")->click();
            QTreeWidgetItem* on = rowOf(list, online.chat);
            QTreeWidgetItem* off = rowOf(list, offline.chat);
            on->setCheckState(0, Qt::Checked);
            QTest::qWait(50);
            const QImage view = list->viewport()->grab().toImage();
            const auto indicator = [&](QTreeWidgetItem* item) {
                const QRect r = list->visualItemRect(item);
                return view.copy(QRect(r.left(), r.top(), 20, r.height()));
            };
            const QImage checked = indicator(on), unchecked = indicator(off);
            QVERIFY(checked != unchecked);
            // the unchecked box: pixels well apart from the row's background
            const QColor bg = unchecked.pixelColor(0, 0);
            int strong = 0;
            for (int y = 0; y < unchecked.height(); ++y)
                for (int x = 0; x < unchecked.width(); ++x) {
                    const QColor c = unchecked.pixelColor(x, y);
                    if (std::abs(c.red() - bg.red()) + std::abs(c.green() - bg.green()) + std::abs(c.blue() - bg.blue()) > 120) ++strong;
                }
            QVERIFY2(strong >= 12, qPrintable(QString("%1 palette: %2 box pixels").arg(darkMode ? "dark" : "light").arg(strong)));
        }
    }

    // Open chat (double click or the menu) turns the panel to that chat, of another open database too, and leaves the
    // page; a member whose database is closed cannot be opened.
    void openChatTurnsThePanel() {
        rk::PanelCore panel;
        panel.resize(1300, 760);
        panel.show();
        panel.setDatabase(a);
        Q_EMIT panel.findChild<rk::ui::TranscriptView*>()->openRequested(QStringLiteral("room"), QString::fromLatin1(kRoom));
        auto* page = panel.findChild<rk::ui::RoomsPage*>();
        QVERIFY(page && page->isVisibleTo(&panel));
        QVERIFY(rktest::waitFor([&] { return page->selectedRoom() == QLatin1String(kRoom); }, 5000));
        auto* members = page->findChild<rk::ui::RoomMembersPanel*>();
        auto* list = members->findChild<QListWidget*>("roomsMemberList");
        QVERIFY(rktest::waitFor([&] { return memberRow(members, lost.name) > 0; }, 5000));
        QSignalSpy open(page, &rk::ui::RoomsPage::openChatRequested);

        // the closed database's member: Open chat is off, a double click does nothing
        QListWidgetItem* item = list->item(memberRow(members, lost.name));
        Q_EMIT list->customContextMenuRequested(list->visualItemRect(item).center());
        auto* menu = members->findChild<QMenu*>("roomsMemberMenu");
        QVERIFY(menu);
        QVERIFY(!menu->findChild<QAction*>("roomsMemberOpen")->isEnabled());
        menu->close();
        Q_EMIT list->itemDoubleClicked(item);
        QCOMPARE(open.count(), 0);

        // another database's chat, by double click
        item = list->item(memberRow(members, offline.name));
        Q_EMIT list->itemDoubleClicked(item);
        QCOMPARE(open.count(), 1);
        QCOMPARE(open.first(), (QList<QVariant>{offline.db, offline.chat}));
        QCOMPARE(panel.database(), b);
        QVERIFY(rktest::waitFor([&] { return !page->isVisibleTo(&panel); }, 5000));
        rk::ui::TranscriptModel* shown = panel.findChild<rk::ui::TranscriptView*>()->transcriptModel();
        QVERIFY(shown && shown->chat());
        QCOMPARE(shown->chat()->chatId(), offline.chat);

        // this database's chat, by the menu
        Q_EMIT panel.findChild<rk::ui::TranscriptView*>()->openRequested(QStringLiteral("room"), QString::fromLatin1(kRoom));
        QVERIFY(page->isVisibleTo(&panel));
        QVERIFY(rktest::waitFor([&] { return memberRow(members, online.name) > 0; }, 5000));
        item = list->item(memberRow(members, online.name));
        Q_EMIT list->customContextMenuRequested(list->visualItemRect(item).center());
        menu = nullptr;
        for (QMenu* m : members->findChildren<QMenu*>("roomsMemberMenu"))
            if (m->isVisible()) menu = m;
        QVERIFY(menu);
        menu->findChild<QAction*>("roomsMemberOpen")->trigger();
        menu->close();
        QCOMPARE(panel.database(), a);
        QVERIFY(!page->isVisibleTo(&panel));
        QCOMPARE(panel.findChild<rk::ui::TranscriptView*>()->transcriptModel()->chat()->chatId(), online.chat);
        panel.setDatabase(nullptr);
    }

    // A narrow page (Binary Ninja's sidebar) keeps the conversation and hides the members until Members shows them.
    void narrowPageHidesMembers() {
        rk::ui::RoomsPage page;
        showRoom(page, kRoom);
        auto* members = page.findChild<rk::ui::RoomMembersPanel*>();
        auto* button = page.findChild<QToolButton*>("roomsMembersButton");
        QVERIFY(members->isVisible() && button->isChecked());
        page.resize(520, 700);
        QVERIFY(rktest::waitFor([&] { return !members->isVisible(); }, 2000));
        QVERIFY(!button->isChecked());
        button->click();
        QVERIFY(members->isVisible());
        page.resize(1180, 720);
        QVERIFY(rktest::waitFor([&] { return page.width() == 1180; }, 2000));
        QVERIFY(members->isVisible());
    }

    // Remove from room… asks, then the chat is out of room.json; the panel and the note say who left.
    void removeFromTheMenu() {
        rk::ui::RoomsPage page;
        showRoom(page, kRoom);
        auto* members = page.findChild<rk::ui::RoomMembersPanel*>();
        auto* list = members->findChild<QListWidget*>("roomsMemberList");
        QVERIFY(rktest::waitFor([&] { return memberRow(members, lost.name) > 0; }, 5000));
        QVERIFY(roomJson(dir.path(), kRoom).contains(lost.chat));

        // you are not removable: no menu
        Q_EMIT list->customContextMenuRequested(list->visualItemRect(list->item(0)).center());
        QVERIFY(!members->findChild<QMenu*>("roomsMemberMenu"));

        const auto removeVia = [&](bool confirm) {
            QListWidgetItem* item = list->item(memberRow(members, lost.name));
            Q_EMIT list->customContextMenuRequested(list->visualItemRect(item).center());
            QMenu* menu = nullptr;
            for (QMenu* m : members->findChildren<QMenu*>("roomsMemberMenu"))
                if (m->isVisible()) menu = m;
            QVERIFY(menu);
            menu->findChild<QAction*>("roomsMemberRemove")->trigger();
            menu->close();
            QMessageBox* box = nullptr;
            for (QMessageBox* m : page.findChildren<QMessageBox*>("roomsRemoveConfirm"))
                if (m->isVisible()) box = m;
            QVERIFY(box);
            QVERIFY2(box->text().contains(lost.name) && box->text().contains("#" + QString::fromLatin1(kRoom)), qPrintable(box->text()));
            if (confirm) box->findChild<QPushButton*>("roomsRemoveConfirmButton")->click();
            else box->button(QMessageBox::Cancel)->click();
        };
        removeVia(false);
        QVERIFY(roomJson(dir.path(), kRoom).contains(lost.chat));
        removeVia(true);
        QVERIFY(rktest::waitFor([&] { return memberRow(members, lost.name) < 0; }, 5000));
        QVERIFY2(!roomJson(dir.path(), kRoom).contains("\"" + lost.chat + "\""), qPrintable(roomJson(dir.path(), kRoom)));
        QVERIFY(!rk::RoomStore::instance().room(kRoom)->member(lost.db, lost.chat));
        QVERIFY2(page.noteText().startsWith("Removed " + lost.name + " from #" + QString::fromLatin1(kRoom)), qPrintable(page.noteText()));
        auto* notice = members->findChild<QLabel*>("roomsMembersNotice");
        QVERIFY(notice->isVisible() && notice->text() == lost.name + " was removed from the room.");
    }

    // The note under the composer says where a post went: delivered now, waiting for a chat to open, never.
    void noteSaysWhereThePostWent() {
        rk::ui::RoomsPage page;
        showRoom(page, kRoom);
        auto* input = page.findChild<QPlainTextEdit*>("roomsInput");
        input->setPlainText("Anyone seen the second stage's entry point?");
        page.findChild<QPushButton*>("roomsPost")->click();
        const QString note = page.noteText();
        QVERIFY2(note.startsWith("Delivered to "), qPrintable(note));
        QVERIFY2(note.contains("Not reached: " + deleted.name), qPrintable(note));
        QVERIFY2(rktest::waitFor([&] { return page.streamText().endsWith("You: Anyone seen the second stage's entry point?"); }, 5000),
                 qPrintable(page.streamText()));
        QTest::qWait(150);  // new rows show on the event loop's next turn
        save(&page, "rooms-page-after-post.png");
        // the chats woken by it settle before the next class
        for (const rk::RoomMember& m : {online, runner, offline})
            if (rk::ChatSession* s = sessionOf(m)) QVERIFY(rktest::waitFor([&] { return !s->busy(); }, 30000));
    }

    // The messages follow their end: after your post, and still when the bubbles grow later (a narrower page wraps
    // them taller). Scrolled up to read, another member's message leaves the view where it is; back at the end, the
    // next one is followed.
    void streamFollowsItsEnd() {
        QString error;
        QVERIFY2(rk::RoomStore::instance().create("long-thread", "you", {lost}, &error), qPrintable(error));
        const auto step = [](int i) {
            return QStringLiteral("Step %1: ").arg(i) +
                   QStringLiteral("The stub copies the next stage, fixes its imports and relocations, and checks the PE header. ").repeated(4).trimmed();
        };
        for (int i = 0; i < 24; ++i) store("long-thread", i % 2 ? QStringLiteral("you") : lost.name, step(i));
        rk::ui::RoomsPage page;
        showRoom(page, "long-thread");
        // Keep the members panel closed on both sides of the resize so it only narrows the conversation.
        page.findChild<QToolButton*>("roomsMembersButton")->setChecked(false);
        auto* scroll = page.findChild<QScrollArea*>("roomsScroll");
        QScrollBar* bar = scroll->verticalScrollBar();
        const auto where = [&] { return QString("%1 of %2").arg(bar->value()).arg(bar->maximum()); };
        const auto atEnd = [&] { return bar->maximum() > 0 && bar->value() == bar->maximum(); };
        const auto bottom = [&](const QLabel* bubble) {
            return bubble->mapTo(scroll->widget(), QPoint(0, bubble->height())).y();
        };
        const auto bubbleWith = [&](const QString& text) -> QLabel* {
            for (QLabel* bubble : scroll->widget()->findChildren<QLabel*>("roomsBubble"))
                if (bubble->text() == text && bubble->isVisible()) return bubble;
            return nullptr;
        };
        // A new row can exist before Qt has placed it. Wait for its position, not for the scroll range to grow:
        // the viewport and the other wrapped rows can also change height during layout.
        const auto appended = [&](const QString& text, const QLabel* previous) -> QLabel* {
            QLabel* bubble = bubbleWith(text);
            if (!bubble || bubble->mapTo(scroll->widget(), QPoint()).y() < bottom(previous) ||
                bottom(bubble) > scroll->widget()->height()) return nullptr;
            return bubble;
        };
        const auto follows = [&](const QLabel* bubble) {
            if (!bubble || !atEnd()) return false;
            const int viewportBottom = bottom(bubble) - bar->value();
            return viewportBottom > 0 && viewportBottom <= scroll->viewport()->height();
        };
        const QString lastStep = step(23);
        QLabel* lastInitial = nullptr;
        QVERIFY2(rktest::waitFor([&] { return follows(lastInitial = bubbleWith(lastStep)); }, 5000), qPrintable(where()));
        const int wideHeight = lastInitial->height();
        const int wideWidth = scroll->viewport()->width();

        // Posting your own message jumps to the end even if you were reading up the thread.
        bar->setValue(bar->maximum() / 2);
        auto* input = page.findChild<QPlainTextEdit*>("roomsInput");
        const QString question = QStringLiteral("Where does the second stage land?");
        input->setPlainText(question);
        QTest::keyClick(input, Qt::Key_Return);
        QLabel* own = nullptr;
        QVERIFY2(rktest::waitFor([&] { return follows(own = appended(question, lastInitial)); }, 5000), qPrintable(where()));
        // The narrower viewport wraps the existing bubbles taller: it still follows the end.
        page.resize(700, 720);
        QVERIFY2(rktest::waitFor([&] {
            return scroll->viewport()->width() < wideWidth && lastInitial->height() > wideHeight && follows(own);
        }, 5000), qPrintable(where()));

        // Scrolled up to read: another member's message is laid out without moving the view.
        bar->setValue(bar->maximum() / 2);
        const int reading = bar->value();
        const QString whileReading = QStringLiteral("A message while you read.");
        store("long-thread", lost.name, whileReading);
        QLabel* other = nullptr;
        QVERIFY(rktest::waitFor([&] { return (other = appended(whileReading, own)) != nullptr; }, 5000));
        QCOMPARE(bar->value(), reading);
        QVERIFY(bar->value() < bar->maximum());
        // Back at the end, it follows the next row as it is laid out.
        bar->setValue(bar->maximum());
        const QString next = QStringLiteral("And one more, at the end.");
        store("long-thread", lost.name, next);
        QVERIFY2(rktest::waitFor([&] { return follows(appended(next, other)); }, 5000), qPrintable(where()));
    }

    // "@" at a word start lists the room's members (handle, chat · database, state), filtered by what follows it;
    // Enter takes the chosen one as "@handle " and sends nothing; Down and Tab take the next; Escape closes the list.
    // The list in a dark palette for review.
    void composerCompletesMentions() {
        QString error;
        QVERIFY2(rk::RoomStore::instance().create("mentions", "you", {online, runner, offline}, &error), qPrintable(error));
        const PaletteScope dark(darkPalette());
        auto* page = new rk::ui::RoomsPage;
        Root root(page);
        showDark(page, root, "mentions");
        auto* input = page->findChild<QPlainTextEdit*>("roomsInput");
        auto* popup = page->findChild<rk::ui::PalettePopup*>();
        QVERIFY(popup && !popup->isVisible());
        rk::ui::PaletteList* list = popup->list();

        QTest::keyClicks(input, "mail@");  // not at a word start
        QVERIFY(!popup->isVisible());
        input->clear();
        QTest::keyClicks(input, "Can @");
        QVERIFY(popup->isVisible());
        QCOMPARE(list->visibleCount(), 3);
        QStringList listed, want{online.name, runner.name, offline.name};
        for (const rk::ui::PaletteEntry& e : list->entries()) {
            listed << e.title;
            QVERIFY2(!e.hint.isEmpty(), qPrintable(e.title));  // its state
            if (e.title == offline.name) QCOMPARE(e.detail, QString("Trace the C2 protocol \u00b7 beta.bndb"));
        }
        listed.sort();
        want.sort();
        QCOMPARE(listed, want);
        QTest::qWait(100);
        save(&root.widget, "mentions-popup.png");

        QTest::keyClicks(input, online.name.left(online.name.size() - 1));
        QVERIFY(popup->isVisible());
        QVERIFY(list->visibleCount() < 3);
        QCOMPARE(list->currentKey(), online.name);
        const QString stream = page->streamText();
        QTest::keyClick(input, Qt::Key_Return);
        QVERIFY(!popup->isVisible());
        QCOMPARE(input->toPlainText(), "Can @" + online.name + " ");
        QCOMPARE(page->streamText(), stream);  // nothing sent

        QTest::keyClicks(input, "and @");
        QVERIFY(popup->isVisible());
        QTest::keyClick(input, Qt::Key_Escape);
        QVERIFY(!popup->isVisible());
        QCOMPARE(input->toPlainText(), "Can @" + online.name + " and @");
        QTest::keyClick(input, Qt::Key_Backspace);
        QTest::keyClicks(input, "@");
        QVERIFY(popup->isVisible());
        const QString first = list->currentKey();
        QTest::keyClick(input, Qt::Key_Down);
        const QString second = list->currentKey();
        QVERIFY(!second.isEmpty() && second != first);
        QTest::keyClick(input, Qt::Key_Tab);
        QVERIFY(!popup->isVisible());
        QCOMPARE(input->toPlainText(), "Can @" + online.name + " and @" + second + " ");
        input->clear();
    }

    // A message's @mentions of members show bold in the member's colour (any case), the rest of it escaped plain text;
    // a direct message between two members says who it went to. The conversation in a dark palette for review.
    void mentionsAndDirectMessagesShow() {
        QString error;
        QVERIFY2(rk::RoomStore::instance().create("side-talk", "you", {online, runner, offline}, &error), qPrintable(error));
        store("side-talk", online.name, "I mapped the stub: it calls the decryptor with the volume serial.");
        store("side-talk", "you", QString("@%1 can you check the key schedule? @%2 keep going.").arg(runner.name, online.name));
        const QString tagged = QString("@%1 the schedule matches <b>RC4</b> & the key is 16 bytes; @nobody saw it.").arg(online.name.toUpper());
        store("side-talk", runner.name, tagged);
        store("side-talk", online.name, "Send me the key bytes when you have them.", "direct", runner.name);
        store("side-talk", runner.name, "Key: 3f 9a 11 c4 07 5e 2b 88 d1 60 ee 19 a5 4c 72 0b.", "direct", online.name);
        store("side-talk", runner.name, QString("@%1 the C2 traffic uses the same key.").arg(offline.name));

        const PaletteScope dark(darkPalette());
        auto* page = new rk::ui::RoomsPage;
        Root root(page);
        showDark(page, root, "side-talk");
        QVERIFY2(rktest::waitFor([&] { return page->streamText().contains(online.name + " \u2192 " + runner.name + ": Send me the key bytes"); }, 5000),
                 qPrintable(page->streamText()));

        QLabel* mentioned = nullptr;
        QLabel* plain = nullptr;
        for (QLabel* b : page->findChildren<QLabel*>("roomsBubble")) {
            QTextDocument doc;
            if (b->textFormat() == Qt::RichText) doc.setHtml(b->text());
            else doc.setPlainText(b->text());
            if (doc.toPlainText() == tagged) mentioned = b;
            if (b->text() == "I mapped the stub: it calls the decryptor with the volume serial.") plain = b;
        }
        QVERIFY(mentioned && plain);
        QCOMPARE(plain->textFormat(), Qt::PlainText);  // no mention: plain text as before
        QCOMPARE(mentioned->textFormat(), Qt::RichText);
        const QString html = mentioned->text();
        QVERIFY2(html.contains(QString("<span style=\"color: %1; font-weight: bold;\">@%2</span>")
                                   .arg(rk::ui::roomTextColor(online.name).name(), online.name.toUpper())),
                 qPrintable(html));
        QVERIFY2(html.contains("&lt;b&gt;RC4&lt;/b&gt; &amp; the key") && !html.contains("<b>"), qPrintable(html));
        QVERIFY2(!html.contains(">@nobody"), qPrintable(html));  // not a member: plain

        QStringList to;
        for (QLabel* l : page->findChildren<QLabel*>("roomsDirectTo")) to << l->text();
        to.sort();
        QStringList want{"\u2192 to " + runner.name, "\u2192 to " + online.name};
        want.sort();
        QCOMPARE(to, want);
        QTest::qWait(150);  // laid out
        save(&root.widget, "direct-and-mentions.png");
    }
};
RK_TEST(RoomsPageTest)

#include "test_rooms_page.moc"
