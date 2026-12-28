// The panel against the mock model (offscreen): a prompt's answer on screen, an approval card and a permission card
// answered with their buttons, the transcript of a reopened chat, and a recent chat opened with no database open.
#include <atomic>
#include <thread>

#include <QCheckBox>
#include <QClipboard>
#include <QGuiApplication>
#include <QPlainTextEdit>
#include <QMimeData>
#include <QComboBox>
#include <QFileInfo>
#include <QLineEdit>
#include <QLabel>
#include <QLayout>
#include <QPushButton>
#include <QScrollBar>
#include <QTemporaryDir>
#include <QToolButton>
#include <QListWidget>
#include <QTextBrowser>
#include <QTextCursor>
#include <QAbstractButton>
#include <QApplication>
#include <QtTest>

#include "FakeHost.h"
#include "ScriptedMock.h"
#include "TestEnv.h"
#include "common/agent/ChatSession.h"
#include "common/agent/Databases.h"
#include "common/agent/DbContext.h"
#include "common/agent/Mentions.h"
#include "common/agent/Notebook.h"
#include "common/agent/Rooms.h"
#include "common/agent/Subagents.h"
#include "common/config/RikuganConfig.h"
#include "common/ui/PanelCore.h"
#include "common/ui/ChatHub.h"
#include "common/ui/console/ChatManager.h"
#include "common/ui/WelcomeView.h"
#include "common/ui/console/AgentsPanel.h"
#include "common/ui/console/Palette.h"
#include "common/ui/transcript/Cards.h"
#include "common/ui/transcript/TranscriptView.h"
#include "common/ui/artifacts/ArtifactsPage.h"
#include "common/ui/rooms/RoomsPage.h"
#include "common/config/Paths.h"
#include "common/omc/ServiceSession.h"
#include "common/ui/console/ActivityStrip.h"
#include "common/ui/console/Composer.h"
#include "common/ui/console/StatusLine.h"
#include "common/ui/console/GetStarted.h"
#include "common/ui/console/ModelPicker.h"
#include "common/ui/transcript/TranscriptModel.h"
#include "common/util/Files.h"

using namespace rk::ui;

namespace {

// Its own database id: the chat tests' chats must not show up in this panel's list.
class UiHost : public rktest::FakeHost {
public:
    // one id per file: two databases of the test are two entries in the hub and the manager
    QString databaseInstanceId() override {
        return dbPath.endsWith(QLatin1String("/ui.bndb")) ? QStringLiteral("ui-test-db") : QStringLiteral("ui-test-") + QFileInfo(dbPath).completeBaseName();
    }
};

TranscriptView* transcript(QWidget* root) { return root->findChild<TranscriptView*>(); }

TranscriptModel* shown(QWidget* root) {
    TranscriptView* v = transcript(root);
    return v ? v->transcriptModel() : nullptr;
}

// Every row of a kind, as the model has it.
QStringList texts(QWidget* root, ItemKind kind) {
    QStringList out;
    if (TranscriptModel* m = shown(root))
        for (int i = 0; i < m->rowCount(); ++i)
            if (m->at(i).kind == kind) out << m->at(i).text;
    return out;
}

bool idle(QWidget* root) {
    TranscriptModel* m = shown(root);
    return m && m->chat() && !m->chat()->busy();
}

// The first unresolved card of `kind` with its live widget.
TranscriptCard* pendingCard(QWidget* root, ItemKind kind) {
    TranscriptModel* m = shown(root);
    if (!m) return nullptr;
    for (int i = 0; i < m->rowCount(); ++i)
        if (m->at(i).kind == kind && !m->at(i).resolved) return transcript(root)->cardFor(m->at(i).id);
    return nullptr;
}

QPushButton* buttonOf(QWidget* card, const QString& text) {
    for (QPushButton* b : card->findChildren<QPushButton*>())
        if (b->text() == text) return b;
    return nullptr;
}

// A header button, by its tooltip.
void clickTool(QWidget* root, const QString& tip) {
    for (QToolButton* b : root->findChildren<QToolButton*>())
        if (b->toolTip() == tip && b->isVisibleTo(root)) {
            b->click();
            return;
        }
    QFAIL(qPrintable("no button " + tip));
}

}  // namespace

class UiTest : public QObject {
    Q_OBJECT

    QTemporaryDir dir;
    std::shared_ptr<rk::DbContext> db;
    std::atomic<int> scriptRuns{0};
    QString helloChat;

private Q_SLOTS:
    void initTestCase() {
        auto h = std::make_unique<UiHost>();
        h->dbPath = dir.path() + "/ui.bndb";
        QFile bndb(h->dbPath);  // recent chats list only files that exist
        QVERIFY(bndb.open(QIODevice::WriteOnly));
        db = rk::DbContext::create(std::move(h));
        db->registry.add(rk::ToolSpec{"run_test_script", "test", "Runs a test script.",
                                      {rk::ToolParam{"code", rk::ToolParam::String, "Code", {}, {}, {}}}, rk::Script, 20000,
                                      [this](rk::ToolCall& c) {
                                          ++scriptRuns;
                                          return rk::ToolResult::ok(QStringLiteral("ran %1").arg(c.str("code")));
                                      }});
        rk::RikuganConfig::instance().restoreSessionsOnStart = true;
        rk::RikuganConfig::instance().dontAutoLoadChats = false;
    }

    void promptShowsAnswer() {
        rk::PanelCore panel;
        panel.resize(900, 700);
        panel.show();
        panel.setDatabase(db);
        panel.submitToCurrentChat("say:hello");
        QVERIFY2(rktest::waitFor([&] { return texts(&panel, ItemKind::Text).join('\n').contains("hello"); }, 30000),
                 qPrintable(texts(&panel, ItemKind::Text).join('\n')));
        QVERIFY(rktest::waitFor([&] { return idle(&panel); }, 30000));
        TranscriptModel* m = shown(&panel);
        helloChat = m->chat()->chatId();
        QVERIFY(!m->chat()->entry().sessionFile.isEmpty());
        QVERIFY(texts(&panel, ItemKind::User).contains("say:hello"));
        // every row has a laid-out place in the view
        TranscriptView* v = transcript(&panel);
        for (int i = 0; i < m->rowCount(); ++i) QVERIFY2(v->visualRect(m->index(i)).height() > 0, qPrintable(QString::number(i)));
    }

    void managerListsEveryDatabaseAndSwitches() {
        // the full-window chat manager: another database's chat is one click away, and the panel turns to it
        auto h = std::make_unique<UiHost>();
        h->dbPath = dir.path() + "/manager.bndb";
        auto other = rk::DbContext::create(std::move(h));
        rk::ChatEntry e = other->chats->create();
        e.title = QStringLiteral("trace the unpacker");
        other->chats->update(e);

        rk::PanelCore panel;
        panel.resize(1200, 700);
        panel.setManagerShown(true);
        panel.show();
        panel.setDatabase(db);
        auto* manager = panel.findChild<rk::ui::ChatManager*>();
        QVERIFY(manager && manager->isVisible());
        auto* list = manager->findChild<rk::ui::PaletteList*>();
        QVERIFY(list);
        manager->refresh();
        QString key;
        QStringList sections;
        for (const rk::ui::PaletteEntry& p : list->entries()) {
            sections << p.section;
            if (p.title == QLatin1String("trace the unpacker")) key = p.key;
        }
        QVERIFY2(sections.contains("ui.bndb") && sections.contains("manager.bndb"), qPrintable(sections.join(", ")));
        QVERIFY(!key.isEmpty());
        Q_EMIT list->activated(key);
        QCOMPARE(panel.database(), other);
        QVERIFY(shown(&panel) && shown(&panel)->chat());
        QCOMPARE(shown(&panel)->chat()->chatId(), e.chatId);
        panel.setDatabase(nullptr);
        rk::ui::ChatHub::instance().closeDatabase(other->dbId);
    }

    void approvalCardRoundTrip() {
        rk::PanelCore panel;
        panel.resize(900, 700);
        panel.show();
        panel.setDatabase(db);
        // a fresh chat: the most recent one was restored and is open
        clickTool(&panel, "New chat");
        QVERIFY(shown(&panel) && shown(&panel)->rowCount() == 0);
        scriptRuns = 0;
        panel.submitToCurrentChat(R"x(seq:[["run_test_script",{"code":"print(1)"}]])x");
        TranscriptCard* card = nullptr;
        QVERIFY(rktest::waitFor([&] { return (card = pendingCard(&panel, ItemKind::Approval)) != nullptr; }, 30000));
        QCOMPARE(scriptRuns.load(), 0);  // nothing runs before the user answers
        QPushButton* allow = buttonOf(card, "Allow");
        QVERIFY(allow);
        allow->click();
        QVERIFY(rktest::waitFor([&] { return scriptRuns.load() == 1; }, 30000));
        QVERIFY(rktest::waitFor([&] { return idle(&panel); }, 30000));
        QVERIFY(!pendingCard(&panel, ItemKind::Approval));
        // the call's row shows its result
        TranscriptModel* m = shown(&panel);
        bool done = false;
        for (int i = 0; i < m->rowCount(); ++i)
            if (m->at(i).kind == ItemKind::Tool && m->at(i).toolName == "run_test_script")
                done = m->at(i).status == ToolStatus::Done && m->at(i).result.contains("ran print(1)");
        QVERIFY(done);
    }

    // A subagent's script: its approval card shows in the chat that started it and in the subagent's own chat, either
    // one answers it, and the subagent's chat shows the script and what it printed.
    void subagentScriptShowsInItsChat() {
        rktest::ScriptedMock mock;
        QVERIFY(mock.start(dir.path()));
        rk::PanelCore panel;
        panel.resize(900, 700);
        panel.show();
        panel.setDatabase(db);
        clickTool(&panel, "New chat");
        rk::ChatSession* chat = shown(&panel)->chat();
        QVERIFY(chat);
        scriptRuns = 0;
        rk::SubagentSpec spec;
        spec.name = "Scripter";
        spec.model = QString::fromLatin1(rktest::ScriptedMock::kModel);
        spec.task = R"x(calls:[["run_test_script",{"code":"print(42)"}]])x";
        rk::SubagentOutcome out;
        std::atomic<bool> done{false};
        std::thread t([&] {
            out = rk::runSubagent(*chat->context(), spec, std::make_shared<rk::CancelToken>());
            done = true;
        });
        const auto join = qScopeGuard([&] {
            if (!done)
                for (const rk::SubagentInfo& i : rk::SubagentRegistry::instance().all())
                    if (i.name == QLatin1String("Scripter")) rk::SubagentRegistry::instance().cancel(i.id);
            t.join();
        });
        QVERIFY(rktest::waitFor([&] { return pendingCard(&panel, ItemKind::Approval) != nullptr; }, 30000));
        QString agentId;
        for (const rk::SubagentInfo& i : rk::SubagentRegistry::instance().all())
            if (i.name == QLatin1String("Scripter") && i.status == rk::SubagentStatus::Running) agentId = i.id;
        QVERIFY(!agentId.isEmpty());

        // the subagent's chat has the same card, with the script
        Q_EMIT panel.findChild<AgentsPanel*>()->openChatRequested(agentId);
        TranscriptCard* card = nullptr;
        QVERIFY(rktest::waitFor([&] { return (card = pendingCard(&panel, ItemKind::Approval)) != nullptr; }, 5000));
        QVERIFY(shown(&panel)->chat() == nullptr);  // the subagent's transcript, not the chat's
        QCOMPARE(scriptRuns.load(), 0);
        QPushButton* allow = buttonOf(card, "Allow");
        QVERIFY(allow);
        allow->click();  // answered there
        QVERIFY(rktest::waitFor([&] { return done.load(); }, 30000));
        QCOMPARE(out.status, QStringLiteral("completed"));
        QCOMPARE(scriptRuns.load(), 1);
        // its row shows the script and its output
        TranscriptModel* m = shown(&panel);
        const TranscriptItem* row = nullptr;
        QVERIFY(rktest::waitFor([&] {
            for (int i = 0; i < m->rowCount(); ++i)
                if (m->at(i).kind == ItemKind::Tool && m->at(i).toolName == "run_test_script" && m->at(i).status == ToolStatus::Done)
                    row = &m->at(i);
            return row != nullptr;
        }, 5000));
        QVERIFY2(row->result.contains("ran print(42)"), qPrintable(row->result));
        QCOMPARE(row->code, QStringLiteral("print(42)"));
        // the chat's copy of the card is answered too
        for (QPushButton* b : panel.findChildren<QPushButton*>())
            if (b->text().contains("Back to chat")) b->click();
        QVERIFY(rktest::waitFor([&] { return shown(&panel) && shown(&panel)->chat() == chat; }, 5000));
        QVERIFY(!pendingCard(&panel, ItemKind::Approval));
        rk::SubagentRegistry::instance().removeFinished();
    }

    void permissionCardAllowsForTheChat() {
        rk::PanelCore panel;
        panel.resize(900, 700);
        panel.show();
        panel.setDatabase(db);
        clickTool(&panel, "New chat");
        panel.submitToCurrentChat(R"x(seq:[["bash",{"command":"echo one"}]])x");
        TranscriptCard* card = nullptr;
        QVERIFY(rktest::waitFor([&] { return (card = pendingCard(&panel, ItemKind::Permission)) != nullptr; }, 30000));
        QPushButton* chat = buttonOf(card, "Allow for this chat");
        QVERIFY(chat);
        chat->click();
        QVERIFY(rktest::waitFor([&] { return idle(&panel); }, 30000));
        // the second command of the chat runs without asking
        panel.submitToCurrentChat(R"x(seq:[["bash",{"command":"echo two"}]])x");
        QVERIFY2(rktest::waitFor([&] { return idle(&panel) && texts(&panel, ItemKind::User).size() == 2; }, 30000),
                 qPrintable(texts(&panel, ItemKind::User).join(" | ")));
        TranscriptModel* m = shown(&panel);
        int permissions = 0, ran = 0;
        for (int i = 0; i < m->rowCount(); ++i) {
            permissions += m->at(i).kind == ItemKind::Permission ? 1 : 0;
            if (m->at(i).kind == ItemKind::Tool && m->at(i).toolName == "bash" && m->at(i).status == ToolStatus::Done) ++ran;
        }
        QCOMPARE(permissions, 1);
        QCOMPARE(ran, 2);
    }

    void reopenedChatReplaysTranscript() {
        QVERIFY(!helloChat.isEmpty());
        rk::PanelCore panel;
        panel.resize(900, 700);
        panel.show();
        panel.setDatabase(db);
        // the chat switcher lists every chat of the database
        PaletteList* switcher = nullptr;
        clickTool(&panel, "Switch chat");
        for (PaletteList* l : panel.findChildren<PaletteList*>())
            if (l->isVisibleTo(&panel))
                for (const PaletteEntry& e : l->entries())
                    if (e.key == helloChat) switcher = l;
        QVERIFY(switcher);
        Q_EMIT switcher->activated(helloChat);
        QCOMPARE(shown(&panel)->chat()->chatId(), helloChat);
        QVERIFY2(rktest::waitFor([&] { return texts(&panel, ItemKind::Text).join('\n').contains("hello"); }, 30000),
                 qPrintable(texts(&panel, ItemKind::Text).join('\n')));
        QVERIFY(texts(&panel, ItemKind::User).contains("say:hello"));
    }

    void recentChatReopensItsDatabase() {
        QVERIFY(!helloChat.isEmpty());
        rk::RikuganConfig::instance().dontAutoLoadChats = true;  // only the picked chat may open by itself
        rk::PanelCore panel;
        panel.resize(900, 700);
        panel.show();
        QString openedFile, openedId;
        panel.setFileOpener("binja", [&](const QString& file, const QString& id) {
            openedFile = file;
            openedId = id;
            panel.setDatabase(db);
            return true;
        });
        const QString title = db->chats->find(helloChat)->title;
        SuggestionRow* row = nullptr;
        for (SuggestionRow* r : panel.findChildren<WelcomeView*>().value(0)->findChildren<SuggestionRow*>()) {
            QStringList labels;
            for (QLabel* l : r->findChildren<QLabel*>()) labels << l->text();
            if (labels.contains(title) && labels.join(' ').contains("ui.bndb")) row = r;
        }
        QVERIFY2(row, qPrintable(title));
        QTest::mouseClick(row, Qt::LeftButton);
        rk::RikuganConfig::instance().dontAutoLoadChats = false;
        QCOMPARE(openedFile, dir.path() + "/ui.bndb");
        QCOMPARE(openedId, QStringLiteral("ui-test-db"));
        QVERIFY(shown(&panel)->chat());
        QCOMPARE(shown(&panel)->chat()->chatId(), helloChat);
    }

    // switching to another database (a Binary Ninja tab) leaves the chat running; back on it, the same chat shows
    // its finished answer
    void chatKeepsRunningWhileAnotherDatabaseShows() {
        auto h2 = std::make_unique<UiHost>();
        h2->dbPath = dir.path() + "/other.bndb";
        const auto other = rk::DbContext::create(std::move(h2));
        auto* host = static_cast<UiHost*>(db->host.get());
        host->slowCancelled = false;
        rk::PanelCore panel;
        panel.resize(900, 700);
        panel.show();
        panel.setDatabase(db);
        clickTool(&panel, "New chat");
        panel.submitToCurrentChat(R"(batch:[["slow_tool",{}]])");
        rk::ChatSession* running = shown(&panel)->chat();
        QVERIFY(running && running->busy());
        QPointer<rk::ChatSession> alive(running);
        panel.setDatabase(other);
        QVERIFY(rktest::waitFor([&] { return alive && !alive->busy(); }, 20000));
        QVERIFY(!host->slowCancelled.load());  // nobody stopped the call
        panel.setDatabase(db);
        QCOMPARE(shown(&panel)->chat(), running);
        QVERIFY2(texts(&panel, ItemKind::Text).join('\n').contains("slow done"), qPrintable(texts(&panel, ItemKind::Text).join('\n')));
    }

    // the model's guess at the next message: grey in the empty box, Tab puts it there, nothing sends it
    void suggestedMessageFillsOnTab() {
        rk::PanelCore panel;
        panel.resize(420, 700);
        panel.show();
        panel.setDatabase(db);
        clickTool(&panel, "New chat");
        auto* composer = panel.findChild<rk::ui::Composer*>();
        auto* edit = panel.findChild<rk::ui::ComposerEdit*>();
        QVERIFY(composer && edit);
        const QString longGuess = QStringLiteral("Rename the decryption routine and every helper it calls, then list the strings it "
                                                 "decodes with the address of each caller");
        panel.submitToCurrentChat("say:done predict=" + QString(longGuess).replace(' ', '~'));
        QVERIFY(rktest::waitFor([&] { return edit->placeholderText() == longGuess; }, 30000));
        QVERIFY(idle(&panel));
        QVERIFY2(edit->height() > 3 * edit->fontMetrics().lineSpacing(), "the long suggestion is cut off");
        rk::ChatSession* chat = shown(&panel)->chat();
        const auto prompts = texts(&panel, ItemKind::User).size();

        // typing hides it and Tab is then a plain key; the box emptied again offers it again
        QTest::keyClicks(edit, "x");
        QTest::keyClick(edit, Qt::Key_Tab);
        QVERIFY(!composer->text().contains(longGuess));
        composer->setText({});
        QTest::keyClick(edit, Qt::Key_Return);  // Enter on the empty box sends nothing
        QVERIFY(!chat->busy());
        QTest::keyClick(edit, Qt::Key_Tab);
        QCOMPARE(composer->text(), longGuess);
        QTest::qWait(200);
        QVERIFY(!chat->busy());
        QCOMPARE(texts(&panel, ItemKind::User).size(), prompts);

        // another chat has none of it, and back in the first it is still offered
        composer->setText({});
        clickTool(&panel, "New chat");
        QVERIFY(edit->placeholderText() != longGuess);

        // a new message ends it; with the setting off no other comes
        rk::RikuganConfig::instance().suggestNextMessage = false;
        const auto restore = qScopeGuard([] { rk::RikuganConfig::instance().suggestNextMessage = true; });
        panel.submitToCurrentChat("say:again");
        QVERIFY(rktest::waitFor([&] { return texts(&panel, ItemKind::Text).join('\n').contains("again") && idle(&panel); }, 30000));
        QTest::qWait(500);
        QCOMPARE(shown(&panel)->chat()->suggestion(), QString());
    }

    // a command that runs no agent turn asks for nothing, and a prompt sent at once replaces the pending guess
    void suggestionFollowsTheLastRun() {
        rk::PanelCore panel;
        panel.resize(900, 700);
        panel.show();
        panel.setDatabase(db);
        clickTool(&panel, "New chat");
        auto* edit = panel.findChild<rk::ui::ComposerEdit*>();
        panel.submitToCurrentChat("say:one SLOWPREDICT predict=stale");  // the mock takes 3 s to guess
        QVERIFY(rktest::waitFor([&] { return texts(&panel, ItemKind::Text).join('\n').contains("one") && idle(&panel); }, 30000));
        panel.submitToCurrentChat("say:two predict=fresh");
        QVERIFY(rktest::waitFor([&] { return !shown(&panel)->chat()->suggestion().isEmpty(); }, 30000));
        QCOMPARE(edit->placeholderText(), QStringLiteral("fresh"));
        QTest::qWait(3500);
        QCOMPARE(edit->placeholderText(), QStringLiteral("fresh"));
    }

    // unsent text and images belong to their chat: another chat or another database starts with its own
    void unsentTextStaysWithItsChat() {
        auto h2 = std::make_unique<UiHost>();
        h2->dbPath = dir.path() + "/drafts.bndb";
        const auto other = rk::DbContext::create(std::move(h2));
        rk::PanelCore panel;
        panel.resize(1200, 700);
        panel.setManagerShown(true);
        panel.show();
        panel.setDatabase(db);
        auto* composer = panel.findChild<rk::ui::Composer*>();
        QVERIFY(composer);
        clickTool(&panel, "New chat");
        const QString a = shown(&panel)->chat()->chatId();
        rk::ChatEntry entryA = *db->chats->find(a);  // the manager lists chats in use: a titled one
        entryA.title = QStringLiteral("draft A chat");
        db->chats->update(entryA);
        composer->setText("draft for A");
        QImage img(20, 20, QImage::Format_RGB32);
        img.fill(Qt::blue);
        composer->addImage(img);
        clickTool(&panel, "New chat");
        QVERIFY(shown(&panel)->chat()->chatId() != a);
        QCOMPARE(composer->text(), QString());
        QCOMPARE(composer->imageCount(), 0);
        composer->setText("draft for B");
        panel.setDatabase(other);
        QCOMPARE(composer->text(), QString());
        composer->setText("draft in the other database");
        panel.setDatabase(db);
        QCOMPARE(composer->text(), QStringLiteral("draft for B"));  // the chat that was showing
        auto* list = panel.findChild<rk::ui::ChatManager*>()->findChild<rk::ui::PaletteList*>();
        panel.findChild<rk::ui::ChatManager*>()->refresh();
        QString key;
        for (const rk::ui::PaletteEntry& p : list->entries())
            if (p.key.contains(a)) key = p.key;
        QVERIFY(!key.isEmpty());
        Q_EMIT list->activated(key);
        QCOMPARE(shown(&panel)->chat()->chatId(), a);
        QCOMPARE(composer->text(), QStringLiteral("draft for A"));
        QCOMPARE(composer->imageCount(), 1);
        panel.setDatabase(other);
        QCOMPARE(composer->text(), QStringLiteral("draft in the other database"));
        panel.setDatabase(nullptr);
        rk::ui::ChatHub::instance().closeDatabase(other->dbId);
    }

    // The header's Findings button opens the database's notebook as a page of its own and shows its count; the page
    // follows the notebook, filters and searches it, and shows a finding's text as text (it comes from the binary).
    void findingsPageFollowsTheNotebook() {
        struct NavHost : UiHost {
            std::atomic<quint64> went{0};
            void navigate(uint64_t ea) override { went = ea; }
        };
        auto h = std::make_unique<NavHost>();
        h->dbPath = dir.path() + "/findings.bndb";
        NavHost* host = h.get();
        const auto fdb = rk::DbContext::create(std::move(h));
        rk::PanelCore panel;
        panel.resize(1200, 700);
        panel.show();
        const QString tip = QStringLiteral("Findings: what the agent established about this binary, each checked against it");
        auto button = [&]() -> QToolButton* {
            for (QToolButton* b : panel.findChildren<QToolButton*>())
                if (b->toolTip() == tip) return b;
            return nullptr;
        };
        QVERIFY(button() && !button()->isVisibleTo(&panel));  // no database, no notebook
        panel.setDatabase(fdb);
        QVERIFY(button()->isVisibleTo(&panel));

        rk::NotebookFinding a;
        a.summary = QStringLiteral("<b>bold</b> key check");
        a.address = 0x401000;
        a.evidence = QStringLiteral("cmp eax, 0x1337");
        a = fdb->notebook->record(a);
        rk::NotebookFinding b;
        b.summary = QStringLiteral("Builds the beacon URL");
        b = fdb->notebook->record(b);
        fdb->notebook->update(b.id, [](rk::NotebookFinding& f) {
            f.status = QStringLiteral("rejected");
            f.verdictReason = QStringLiteral("no URL is built there");
        });
        // the button counts what is not settled yet: one draft (the other was rejected)
        QVERIFY2(rktest::waitFor([&] { return button()->text().endsWith(QLatin1String(" 1")); }, 5000), qPrintable(button()->text()));

        auto* composer = panel.findChild<rk::ui::Composer*>();
        auto* list = panel.findChild<QListWidget*>(QStringLiteral("findingsList"));
        auto* detail = panel.findChild<QTextBrowser*>(QStringLiteral("findingsDetail"));
        QVERIFY(list && detail && composer);
        button()->click();
        QVERIFY(list->isVisibleTo(&panel));
        QVERIFY(!composer->isVisibleTo(&panel));
        QCOMPARE(list->count(), 2);

        panel.findChild<QToolButton*>(QStringLiteral("findingsFilter_rejected"))->click();
        QCOMPARE(list->count(), 1);
        QVERIFY2(detail->toPlainText().contains(QLatin1String("no URL is built there")), qPrintable(detail->toPlainText()));
        panel.findChild<QToolButton*>(QStringLiteral("findingsFilter_all"))->click();
        panel.findChild<QLineEdit*>(QStringLiteral("findingsSearch"))->setText(QStringLiteral("key check"));
        QCOMPARE(list->count(), 1);
        QVERIFY2(detail->toPlainText().contains(QLatin1String("<b>bold</b> key check")), qPrintable(detail->toPlainText()));
        panel.findChild<QPushButton*>(QStringLiteral("findingsJump"))->click();
        QCOMPARE(host->went.load(), quint64(0x401000));

        // a verdict that lands while the page shows
        fdb->notebook->update(a.id, [](rk::NotebookFinding& f) {
            f.status = QStringLiteral("verified");
            f.verdictReason = QStringLiteral("0x401004 compares the key");
        });
        QVERIFY(rktest::waitFor([&] { return detail->toPlainText().contains(QLatin1String("0x401004 compares the key")); }, 5000));

        button()->click();  // closes it again
        QVERIFY(composer->isVisibleTo(&panel));
        panel.setDatabase(nullptr);
        QVERIFY(!button()->isVisibleTo(&panel));
        rk::ui::ChatHub::instance().closeDatabase(fdb->dbId);
    }

    // The Artifacts button opens what the agent saved: a viewer by kind (Markdown, highlighted code, hex), Copy for
    // text, and a card in the chat that opens its artifact.
    void artifactsPageShowsWhatWasSaved() {
        auto h = std::make_unique<UiHost>();
        h->dbPath = dir.path() + "/artifacts.bndb";
        const auto adb = rk::DbContext::create(std::move(h));
        rk::PanelCore panel;
        panel.resize(1200, 700);
        panel.show();
        panel.setDatabase(adb);
        const QString tip = QStringLiteral("Artifacts: reports, rules, scripts and payloads the agent saved for this database");
        QToolButton* button = nullptr;
        for (QToolButton* b : panel.findChildren<QToolButton*>())
            if (b->toolTip() == tip) button = b;
        QVERIFY(button && button->isVisibleTo(&panel));

        QString error;
        auto save = [&](const QString& name, const QString& kind, const QByteArray& data) {
            rk::SavedArtifact a;
            a.name = name;
            a.kind = kind;
            return adb->artifactStore->save(a, data, &error)->id;
        };
        const QString report = save("summary.md", "report", "# Loader\n\nIt decrypts **RC4**.");
        const QString rule = save("loader.yar", "yara", "rule loader { strings: $a = { 6A 40 } condition: $a }");
        const QString blob = save("stage2.bin", "payload", QByteArray("MZ\x90\x00\x03", 5));
        QVERIFY2(rktest::waitFor([&] { return button->text().endsWith(QLatin1String(" 3")); }, 5000), qPrintable(button->text()));

        auto* page = panel.findChild<rk::ui::ArtifactsPage*>();
        auto* composer = panel.findChild<rk::ui::Composer*>();
        QVERIFY(page && composer);
        button->click();
        QVERIFY(page->isVisibleTo(&panel));
        QVERIFY(!composer->isVisibleTo(&panel));
        QCOMPARE(page->selectedId(), blob);  // newest first
        QCOMPARE(page->viewerKind(), QStringLiteral("hex"));
        QVERIFY(panel.findChild<QPlainTextEdit*>(QStringLiteral("artifactsHex"))->toPlainText().startsWith(QLatin1String("00000000  4d 5a 90 00 03")));
        QVERIFY(!panel.findChild<QPushButton*>(QStringLiteral("artifactsCopy"))->isEnabled());
        page->selectArtifact(rule);
        QCOMPARE(page->viewerKind(), QStringLiteral("code"));
        panel.findChild<QPushButton*>(QStringLiteral("artifactsCopy"))->click();
        QCOMPARE(QGuiApplication::clipboard()->text(), QStringLiteral("rule loader { strings: $a = { 6A 40 } condition: $a }"));
        page->selectArtifact(report);
        QCOMPARE(page->viewerKind(), QStringLiteral("text"));
        QVERIFY(panel.findChild<QTextBrowser*>(QStringLiteral("artifactsMarkdown"))->toPlainText().contains(QLatin1String("It decrypts RC4.")));

        // back to the chat, then the artifact's card brings the page back at it
        button->click();
        QVERIFY(composer->isVisibleTo(&panel));
        Q_EMIT transcript(&panel)->openRequested(QStringLiteral("artifact"), rule);
        QVERIFY(page->isVisibleTo(&panel));
        QCOMPARE(page->selectedId(), rule);
        panel.setDatabase(nullptr);
        QVERIFY(!button->isVisibleTo(&panel));
        rk::ui::ChatHub::instance().closeDatabase(adb->dbId);
    }

    // The Rooms button shows only where the host holds several databases, counts posts that arrived while the page
    // was hidden, and opens the rooms as a page of their own.
    void roomsButtonFollowsTabs() {
        rk::RoomStore::instance().setRoot(dir.path() + "/rooms");
        rk::PanelCore panel;
        panel.resize(1200, 700);
        panel.show();
        panel.setDatabase(db);
        const QString tip = QStringLiteral("Rooms: where the databases open here share findings and answer each other");
        QToolButton* button = nullptr;
        for (QToolButton* b : panel.findChildren<QToolButton*>())
            if (b->toolTip() == tip) button = b;
        QVERIFY(button && !button->isVisibleTo(&panel));  // IDA: one database, no rooms
        rk::databases::setTabOpener([](const QString&, const std::shared_ptr<rk::CancelToken>&, QString*) { return nullptr; });
        panel.setDatabase(nullptr);
        panel.setDatabase(db);
        QVERIFY(button->isVisibleTo(&panel));

        rk::RoomMessage m;
        m.room = "ui-room";
        m.from = "amber-fox";
        m.body = "the key is at 0x40a000";
        QString error;
        QVERIFY(rk::RoomStore::instance().create("ui-room", "you", {}, &error));
        QVERIFY(rk::RoomStore::instance().post(m, &error));
        QVERIFY2(rktest::waitFor([&] { return button->text().endsWith(QLatin1String(" 1")); }, 5000), qPrintable(button->text()));
        auto* page = panel.findChild<rk::ui::RoomsPage*>();
        auto* composer = panel.findChild<rk::ui::Composer*>();
        QVERIFY(page && composer);
        button->click();
        QVERIFY(page->isVisibleTo(&panel));
        QVERIFY(!composer->isVisibleTo(&panel));
        QVERIFY(rktest::waitFor([&] { return button->text() == QLatin1String("Rooms"); }, 5000));  // read
        QCOMPARE(page->selectedRoom(), QStringLiteral("ui-room"));
        QVERIFY(page->streamText().contains(QLatin1String("the key is at 0x40a000")));
        button->click();
        QVERIFY(composer->isVisibleTo(&panel));
        // a room message's card in the chat opens its room
        m.room = "other-room";
        m.body = "second room";
        QVERIFY(rk::RoomStore::instance().create("other-room", "you", {}, &error));
        QVERIFY(rk::RoomStore::instance().post(m, &error));
        QVERIFY(rktest::waitFor([&] { return button->text().endsWith(QLatin1String(" 1")); }, 5000));
        Q_EMIT transcript(&panel)->openRequested(QStringLiteral("room"), QStringLiteral("ui-room"));
        QVERIFY(page->isVisibleTo(&panel));
        QVERIFY(rktest::waitFor([&] { return page->selectedRoom() == QLatin1String("ui-room"); }, 5000));
        // from another room too
        page->selectRoom(QStringLiteral("other-room"));
        QVERIFY(rktest::waitFor([&] { return page->selectedRoom() == QLatin1String("other-room"); }, 5000));
        button->click();
        Q_EMIT transcript(&panel)->openRequested(QStringLiteral("room"), QStringLiteral("ui-room"));
        QVERIFY(rktest::waitFor([&] { return page->selectedRoom() == QLatin1String("ui-room"); }, 5000));
        button->click();
        rk::databases::setTabOpener(nullptr);
        rk::RoomStore::instance().setRoot({});
    }

    // a subagent's conversation opens like a chat (its run so far, then live), the switcher lists it under its chat
    // while it runs, the footer shows the subagent's own model, effort and context use (not the chat's), and Back
    // returns to that chat
    void subagentOpensLikeAChat() {
        rk::PanelCore panel;
        // the panel's own model list refreshes (built, database set): each one re-syncs the footer when it comes back
        QSignalSpy pickerRefreshed(panel.findChild<rk::ui::ModelPicker*>(), &rk::ui::ModelPicker::refreshed);
        panel.resize(900, 700);
        panel.show();
        panel.setDatabase(db);
        clickTool(&panel, "New chat");
        const QString parent = shown(&panel)->chat()->chatId();
        rk::SubagentInfo info;
        info.name = "Recon";
        info.task = "Map the callers";
        info.chatId = parent;
        info.status = rk::SubagentStatus::Running;
        auto& reg = rk::SubagentRegistry::instance();
        const QString id = reg.add(info);
        auto frame = [&](const QJsonObject& f) { reg.appendFrame(id, QJsonDocument(f).toJson(QJsonDocument::Compact).toStdString()); };
        frame({{"type", "message_start"}, {"message", QJsonObject{{"role", "assistant"}}}});
        frame({{"type", "message_update"}, {"assistantMessageEvent", QJsonObject{{"type", "text_delta"}, {"delta", "found main"}, {"contentIndex", 0}}}});
        auto state = [&](const char* thinking, int tokens) {
            frame({{"type", "rikugan_state"},
                   {"state", QJsonObject{{"model", QJsonObject{{"provider", "modemock"}, {"id", "m1"}}},
                                         {"thinkingLevel", thinking},
                                         {"contextUsage", QJsonObject{{"tokens", tokens}, {"contextWindow", 100000}, {"percent", tokens / 1000}}}}}});
        };
        state("high", 12000);
        auto* statusLine = panel.findChild<rk::ui::StatusLine*>();
        auto* modelButton = qobject_cast<QAbstractButton*>(panel.findChild<rk::ui::Composer*>()->modelButton());
        QVERIFY(statusLine && modelButton);
        QVERIFY(statusLine->activity().model != QLatin1String("modemock/m1"));  // the chat's own until the agent shows

        Q_EMIT panel.findChild<AgentsPanel*>()->openChatRequested(id);
        QTRY_VERIFY_WITH_TIMEOUT(texts(&panel, ItemKind::Text).join(' ').contains("found main"), 2000);
        frame({{"type", "message_update"}, {"assistantMessageEvent", QJsonObject{{"type", "text_delta"}, {"delta", " and its callers"}, {"contentIndex", 0}}}});
        QTRY_VERIFY_WITH_TIMEOUT(texts(&panel, ItemKind::Text).join(' ').contains("found main and its callers"), 2000);
        QCOMPARE(statusLine->activity().model, QStringLiteral("modemock/m1"));
        QCOMPARE(statusLine->activity().thinking, QStringLiteral("high"));
        QCOMPARE(statusLine->activity().contextTokens, qint64(12000));
        QCOMPARE(statusLine->activity().contextPercent, 12);
        QVERIFY2(modelButton->text().contains("high") && modelButton->toolTip().contains("modemock/m1"), qPrintable(modelButton->text()));
        QTRY_VERIFY_WITH_TIMEOUT(pickerRefreshed.count() >= 2, 20000);  // only the agent's own state moves the footer now
        state("low", 40000);  // its next turn, live
        QTRY_COMPARE_WITH_TIMEOUT(statusLine->activity().contextPercent, 40, 2000);
        QCOMPARE(statusLine->activity().thinking, QStringLiteral("low"));
        QVERIFY(modelButton->text().contains("low"));

        // whether the open switcher lists the subagent; the switcher must show (its parent chat's row is there)
        auto switcherLists = [&] {
            clickTool(&panel, "Switch chat");
            bool listed = false, open = false;
            for (PaletteList* l : panel.findChildren<PaletteList*>())
                if (l->isVisibleTo(&panel))
                    for (const PaletteEntry& e : l->entries()) {
                        listed |= e.key == "agent:" + id && e.title.contains("Recon");
                        open |= e.key == parent;
                    }
            if (QWidget* f = QApplication::focusWidget()) QTest::keyClick(f, Qt::Key_Escape);
            if (!open) QTest::qFail("the chat switcher did not open", __FILE__, __LINE__);
            return listed;
        };
        QVERIFY(switcherLists());

        QPushButton* back = nullptr;
        for (QPushButton* b : panel.findChildren<QPushButton*>())
            if (b->text().contains("Back to chat")) back = b;
        QVERIFY(back);
        back->click();
        QCOMPARE(shown(&panel)->chat()->chatId(), parent);
        QVERIFY(statusLine->activity().model != QLatin1String("modemock/m1"));  // the chat's footer again
        QVERIFY(!modelButton->toolTip().contains("subagent"));
        // finished, it leaves the switcher (the Agents panel still lists it)
        reg.update(id, [](rk::SubagentInfo& i) { i.status = rk::SubagentStatus::Completed; });
        QVERIFY(!switcherLists());
        reg.removeFinished();
    }

    // Connect a model → Paste an API key: once the key is saved, that provider's models are offered.
    void setupKeyShowsItsModels() {
        QWidget area;
        area.resize(600, 600);
        auto* setup = new rk::ui::GetStarted(&area);
        setup->resize(600, 600);
        rk::ui::ModelPicker picker(&area);
        QObject::connect(setup, &rk::ui::GetStarted::refreshModels, &picker, [&picker] { picker.refresh(); });
        QObject::connect(&picker, &rk::ui::ModelPicker::refreshed, setup, [&] { setup->setModels(picker.models()); });
        area.show();
        setup->start();
        picker.refresh();  // the panel's first refresh, still in flight when the key is saved
        QPushButton* connectBtn = nullptr;
        for (QPushButton* b : setup->findChildren<QPushButton*>())
            if (b->text() == QLatin1String("Connect")) connectBtn = b;
        QComboBox* providers = nullptr;
        for (QComboBox* c : setup->findChildren<QComboBox*>())
            if (c->findData(QStringLiteral("anthropic")) >= 0) providers = c;
        QLineEdit* key = nullptr;
        for (QLineEdit* e : setup->findChildren<QLineEdit*>())
            if (e->echoMode() == QLineEdit::Password) key = e;
        QVERIFY(connectBtn && providers && key);
        providers->setCurrentIndex(providers->findData(QStringLiteral("anthropic")));
        QVERIFY(providers->currentIndex() >= 0);
        key->setText(QStringLiteral("sk-test-setup"));
        connectBtn->click();
        auto modelRows = [&] {
            int n = 0;
            for (rk::ui::SuggestionRow* r : setup->findChildren<rk::ui::SuggestionRow*>())
                if (r->isVisible()) ++n;
            return n;
        };
        const bool shown = rktest::waitFor([&] { return modelRows() > 0; }, 15000);
        rk::writeFileAtomic(rk::paths::omcAgentDir() + "/auth.json", "{}");
        rk::ServiceSession::reloadCredentials();
        QVERIFY2(shown, "no model rows after saving an Anthropic key");
    }

    // A finished thought folds and unfolds when its header line is clicked.
    void thinkingHeaderToggles() {
        rk::ui::TranscriptModel m;
        m.applyTranscript(QJsonArray{
            QJsonObject{{"role", "user"}, {"content", "hi"}},
            QJsonObject{{"role", "assistant"},
                        {"content", QJsonArray{QJsonObject{{"type", "thinking"}, {"thinking", "line one\n\nline two\n\nline three"}},
                                               QJsonObject{{"type", "text"}, {"text", "Done."}}}}}});
        int row = -1;
        for (int i = 0; i < m.rowCount(); ++i)
            if (m.at(i).kind == rk::ui::ItemKind::Thinking) row = i;
        QVERIFY(row >= 0);
        TranscriptView v;
        v.resize(600, 500);
        v.setTranscriptModel(&m);
        v.show();
        QVERIFY(QTest::qWaitForWindowExposed(&v));
        const QModelIndex idx = m.index(row, 0);
        auto clickHeader = [&] {
            const QRect r = v.visualRect(idx);
            QTest::mouseClick(v.viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(r.left() + 40, r.top() + 6));
            QCoreApplication::processEvents();
        };
        const int closedH = v.visualRect(idx).height();
        QVERIFY(!m.at(row).expanded);
        clickHeader();
        QVERIFY(m.at(row).expanded);
        QVERIFY(rktest::waitFor([&] { return v.visualRect(idx).height() > closedH; }, 2000));
        clickHeader();
        QVERIFY(!m.at(row).expanded);
        QVERIFY(rktest::waitFor([&] { return v.visualRect(idx).height() == closedH; }, 2000));
    }

    // Text can be selected while the answer still streams: the selection stays as text arrives (the overlay takes
    // the new text once the mouse is up), and the view holds still under it, following again once it closes.
    void selectionSurvivesStreaming() {
        rk::ui::TranscriptModel m;
        auto delta = [&](const QString& d) {
            m.applyFrame(QJsonObject{{"type", "message_update"},
                                     {"assistantMessageEvent", QJsonObject{{"type", "text_delta"}, {"delta", d}, {"contentIndex", 0}}}});
        };
        m.applyFrame(QJsonObject{{"type", "message_start"}, {"message", QJsonObject{{"role", "assistant"}}}});
        delta(QStringLiteral("The decryptor sits at 0x401000 and runs RC4 over the config."));
        int row = -1;
        QVERIFY(rktest::waitFor([&] {
            for (int i = 0; i < m.rowCount(); ++i)
                if (m.at(i).kind == ItemKind::Text && m.at(i).text.contains("config")) row = i;
            return row >= 0;
        }, 2000));
        TranscriptView v;
        v.resize(600, 300);
        v.setTranscriptModel(&m);
        v.show();
        QVERIFY(QTest::qWaitForWindowExposed(&v));
        const QModelIndex idx = m.index(row, 0);
        QVERIFY(rktest::waitFor([&] { return v.visualRect(idx).height() > 0; }, 2000));
        // press on the text: the selection overlay opens; select its first word with the mouse up again
        QPointer<QTextBrowser> sel;
        const QRect r = v.visualRect(idx);
        for (int x = r.left() + 10; x < r.right() && !sel; x += 8) {
            QTest::mousePress(v.viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(x, r.top() + r.height() / 2));
            QCoreApplication::processEvents();
            sel = v.viewport()->findChild<QTextBrowser*>(QStringLiteral("rk_selection"));
        }
        QVERIFY(sel);
        QTest::mouseRelease(sel->viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(2, 2));
        QTextCursor c(sel->document());
        c.movePosition(QTextCursor::EndOfWord, QTextCursor::KeepAnchor);
        sel->setTextCursor(c);
        QCOMPARE(sel->textCursor().selectedText(), QStringLiteral("The"));
        const int scrolled = v.verticalScrollBar()->value();
        // more text streams in, past the bottom of the view
        for (int i = 0; i < 40; ++i) delta(QStringLiteral("\n\nStep %1 of the key schedule.").arg(i));
        QTRY_VERIFY_WITH_TIMEOUT(m.at(row).text.contains("Step 39"), 2000);
        QTRY_VERIFY_WITH_TIMEOUT(v.verticalScrollBar()->maximum() > scrolled + 100, 2000);
        QTRY_VERIFY_WITH_TIMEOUT(sel && sel->toPlainText().contains("Step 39"), 2000);
        QTest::qWait(50);  // a closed overlay would be gone by now (deferred delete)
        QVERIFY(sel && sel->isVisible());
        QCOMPARE(sel->textCursor().selectedText(), QStringLiteral("The"));  // the selection stayed
        QCOMPARE(v.verticalScrollBar()->value(), scrolled);                 // the view held still under it
        // while the mouse is down in it (a drag), its text holds; the release brings in what streamed meanwhile
        QTest::mousePress(sel->viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(4, 4));
        delta(QStringLiteral("\n\nStep 40, during the drag."));
        QTRY_VERIFY_WITH_TIMEOUT(m.at(row).text.contains("Step 40"), 2000);
        QTest::qWait(100);
        QVERIFY(sel && !sel->toPlainText().contains("Step 40"));
        QTest::mouseRelease(sel->viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(30, 4));
        QTRY_VERIFY_WITH_TIMEOUT(sel && sel->toPlainText().contains("Step 40"), 2000);
        sel->clearFocus();  // the selection ends: the view follows the answer again
        QTRY_VERIFY_WITH_TIMEOUT(!sel, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(v.verticalScrollBar()->value(), v.verticalScrollBar()->maximum(), 2000);
    }

    // "@" offers what a message can bring; a function kind goes on to the functions (the cursor's first, then by
    // name, filtered as the user types), "@name" finds functions directly, Backspace edits a token like any text and
    // brings the list back; what cannot be had is greyed. A dropped file becomes an attachment that stays with the
    // draft and goes out with the message.
    void composerMentionsAndFiles() {
        rk::PanelCore panel;
        panel.resize(900, 700);
        panel.show();
        panel.setDatabase(db);
        clickTool(&panel, "New chat");
        auto* edit = panel.findChild<rk::ui::ComposerEdit*>();
        auto* composer = panel.findChild<rk::ui::Composer*>();
        QVERIFY(edit && composer);
        edit->setFocus();
        // a function whose name only holds "sub_402": it must come after the one whose name starts with it
        auto* fake = static_cast<rktest::FakeHost*>(db->host.get());
        {
            std::lock_guard<std::mutex> g(fake->mu);
            fake->names.insert(0x400500, QStringLiteral("init_sub_402"));
        }
        // a kind, then its function
        QTest::keyClicks(edit, "explain @pse");
        QVERIFY(composer->mentionOpen());
        QTest::keyClick(edit, Qt::Key_Return);
        QCOMPARE(edit->toPlainText(), QStringLiteral("explain @pseudocode:"));
        QVERIFY(composer->mentionOpen());  // now the functions
        QTest::keyClicks(edit, "sub_402");
        QTest::keyClick(edit, Qt::Key_Return);
        QCOMPARE(edit->toPlainText(), QStringLiteral("explain @pseudocode:sub_402000 "));
        {
            std::lock_guard<std::mutex> g(fake->mu);
            fake->names.remove(0x400500);
        }
        QVERIFY(!composer->mentionOpen());
        QVERIFY(shown(&panel)->rowCount() == 0);  // Enter took the mention, it sent nothing
        // Backspace edits the token, and the list comes back to choose again
        for (int i = 0; i < 6; ++i) QTest::keyClick(edit, Qt::Key_Backspace);
        QCOMPARE(edit->toPlainText(), QStringLiteral("explain @pseudocode:sub_4"));
        QVERIFY(composer->mentionOpen());
        QTest::keyClick(edit, Qt::Key_Return);  // the first match
        QCOMPARE(edit->toPlainText(), QStringLiteral("explain @pseudocode:sub_401000 "));
        // the cursor's function comes first after the colon
        QTest::keyClicks(edit, "@xrefs:");
        QVERIFY(composer->mentionOpen());
        QTest::keyClick(edit, Qt::Key_Return);
        QCOMPARE(edit->toPlainText(), QStringLiteral("explain @pseudocode:sub_401000 @xrefs:sub_401000 "));
        // "@name" finds functions directly, and an address too
        QTest::keyClicks(edit, "@sub_4020");
        QVERIFY(composer->mentionOpen());
        QTest::keyClick(edit, Qt::Key_Return);
        QTest::keyClicks(edit, "@0x402010");
        QTest::keyClick(edit, Qt::Key_Return);
        QCOMPARE(edit->toPlainText(),
                 QStringLiteral("explain @pseudocode:sub_401000 @xrefs:sub_401000 @pseudocode:sub_402000 @pseudocode:0x402010 "));
        QCOMPARE(rk::findMentions(edit->toPlainText()).size(), 4);
        // nothing is selected in the host: the entry is there, greyed, and Enter does not take it
        edit->setPlainText(QStringLiteral("explain "));
        edit->moveCursor(QTextCursor::End);
        QTest::keyClicks(edit, "@selec");
        QVERIFY(composer->mentionOpen());
        QTest::keyClick(edit, Qt::Key_Return);
        QCOMPARE(edit->toPlainText(), QStringLiteral("explain @selec"));
        QVERIFY(shown(&panel)->rowCount() == 0);
        for (int i = 0; i < 6; ++i) QTest::keyClick(edit, Qt::Key_Backspace);
        QCOMPARE(edit->toPlainText(), QStringLiteral("explain "));

        const QString file = dir.path() + "/notes.txt";
        QVERIFY(rk::writeFileAtomic(file, "C2 at example.org"));
        auto* mime = new QMimeData;
        mime->setUrls({QUrl::fromLocalFile(file)});
        QGuiApplication::clipboard()->setMimeData(mime);
        edit->paste();
        QCOMPARE(composer->attachments().size(), 1);
        QCOMPARE(edit->toPlainText(), QStringLiteral("explain "));  // not pasted as a URL
        rk::ui::ComposerDraft draft = composer->takeDraft();
        QVERIFY(composer->attachments().isEmpty());
        QCOMPARE(draft.attachments.size(), 1);
        composer->restoreDraft(std::move(draft));
        QCOMPARE(composer->attachments().first().path, QFileInfo(file).absoluteFilePath());
        QToolButton* send = panel.findChild<QToolButton*>("rk_send");
        send->click();
        QVERIFY(composer->attachments().isEmpty());
        QVERIFY2(rktest::waitFor([&] { return texts(&panel, ItemKind::User).contains("explain\n[attached: notes.txt]"); }, 30000),
                 qPrintable(texts(&panel, ItemKind::User).join(" | ")));
        QVERIFY(rktest::waitFor([&] { return idle(&panel); }, 30000));
    }

    // An image pasted into the composer goes to omc with the next message: omc echoes the message with it.
    void pastedImageGoesWithTheMessage() {
        rk::PanelCore panel;
        panel.resize(900, 700);
        panel.show();
        panel.setDatabase(db);
        clickTool(&panel, "New chat");
        QImage img(40, 30, QImage::Format_RGB32);
        img.fill(Qt::red);
        auto* mime = new QMimeData;
        mime->setImageData(img);
        QGuiApplication::clipboard()->setMimeData(mime);
        auto* edit = panel.findChild<rk::ui::ComposerEdit*>();
        auto* composer = panel.findChild<rk::ui::Composer*>();
        QVERIFY(edit && composer);
        edit->setFocus();
        edit->paste();
        QCOMPARE(composer->imageCount(), 1);
        QVERIFY(edit->toPlainText().isEmpty());  // the image is not pasted as text
        composer->setText("say:seen");
        QToolButton* send = panel.findChild<QToolButton*>("rk_send");
        QVERIFY(send && send->isEnabled());
        send->click();
        QCOMPARE(composer->imageCount(), 0);
        QVERIFY2(rktest::waitFor([&] { return texts(&panel, ItemKind::User).contains("say:seen\n[1 image]"); }, 30000),
                 qPrintable(texts(&panel, ItemKind::User).join(" | ")));
        QVERIFY(rktest::waitFor([&] { return idle(&panel); }, 30000));
    }

    // The same in a live chat: the streamed thought is done when the turn ends, and its header folds it.
    void liveThinkingToggles() {
        rk::PanelCore panel;
        panel.resize(900, 700);
        panel.show();
        panel.setDatabase(db);
        clickTool(&panel, "New chat");
        panel.submitToCurrentChat("think:weighing the options\\nat length|the answer");
        QVERIFY(rktest::waitFor([&] { return texts(&panel, ItemKind::Text).join('\n').contains("the answer"); }, 30000));
        QVERIFY(rktest::waitFor([&] { return idle(&panel); }, 30000));
        TranscriptModel* m = shown(&panel);
        int row = -1;
        for (int i = 0; i < m->rowCount(); ++i)
            if (m->at(i).kind == ItemKind::Thinking) row = i;
        QVERIFY(row >= 0);
        QVERIFY2(!m->at(row).streaming, "the thought still streams after the turn");
        TranscriptView* v = transcript(&panel);
        const QModelIndex idx = m->index(row, 0);
        const bool was = m->at(row).expanded;
        const QRect r = v->visualRect(idx);
        QTest::mouseClick(v->viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(r.left() + 40, r.top() + 6));
        QCOMPARE(m->at(row).expanded, !was);
        const int h = v->visualRect(idx).height();
        QTest::mouseClick(v->viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(r.left() + 40, r.top() + 6));
        QCOMPARE(m->at(row).expanded, was);
        QVERIFY(rktest::waitFor([&] { return v->visualRect(idx).height() != h; }, 2000));
    }
};
RK_TEST(UiTest)

// The plan card on its own (no chat): it builds, an unticked step leaves the plan and Approve says how many run.
class PlanCardTest : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void untickedStepLeavesThePlan() {
        TranscriptItem item;
        item.kind = ItemKind::Decision;
        item.requestId = 1;
        item.payload = QJsonObject{{"kind", "plan"},
                                   {"payload", QJsonObject{{"steps", QJsonArray{"Find `main`", "Rename it", "Comment it"}}}}};
        std::unique_ptr<TranscriptCard> card(TranscriptCard::create(item, nullptr, nullptr));
        QVERIFY(card);
        const QList<QCheckBox*> boxes = card->findChildren<QCheckBox*>();
        QCOMPARE(boxes.size(), 3);
        QPushButton* approve = nullptr;
        for (QPushButton* b : card->findChildren<QPushButton*>())
            if (b->text().startsWith("Approve")) approve = b;
        QVERIFY(approve);
        QCOMPARE(approve->text(), QString("Approve"));
        boxes[1]->setChecked(false);
        QCOMPARE(approve->text(), QString("Approve 2 step(s)"));
        QString answer;
        QObject::connect(card.get(), &TranscriptCard::answered, [&](const QString& a) { answer = a; });
        approve->click();
        QCOMPARE(answer, QString("Approved 2 edited step(s)"));
    }
};
RK_TEST(PlanCardTest)

// The model's options on a question card: one per row, as wide as the card, elided to it with the full text as the
// tooltip; the answer is the full text.
class QuestionCardTest : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void longOptionsStackOnePerRow() {
        const QString longOption =
            QStringLiteral("Rename every function in the networking module after its role, then comment each handler");
        TranscriptItem item;
        item.kind = ItemKind::Question;
        item.requestId = 1;
        item.payload = QJsonObject{{"question", "Which one?"}, {"options", QJsonArray{"Short", longOption, "Third"}}};
        std::unique_ptr<TranscriptCard> card(TranscriptCard::create(item, nullptr, nullptr));
        QVERIFY(card);
        card->resize(240, card->heightFor(240));
        card->show();
        card->layout()->activate();
        QCoreApplication::processEvents();
        QCOMPARE(card->width(), 240);

        const QList<QPushButton*> buttons = card->findChildren<QPushButton*>();
        QCOMPARE(buttons.size(), 3);
        QVERIFY2(buttons[0]->width() >= card->width() - 30, qPrintable(QString::number(buttons[0]->width())));
        for (int i = 1; i < buttons.size(); ++i) {
            QCOMPARE(buttons[i]->x(), buttons[0]->x());
            QCOMPARE(buttons[i]->width(), buttons[0]->width());
            QVERIFY(buttons[i]->y() > buttons[i - 1]->geometry().bottom());
        }
        QVERIFY(buttons[2]->geometry().bottom() < card->height());
        QCOMPARE(buttons[0]->text(), QStringLiteral("Short"));
        QPushButton* option = buttons[1];
        QCOMPARE(option->toolTip(), longOption);
        QVERIFY2(option->text().endsWith(QChar(0x2026)), qPrintable(option->text()));
        QVERIFY(option->fontMetrics().horizontalAdvance(option->text()) < option->width());

        QString answer;
        QObject::connect(card.get(), &TranscriptCard::answered, [&](const QString& a) { answer = a; });
        option->click();
        QCOMPARE(answer, longOption);
    }
};
RK_TEST(QuestionCardTest)

QJsonArray todoPhases(const char* first, const char* second) {
    return QJsonArray{QJsonObject{{"name", "Work"},
                                  {"tasks", QJsonArray{QJsonObject{{"content", "one"}, {"status", first}},
                                                       QJsonObject{{"content", "two"}, {"status", second}}}}}};
}

// The todo list folds by itself once every task is done, and unfolds when open tasks come back.
class ActivityStripTest : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void finishedTodoFolds() {
        const auto phases = &todoPhases;
        rk::ui::ActivityStrip strip;
        rk::ui::ChatActivity a;
        a.todoPhases = phases("completed", "in_progress");
        strip.setActivity(a);
        QVERIFY(strip.todoExpanded());
        a.todoPhases = phases("completed", "completed");
        strip.setActivity(a);
        QVERIFY(!strip.todoExpanded());
        strip.setActivity(a);  // still finished: stays folded
        QVERIFY(!strip.todoExpanded());
        a.todoPhases = phases("completed", "pending");
        strip.setActivity(a);
        QVERIFY(strip.todoExpanded());
    }
};
RK_TEST(ActivityStripTest)

#include "test_ui.moc"
