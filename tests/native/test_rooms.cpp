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

    // Runs `prompt` in a new chat on `a`, denying every permission card.
    Run run(const QString& prompt) {
        Run r;
        rk::ChatSession chat(a, a->chats->create());
        QObject::connect(&chat, &rk::ChatSession::frame, [&](const QJsonObject& f) {
            const QString type = f.value("type").toString();
            if (type == QLatin1String("tool_execution_end")) r.tools << QString::fromUtf8(QJsonDocument(f).toJson(QJsonDocument::Compact));
            if (type == QLatin1String("message_end")) r.messages << QString::fromUtf8(QJsonDocument(f).toJson(QJsonDocument::Compact));
            if (type != QLatin1String("rikugan_permission")) return;
            r.cards << f.value("kind").toString() + ':' + f.value("tool").toString();
            chat.answerPermission(f.value("key").toString(), rk::PermissionChoice::Deny);
        });
        QObject::connect(&chat, &rk::ChatSession::promptFinished, [&] { r.done = true; });
        chat.sendPrompt(prompt);
        rktest::waitFor([&] { return r.done; }, 60000);
        return r;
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
        const Run r = run(calls({write("agent://b.bndb", "say:b.bndb decrypts with RC4 at 0x401000"), QJsonArray{"wait", QJsonObject{}},
                                 write("notes.txt", "x")}));
        QVERIFY(r.done);
        QCOMPARE(r.cards, QStringList{"write:write"});
        // the answer reaches the chat (as the wait's result or a message of its own), from b.bndb, not the question
        bool answered = false;
        for (const QString& f : r.tools + r.messages)
            answered |= f.contains("b.bndb decrypts with RC4 at 0x401000") && !f.contains("say:b.bndb decrypts");
        QVERIFY2(answered, qPrintable((r.tools + r.messages).join('\n')));
        QVERIFY2(!r.tools.value(1).contains("Nothing to wait for"), qPrintable(r.tools.value(1)));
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
        const QList<rk::RoomMessage> posts = rk::RoomStore::instance().messages("loader-family", 0);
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
