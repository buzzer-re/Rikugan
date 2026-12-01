// Rooms and questions between the databases open in one host (IrcBridge.h): a chat's `write agent://<database>` is
// answered by that database's read-only agent into the asking chat, `write agent://#room` lands in the room's log and
// the other databases answer there, and the log itself (Rooms.h) survives damage.
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "FakeHost.h"
#include "ScriptedMock.h"
#include "TestEnv.h"
#include "common/agent/ChatContext.h"
#include "common/agent/ChatSession.h"
#include "common/agent/ChatTools.h"
#include "common/agent/Databases.h"
#include "common/agent/DbContext.h"
#include "common/agent/IrcBridge.h"
#include "common/agent/Rooms.h"
#include "common/config/RikuganConfig.h"
#include "common/tools/ToolDispatcher.h"
#include "common/ui/rooms/RoomsPage.h"

namespace {

class NamedHost : public rktest::FakeHost {
public:
    explicit NamedHost(QString id) : id_(std::move(id)) {}
    QString databaseInstanceId() override { return id_; }

private:
    QString id_;
};

struct Run {
    bool done = false;
    QStringList tools;     // every tool_execution_end frame, as JSON
    QStringList messages;  // every message_end frame, as JSON
    QStringList cards;     // "kind:tool" of every permission card
};

// A ScriptedMock script (built as JSON: moc reads the `//` of agent:// in a raw string as a comment)
QString calls(std::initializer_list<QJsonArray> steps) {
    QJsonArray script;
    for (const QJsonArray& s : steps) script.append(s);
    return "calls:" + QString::fromUtf8(QJsonDocument(script).toJson(QJsonDocument::Compact));
}
QJsonArray write(const QString& path, const QString& content) { return {"write", QJsonObject{{"path", path}, {"content", content}}}; }

}  // namespace

class RoomsTest : public QObject {
    Q_OBJECT

    QTemporaryDir dir;
    rktest::ScriptedMock mock;
    std::shared_ptr<rk::DbContext> a, b;
    QString savedModel;
    bool savedAutoAnswer = true;
    bool savedAllowFiles = false;

    std::shared_ptr<rk::DbContext> makeDb(const QString& id, const QString& path) {
        QDir().mkpath(QFileInfo(path).absolutePath());
        auto h = std::make_unique<NamedHost>(id);
        h->dbPath = path;
        return rk::DbContext::create(std::move(h));
    }

    // Records what `chat` shows (frames as JSON by type, room cards, busy changes), denying every permission card.
    struct Watch {
        QStringList tools, messages, rooms, cards, ends;
        int busyOn = 0;
        bool done = false;
    };
    static void watch(rk::ChatSession& chat, Watch& w) {
        QObject::connect(&chat, &rk::ChatSession::frame, &chat, [&chat, &w](const QJsonObject& f) {
            const QString type = f.value("type").toString();
            const QString json = QString::fromUtf8(QJsonDocument(f).toJson(QJsonDocument::Compact));
            if (type == QLatin1String("tool_execution_end")) w.tools << json;
            if (type == QLatin1String("message_end")) w.messages << json;
            if (type == QLatin1String("rikugan_room")) w.rooms << json;
            if (type == QLatin1String("agent_end")) w.ends << json;
            if (type != QLatin1String("rikugan_permission")) return;
            w.cards << f.value("kind").toString() + ':' + f.value("tool").toString();
            chat.answerPermission(f.value("key").toString(), rk::PermissionChoice::Deny);
        });
        QObject::connect(&chat, &rk::ChatSession::busyChanged, &chat, [&w](bool busy) { w.busyOn += busy ? 1 : 0; });
        QObject::connect(&chat, &rk::ChatSession::promptFinished, &chat, [&w] { w.done = true; });
    }

    // Runs `prompt` in `chat` and waits for it to end.
    static void runIn(rk::ChatSession& chat, Watch& w, const QString& prompt) {
        w.done = false;
        chat.sendPrompt(prompt);
        rktest::waitFor([&] { return w.done; }, 60000);
    }

    // Runs `prompt` in a new chat on `a`, which closes after it.
    Run run(const QString& prompt) {
        rk::ChatSession chat(a, a->chats->create());
        Watch w;
        watch(chat, w);
        runIn(chat, w, prompt);
        return Run{w.done, w.tools, w.messages, w.cards};
    }

    static bool said(const Watch& w, const QString& text) {
        for (const QString& m : w.messages)
            if (m.contains(text) && m.contains("\"role\":\"assistant\"")) return true;
        return false;
    }

    // The answer to `postId` in `room` from `from`, once it is there.
    std::optional<rk::RoomMessage> answer(const QString& room, const QString& postId, const QString& from, int ms = 60000) {
        std::optional<rk::RoomMessage> found;
        rktest::waitFor([&] {
            for (const rk::RoomMessage& m : rk::RoomStore::instance().messages(room, 0))
                if (m.replyTo == postId && m.from == from) found = m;
            return found.has_value();
        }, ms);
        return found;
    }

    QList<rk::RoomMessage> answersTo(const QString& room, const QString& postId) {
        QList<rk::RoomMessage> out;
        for (const rk::RoomMessage& m : rk::RoomStore::instance().messages(room, 0))
            if (m.replyTo == postId) out << m;
        return out;
    }

private Q_SLOTS:
    void initTestCase() {
        QVERIFY(dir.isValid());
        QVERIFY(mock.start(dir.path()));
        rk::RikuganConfig& cfg = rk::RikuganConfig::instance();
        savedModel = cfg.model;
        savedAutoAnswer = cfg.roomsAutoAnswer;
        savedAllowFiles = cfg.autoAllowFiles;
        // the chats and the answering agents run on the scripted mock, which reads scripts anywhere in a prompt
        cfg.model = QString::fromLatin1(rktest::ScriptedMock::kModel);
        cfg.autoAllowFiles = false;
        rk::RoomStore::instance().setRoot(dir.filePath("rooms"));
        a = makeDb("rooms-a", dir.filePath("a.bndb"));
        b = makeDb("rooms-b", dir.filePath("b.bndb"));
        // the bridge is on where the host holds several databases
        rk::databases::setTabOpener([](const QString&, const std::shared_ptr<rk::CancelToken>&, QString*) { return nullptr; });
    }

    void cleanupTestCase() {
        rk::databases::setTabOpener(nullptr);
        a->stopBackgroundWork();
        b->stopBackgroundWork();
        rk::RikuganConfig& cfg = rk::RikuganConfig::instance();
        cfg.model = savedModel;
        cfg.roomsAutoAnswer = savedAutoAnswer;
        cfg.autoAllowFiles = savedAllowFiles;
        rk::RoomStore::instance().setRoot({});
        mock.stop();
    }

    void storeCutsLongPostsAndSkipsDamage() {
        QCOMPARE(rk::RoomStore::slug("#Lab Notes!"), QString("lab-notes"));
        QCOMPARE(rk::RoomStore::slug("--a--b--"), QString("a-b"));
        QCOMPARE(rk::RoomStore::slug("!!!"), QString());
        QCOMPARE(rk::RoomStore::slug(QString(39, 'x') + " y"), QString(39, 'x'));  // no dash left at the cut

        rk::RoomStore& store = rk::RoomStore::instance();
        QString error;
        rk::RoomMessage m;
        m.room = "!!!";
        m.from = "a.bndb";
        m.body = "hello";
        QVERIFY(!store.post(m, &error) && !error.isEmpty());
        m.room = "#Store Test";
        m.body = "   ";
        QVERIFY(!store.post(m, &error));
        QVERIFY(!QFileInfo::exists(dir.filePath("rooms/store-test")));  // nothing created for a refused post

        m.body = QString(rk::RoomStore::kMaxBody + 100, 'z');
        const std::optional<rk::RoomMessage> first = store.post(m, &error);
        QVERIFY2(first, qPrintable(error));
        QCOMPARE(first->room, QString("store-test"));
        QVERIFY(first->body.startsWith(QString(rk::RoomStore::kMaxBody, 'z') + "\n[... cut"));
        {
            QFile log(dir.filePath("rooms/store-test/messages.jsonl"));
            QVERIFY(log.open(QIODevice::Append));
            log.write("{\"id\": \"broken\", \"bo\n");  // a writer that died mid-line
        }
        m.from = "you";
        m.body = "after the damage";
        const std::optional<rk::RoomMessage> second = store.post(m, &error);
        QVERIFY2(second, qPrintable(error));

        const QList<rk::RoomMessage> all = store.messages("store-test", 0);
        QCOMPARE(all.size(), 2);
        QCOMPARE(all.last().body, QString("after the damage"));
        QCOMPARE(store.messages("store-test", 1).size(), 1);
        QCOMPARE(store.message("store-test", first->id)->from, QString("a.bndb"));
        rk::RoomInfo info;
        for (const rk::RoomInfo& r : store.rooms())
            if (r.id == "store-test") info = r;
        QCOMPARE(info.messages, 2);  // the damaged line is no message
        QCOMPARE(info.members, QStringList{"a.bndb"});  // the user is no member
        QCOMPARE(info.lastAt, second->ts);
    }

    // A database's address is its file name, made unique among the open ones; list_databases shows it.
    void addressesAreUniqueFileNames() {
        auto twin = makeDb("rooms-twin", dir.filePath("other/B.bndb"));
        QCOMPARE(rk::irc::databaseAddress(*a), QString("a.bndb"));
        QCOMPARE(rk::irc::databaseAddress(*twin), QString("B.bndb-2"));
        QCOMPARE(rk::irc::databaseAt("b.BNDB-2"), twin);
        QCOMPARE(rk::irc::databaseAt("b.bndb"), b);
        QVERIFY(!rk::irc::databaseAt("#b.bndb"));
        rk::ChatContext chat;
        chat.dbId = a->dbId;
        chat.db = a;
        chat.host = a->host.get();
        chat.registry = &a->registry;
        chat.cache = &a->cache;
        const QString listed = rk::ToolDispatcher::runDirect(*a->host, a->registry, &chat, "list_databases", {});
        QVERIFY2(listed.contains("address B.bndb-2"), qPrintable(listed));
        twin->stopBackgroundWork();
    }

    // A question to another database: no card, and the other database's read-only agent answers into the chat's wait.
    // A file write in the same chat still asks.
    void directQuestionIsAnsweredIntoTheChat() {
        // a file write asks; the message to the other database does not
        const Run r = run(calls({write("notes.txt", "x"), write("agent://b.bndb", "say:b.bndb decrypts with RC4 at 0x401000"),
                                 QJsonArray{"wait", QJsonObject{}}}));
        QVERIFY(r.done);
        QCOMPARE(r.cards, QStringList{"write:write"});
        // wait is there and waits: the answer ends it and reaches the turn, from b.bndb, not the question
        const QString waited = r.tools.value(2);
        QVERIFY2(waited.contains("\"toolName\":\"wait\"") && !waited.contains("not found") && !waited.contains("Nothing to wait for"),
                 qPrintable(waited));
        bool answered = false;
        for (const QString& f : r.tools + r.messages)
            answered |= f.contains("b.bndb decrypts with RC4 at 0x401000") && !f.contains("say:b.bndb decrypts");
        QVERIFY2(answered, qPrintable((r.tools + r.messages).join('\n')));
        // asking its own database is refused
        const Run self = run(calls({write("agent://a.bndb", "hello")}));
        QVERIFY2(self.tools.value(0).contains("own database"), qPrintable(self.tools.join('\n')));
    }

    // A room post: kept in the room, answered there by the other database; NO_ANSWER keeps the room quiet.
    void roomPostIsAnsweredInTheRoom() {
        const Run r = run(calls({write("agent://#loader-family", "say:NO_ANSWER"),
                                 write("agent://#loader-family", "say:b.bndb shares the RC4 key")}));
        QVERIFY(r.done);
        QVERIFY(r.cards.isEmpty());
        // the posts only: b's answer may already be there
        QList<rk::RoomMessage> posts;
        for (const rk::RoomMessage& m : rk::RoomStore::instance().messages("loader-family", 0))
            if (m.type == QLatin1String("post")) posts << m;
        QCOMPARE(posts.size(), 2);
        QCOMPARE(posts.first().from, QString("a.bndb"));
        const auto got = answer("loader-family", posts.last().id, "b.bndb");
        QVERIFY(got);
        QCOMPARE(got->body, QString("b.bndb shares the RC4 key"));
        QCOMPARE(got->type, QString("answer"));
        // the responder answers in order: the first post was handled before, and said nothing
        QVERIFY(answersTo("loader-family", posts.first().id).isEmpty());
        QCOMPARE(answersTo("loader-family", posts.last().id).size(), 1);  // a's own post is not a's question
    }

    // The user's post reaches every open database; with rooms_auto_answer off nobody answers.
    void userPostsFollowTheSetting() {
        rk::RikuganConfig::instance().roomsAutoAnswer = false;
        QString error;
        QVERIFY(rk::irc::userPost("ops", "say:quiet", &error));
        rk::RikuganConfig::instance().roomsAutoAnswer = true;
        QVERIFY(rk::irc::userPost("ops", "say:seen here", &error));
        const QList<rk::RoomMessage> posts = rk::RoomStore::instance().messages("ops", 0);
        QCOMPARE(posts.size(), 2);
        QCOMPARE(posts.first().from, QString("you"));
        QVERIFY(answer("ops", posts.last().id, "a.bndb"));
        QVERIFY(answer("ops", posts.last().id, "b.bndb"));
        QVERIFY(answersTo("ops", posts.first().id).isEmpty());
    }

    // A room post reaches the other database's open chat, which is woken (idle) and reads it; both chats show it.
    void roomPostWakesTheOtherChat() {
        rk::ChatSession chatA(a, a->chats->create()), chatB(b, b->chats->create());
        Watch wa, wb;
        watch(chatA, wa);
        watch(chatB, wb);
        runIn(chatB, wb, "say:ready");
        QVERIFY(wb.done && !chatB.busy());
        runIn(chatA, wa, calls({write("agent://#lab", "say:b read the post")}));
        QVERIFY(wa.done);
        QVERIFY2(wa.rooms.size() == 1 && wa.rooms[0].contains("\"direction\":\"out\"") && wa.rooms[0].contains("\"reached\":1"),
                 qPrintable(wa.rooms.join('\n')));
        QVERIFY2(rktest::waitFor([&] { return said(wb, "b read the post"); }, 60000), qPrintable(wb.messages.join('\n')));
        QVERIFY(wb.rooms.size() == 1 && wb.rooms[0].contains("\"direction\":\"in\"") && wb.rooms[0].contains("a.bndb"));
        // the woken run held the chat busy and let it go
        QVERIFY(rktest::waitFor([&] { return !chatB.busy(); }, 30000));
        QCOMPARE(wb.busyOn, 2);
        // a run's end reaches the chat without the run's messages again
        QVERIFY(!wb.ends.isEmpty());
        for (const QString& e : std::as_const(wb.ends)) QCOMPARE(e, QStringLiteral("{\"type\":\"agent_end\"}"));
    }

    // A direct message goes to the other database's open chat; its agent's reply ends the asker's wait.
    void directMessageReachesTheOtherChat() {
        rk::ChatSession chatA(a, a->chats->create()), chatB(b, b->chats->create());
        Watch wa, wb;
        watch(chatA, wa);
        watch(chatB, wb);
        runIn(chatB, wb, "say:ready");
        const QString reply = calls({write("agent://a.bndb", "answer from b")});
        runIn(chatA, wa, calls({write("agent://b.bndb", reply), QJsonArray{"wait", QJsonObject{}}}));
        QVERIFY(wa.done);
        // the reply reaches a's turn (it ends a's wait and follows as a message), not as a's own script
        bool reached = false;
        for (const QString& f : wa.tools + wa.messages) reached |= f.contains("answer from b") && !f.contains("calls:");
        QVERIFY2(reached, qPrintable((wa.tools + wa.messages).join('\n')));
        QVERIFY(wb.tools.value(0).contains("Sent to a.bndb"));  // b's reply reached a's running chat
        QVERIFY2(wa.rooms.size() == 2 && wa.rooms[0].contains("\"direction\":\"out\"") && wa.rooms[1].contains("\"direction\":\"in\""),
                 qPrintable(wa.rooms.join('\n')));
    }

    // list_rooms and read_room show what the rooms hold: who wrote what, which post an answer answers.
    void roomToolsShowTheRooms() {
        rk::ChatContext chat;
        chat.dbId = a->dbId;
        chat.db = a;
        chat.host = a->host.get();
        chat.registry = &a->registry;
        chat.cache = &a->cache;
        auto runTool = [&](const QString& tool, const QJsonObject& args) {
            return rk::ToolDispatcher::runDirect(*a->host, a->registry, &chat, tool, args);
        };
        const QString listed = runTool("list_rooms", {});
        QVERIFY2(listed.contains("#loader-family") && listed.contains("#lab") && listed.contains("This chat's database is a.bndb") &&
                     listed.contains("b.bndb"),
                 qPrintable(listed));
        const QString read = runTool("read_room", {{"room", "#loader-family"}});
        QVERIFY2(read.contains("b.bndb (answering a.bndb): b.bndb shares the RC4 key"), qPrintable(read));
        QVERIFY(runTool("read_room", {{"room", "#loader-family"}, {"limit", 1}}).contains("the last 1"));
        QVERIFY(runTool("read_room", {{"room", "nowhere"}}).contains("no messages"));
        QVERIFY(rk::chatToolVisible(chat, "read_room"));
        chat.depth = 1;  // subagents keep to their own database
        QVERIFY(!rk::chatToolVisible(chat, "read_room"));
    }

    // A run that a message woke wakes no idle chat (it would answer back forever); a run the user started does.
    void wokenRunsWakeNoIdleChat() {
        rk::ChatSession chatA(a, a->chats->create()), chatB(b, b->chats->create());
        Watch wa, wb;
        watch(chatA, wa);
        watch(chatB, wb);
        runIn(chatA, wa, "say:ready");
        runIn(chatB, wb, "say:ready");
        auto sender = std::make_shared<rk::ChatContext>();
        sender->chatId = QStringLiteral("woken-sender");
        sender->dbId = a->dbId;
        sender->db = a;
        sender->host = a->host.get();
        sender->registry = &a->registry;
        sender->cache = &a->cache;
        auto send = [&](const QString& to, const QString& body) {
            rk::irc::outgoing(sender, {}, QJsonObject{{"id", "irc-t"}, {"to", to}, {"body", body}});
        };
        auto posts = [] { return rk::RoomStore::instance().messages("quiet", 0).size(); };
        sender->roomWoken = true;
        send("#quiet", "say:must not run");
        QVERIFY(rktest::waitFor([&] { return posts() == 1; }, 10000));
        send("b.bndb", "say:must not run either");
        QTest::qWait(1500);
        QCOMPARE(wb.busyOn, 1);  // only its own prompt
        QVERIFY(wb.rooms.isEmpty());
        sender->roomWoken = false;
        // the post wakes b; b's woken run posts in turn, which must not wake a's idle chat
        send("#quiet", calls({write("agent://#quiet", "say:echo to a")}));
        QVERIFY2(rktest::waitFor([&] { return posts() == 3; }, 60000), qPrintable(wb.tools.join('\n')));
        QVERIFY(rktest::waitFor([&] { return !wb.tools.isEmpty(); }, 30000));
        QVERIFY2(wb.tools.last().contains("wakes no idle chat"), qPrintable(wb.tools.last()));
        QVERIFY(!said(wb, "must not run"));
        QVERIFY(rktest::waitFor([&] { return !chatB.busy(); }, 30000));
        QTest::qWait(1000);
        QCOMPARE(wa.busyOn, 1);  // only its own prompt
        QVERIFY(wa.rooms.isEmpty());
    }

    // A chat that answers a room post by messaging its sender (a database, or the user) answers in the room: the room
    // gets the answer under the post, and the asking chat gets it too.
    void replyToARoomPostLandsInTheRoom() {
        rk::ChatSession chatA(a, a->chats->create()), chatB(b, b->chats->create());
        Watch wa, wb;
        watch(chatA, wa);
        watch(chatB, wb);
        runIn(chatB, wb, "say:ready");
        runIn(chatA, wa, calls({write("agent://#replies", calls({write("agent://a.bndb", "the key is at 0x40a000")})),
                                QJsonArray{"wait", QJsonObject{}}}));
        const QList<rk::RoomMessage> first = rk::RoomStore::instance().messages("replies", 0);
        QVERIFY(!first.isEmpty());
        const auto got = answer("replies", first.first().id, "b.bndb");
        QVERIFY2(got, qPrintable(wb.tools.join('\n')));
        QCOMPARE(got->body, QString("the key is at 0x40a000"));
        QVERIFY2(rktest::waitFor([&] { return !wb.tools.isEmpty() && wb.tools.last().contains("Answered a.bndb's post in #replies"); }, 30000),
                 qPrintable(wb.tools.join('\n')));
        bool reached = false;
        for (const QString& f : wa.tools + wa.messages) reached |= f.contains("the key is at 0x40a000") && !f.contains("calls:");
        QVERIFY2(reached, qPrintable((wa.tools + wa.messages).join('\n')));
        // only its first message back answers the post: a second one is a direct message again
        QVERIFY(rktest::waitFor([&] { return !chatB.busy() && !chatA.busy(); }, 30000));

        // the user's post: "user" is no database, so its answer can only be the room's
        QString error;
        QVERIFY(rk::irc::userPost("asks", calls({write("agent://user", "answered for you")}), &error));
        const QString post = rk::RoomStore::instance().messages("asks", 0).first().id;
        QVERIFY(answer("asks", post, "a.bndb"));
        QVERIFY(answer("asks", post, "b.bndb"));
        QVERIFY(rktest::waitFor([&] { return !chatB.busy() && !chatA.busy(); }, 30000));
        // with no room post from the user to answer, writing to "user" says where the user reads
        const Run lone = run(calls({write("agent://user", "hello")}));
        QVERIFY2(lone.tools.value(0).contains("the user is not a database"), qPrintable(lone.tools.join('\n')));
    }

    // The room shows who is writing an answer: a woken chat until it posts or its run ends, a database's read-only
    // agent while it looks. The page says so, and stops saying it.
    void roomShowsWhoIsTyping() {
        rk::ui::RoomsPage page;
        page.resize(900, 600);
        page.show();
        page.setShown(true);
        auto typing = [](const QString& room) { return rk::RoomStore::instance().typing(room); };
        const QStringList both{"a.bndb", "b.bndb"};
        {
            rk::ChatSession chatA(a, a->chats->create()), chatB(b, b->chats->create());
            Watch wa, wb;
            watch(chatA, wa);
            watch(chatB, wb);
            runIn(chatA, wa, "say:ready");
            runIn(chatB, wb, "say:ready");
            QString error;
            // both chats are woken and work (slow_tool) before posting their answers
            QVERIFY(rk::irc::userPost("typing", calls({QJsonArray{"slow_tool", QJsonObject{}}, write("agent://#typing", "found it")}), &error));
            QVERIFY2(rktest::waitFor([&] { return typing("typing") == both; }, 10000), qPrintable(typing("typing").join(',')));
            // once the page lists the room (its refresh comes through the event loop)
            QVERIFY(rktest::waitFor([&] {
                page.selectRoom("typing");
                return page.selectedRoom() == QLatin1String("typing");
            }, 5000));
            QVERIFY2(rktest::waitFor([&] { return page.typingLine().startsWith("a.bndb and b.bndb are typing"); }, 5000),
                     qPrintable(page.typingLine()));
            QVERIFY(rktest::waitFor([&] { return typing("typing").isEmpty(); }, 30000));
            QVERIFY(rktest::waitFor([&] { return page.typingLine().isEmpty(); }, 5000));
            // the first database to post answered in the room (the mock may let the second drop its script when the
            // first's post arrives in its turn; its mark ends with its run then)
            bool found = false;
            for (const rk::RoomMessage& m : rk::RoomStore::instance().messages("typing", 0)) found |= m.body == QLatin1String("found it");
            QVERIFY(found);
            QVERIFY(rktest::waitFor([&] { return !chatA.busy() && !chatB.busy(); }, 30000));
            // posting ends the typing at once, while the run goes on
            QVERIFY(rk::irc::userPost("typing-post", calls({write("agent://#typing-post", "posted first"),
                                                            QJsonArray{"slow_tool", QJsonObject{}}}),
                                      &error));
            QVERIFY(rktest::waitFor([&] {
                int answers = 0;
                for (const rk::RoomMessage& m : rk::RoomStore::instance().messages("typing-post", 0)) answers += m.body == QLatin1String("posted first");
                return answers >= 1;
            }, 30000));
            QVERIFY(rktest::waitFor([&] { return typing("typing-post").size() < 2; }, 3000));
            QVERIFY(chatA.busy() || chatB.busy());  // still in slow_tool
            // a woken run that posts nothing stops typing when it ends
            QVERIFY(rk::irc::userPost("typing-quiet", "say:nothing to add", &error));
            QVERIFY(rktest::waitFor([&] { return wa.busyOn >= 3 && wb.busyOn >= 3 && !chatA.busy() && !chatB.busy(); }, 30000));
            QVERIFY2(typing("typing-quiet").isEmpty(), qPrintable(typing("typing-quiet").join(',')));
        }
        // no chat open: the read-only agents answer, typing while they look
        QString error;
        QVERIFY(rk::irc::userPost("typing-agents", calls({QJsonArray{"slow_tool", QJsonObject{}}}), &error));
        QVERIFY2(rktest::waitFor([&] { return typing("typing-agents") == both; }, 10000), qPrintable(typing("typing-agents").join(',')));
        QVERIFY(rktest::waitFor([&] { return typing("typing-agents").isEmpty(); }, 60000));
    }

    // The page shows what other binaries wrote as text, and counts what arrived while it was hidden.
    void pageEscapesAndCountsUnread() {
        rk::ui::RoomsPage page;
        QSignalSpy unread(&page, &rk::ui::RoomsPage::unreadChanged);
        page.setShown(false);
        rk::RoomMessage m;
        m.room = "page-test";
        m.from = "b.bndb";
        m.body = "<img src=x> <b>not bold</b>";
        QString error;
        QVERIFY(rk::RoomStore::instance().post(m, &error));
        QVERIFY(rktest::waitFor([&] { return !unread.isEmpty() && unread.last().first().toInt() == 1; }, 5000));
        // the room selected on a hidden page is not read either
        m.room = page.selectedRoom();
        QVERIFY(!m.room.isEmpty() && m.room != "page-test");
        m.body = "while hidden";
        QVERIFY(rk::RoomStore::instance().post(m, &error));
        QVERIFY(rktest::waitFor([&] { return unread.last().first().toInt() == 2; }, 5000));
        page.setShown(true);
        page.selectRoom("page-test");
        QVERIFY(rktest::waitFor([&] { return page.selectedRoom() == "page-test" && unread.last().first().toInt() == 0; }, 5000));
        QVERIFY2(page.streamText().contains("<img src=x> <b>not bold</b>"), qPrintable(page.streamText()));
    }
};
RK_TEST(RoomsTest)

#include "test_rooms.moc"
