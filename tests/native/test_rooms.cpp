// Rooms and messages between the chats of the databases open in one host (IrcBridge.h): a room's members are chats
// with handles, a post reaches every member chat but the sender's (those of the sender's database too), a closed member
// chat reopens to take it, a member of a closed database is named as not reached, `write agent://<handle>` and
// `write agent://<database>` reach one chat, and the log itself (Rooms.h) survives damage.
#include <list>

#include <QCheckBox>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QToolButton>
#include <QTreeWidget>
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
#include "common/ui/ChatHub.h"
#include "common/ui/rooms/RoomInviteDialog.h"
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

QString lastOf(const QStringList& l) { return l.isEmpty() ? QString() : l.last(); }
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
    std::list<Watch> watches;  // the hub's chats outlive a test function: their watches live until cleanup()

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

    // A chat of `db` held by the hub, as the panel's are (a room message reopens it there), and its watch.
    struct Chat {
        rk::ChatSession* session = nullptr;
        Watch* w = nullptr;
        rk::ChatSession& operator*() const { return *session; }
        rk::ChatSession* operator->() const { return session; }
    };
    Chat chatOn(const std::shared_ptr<rk::DbContext>& db) {
        rk::ChatSession* s = rk::ui::ChatHub::instance().add(db, db->chats->create()).session;
        Watch& w = watches.emplace_back();
        watch(*s, w);
        return Chat{s, &w};
    }
    // The same, after a first prompt: a used chat with a session file.
    Chat readyChat(const std::shared_ptr<rk::DbContext>& db) {
        Chat c = chatOn(db);
        runIn(*c, *c.w, "say:ready");
        return c;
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

    static rk::RoomMember member(const std::shared_ptr<rk::DbContext>& db, const Chat& c) {
        return *rk::irc::memberOf(db->dbId, c->chatId());
    }

    static void makeRoom(const QString& id, const QList<rk::RoomMember>& members) {
        QString error;
        QVERIFY2(rk::RoomStore::instance().create(id, "you", members, &error), qPrintable(error));
    }

    static QStringList chatsOf(const rk::RoomInfo& info) {
        QStringList out;
        for (const rk::RoomMember& m : info.members) out << m.db + '/' + m.chat;
        out.sort();
        return out;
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

    void closeChatsOf(const std::shared_ptr<rk::DbContext>& db) {
        rk::ui::ChatHub& hub = rk::ui::ChatHub::instance();
        const QStringList ids = hub.chats(db->dbId).keys();
        for (const QString& id : ids) {
            rk::ChatSession* s = hub.chats(db->dbId).value(id).session;
            // the watches go with the chats: nothing reaches them once disconnected
            QObject::disconnect(s, nullptr, s, nullptr);
            s->closeSession();
            hub.remove(db->dbId, id);
        }
        const QList<rk::ChatEntry> entries = db->chats->chats();
        for (const rk::ChatEntry& e : entries) db->chats->remove(e.chatId);
    }

private Q_SLOTS:
    void initTestCase() {
        QVERIFY(dir.isValid());
        QVERIFY(mock.start(dir.path()));
        rk::RikuganConfig& cfg = rk::RikuganConfig::instance();
        savedModel = cfg.model;
        savedAutoAnswer = cfg.roomsAutoAnswer;
        savedAllowFiles = cfg.autoAllowFiles;
        // the chats run on the scripted mock, which reads scripts anywhere in a prompt
        cfg.model = QString::fromLatin1(rktest::ScriptedMock::kModel);
        cfg.autoAllowFiles = false;
        rk::RoomStore::instance().setRoot(dir.filePath("rooms"));
        a = makeDb("rooms-a", dir.filePath("a.bndb"));
        b = makeDb("rooms-b", dir.filePath("b.bndb"));
        // the bridge is on where the host holds several databases; the hub reopens closed chats for it
        rk::databases::setTabOpener([](const QString&, const std::shared_ptr<rk::CancelToken>&, QString*) { return nullptr; });
        rk::ui::ChatHub::instance();
    }

    // Each test starts with no chats: a room created for "every chat" holds only the ones it makes.
    void cleanup() {
        closeChatsOf(a);
        closeChatsOf(b);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        watches.clear();
    }

    void cleanupTestCase() {
        rk::databases::setTabOpener(nullptr);
        rk::ui::ChatHub::instance().closeDatabase(a->dbId);
        rk::ui::ChatHub::instance().closeDatabase(b->dbId);
        rk::RikuganConfig& cfg = rk::RikuganConfig::instance();
        cfg.model = savedModel;
        cfg.roomsAutoAnswer = savedAutoAnswer;
        cfg.autoAllowFiles = savedAllowFiles;
        rk::RoomStore::instance().setRoot({});
        mock.stop();
    }

    void storeKeepsMembersAndSkipsDamage() {
        QCOMPARE(rk::RoomStore::slug("#Lab Notes!"), QString("lab-notes"));
        QCOMPARE(rk::RoomStore::slug("--a--b--"), QString("a-b"));
        QCOMPARE(rk::RoomStore::slug("!!!"), QString());
        QCOMPARE(rk::RoomStore::slug(QString(39, 'x') + " y"), QString(39, 'x'));  // no dash left at the cut

        rk::RoomStore& store = rk::RoomStore::instance();
        QString error;
        rk::RoomMessage m;
        m.room = "#Store Test";
        m.from = "amber-fox";
        m.body = "hello";
        QVERIFY(!store.post(m, &error) && error.contains("no room"));  // a post never creates a room
        QVERIFY(!QFileInfo::exists(dir.filePath("rooms/store-test")));
        QVERIFY(!store.create("!!!", "you", {}, &error) && !error.isEmpty());

        const rk::RoomMember fox{"amber-fox", "db-1", "a.bndb", "chat-1", "Decrypt config"};
        const rk::RoomMember heron{"calm-heron", "db-2", "b.bndb", "chat-2", "Loader"};
        const std::optional<rk::RoomInfo> made = store.create("#Store Test", "you", {fox, fox}, &error);
        QVERIFY2(made, qPrintable(error));
        QCOMPARE(made->members.size(), 1);  // one chat once
        QVERIFY(!store.create("store-test", "you", {}, &error) && error.contains("exists"));
        // room.json: the chats with their handle, database and title, and who made it
        bool ok = false;
        const QJsonObject json = QJsonDocument::fromJson([&] {
            QFile f(dir.filePath("rooms/store-test/room.json"));
            ok = f.open(QIODevice::ReadOnly);
            return f.readAll();
        }()).object();
        QVERIFY(ok);
        QCOMPARE(json.value("created_by").toString(), QString("you"));
        QJsonObject fox0 = json.value("members").toArray().first().toObject();
        QVERIFY(fox0.take("delivered").toDouble() > 0);  // it starts at the room's creation
        QCOMPARE(fox0, (QJsonObject{{"name", "amber-fox"}, {"db", "db-1"}, {"address", "a.bndb"}, {"chat", "chat-1"}, {"title", "Decrypt config"}}));
        const std::optional<rk::RoomInfo> invited = store.invite("store-test", {fox, heron}, &error);
        QVERIFY2(invited, qPrintable(error));
        QCOMPARE(invited->members.size(), 2);
        QVERIFY(!store.invite("nowhere", {heron}, &error));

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
        m.body = "   ";
        QVERIFY(!store.post(m, &error));

        const QList<rk::RoomMessage> all = store.messages("store-test", 0);
        QCOMPARE(all.size(), 2);
        QCOMPARE(all.last().body, QString("after the damage"));
        QCOMPARE(store.messages("store-test", 1).size(), 1);
        QCOMPARE(store.message("store-test", first->id)->from, QString("amber-fox"));
        rk::RoomInfo info;
        for (const rk::RoomInfo& r : store.rooms())
            if (r.id == "store-test") info = r;
        QCOMPARE(info.messages, 2);  // the damaged line is no message
        QCOMPARE(info.members.size(), 2);  // posting adds nobody: the user is in every room
        QCOMPARE(info.createdBy, QString("you"));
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

    // A chat's handle is an adjective and an animal, given once, unique, and kept in chats.json.
    void handlesAreUniqueAndStable() {
        QStringList ids, handles;
        for (int i = 0; i < 6; ++i) {
            const std::shared_ptr<rk::DbContext>& db = i % 2 ? b : a;
            rk::ChatEntry e = db->chats->create();
            e.title = QStringLiteral("chat %1").arg(i);
            db->chats->update(e);
            ids << e.chatId;
            const std::optional<rk::RoomMember> m = rk::irc::memberOf(db->dbId, e.chatId);
            QVERIFY(m);
            QVERIFY2(QRegularExpression("^[a-z]+-[a-z]+(-\\d+)?$").match(m->name).hasMatch(), qPrintable(m->name));
            QCOMPARE(m->title, e.title);
            QCOMPARE(m->address, rk::irc::databaseAddress(*db));
            QCOMPARE(rk::irc::memberOf(db->dbId, e.chatId)->name, m->name);  // the same, asked again
            handles << m->name;
        }
        QCOMPARE(QSet<QString>(handles.begin(), handles.end()).size(), handles.size());
        // a chat's copy of its entry, saved again, keeps the handle; chats.json has it after a reload
        rk::ChatEntry stale = *a->chats->find(ids[0]);
        stale.handle.clear();
        a->chats->update(stale);
        const rk::ChatIndex reloaded(a->chats->dir());
        QCOMPARE(reloaded.find(ids[0])->handle, handles[0]);
        QCOMPARE(reloaded.find(ids[2])->handle, handles[2]);
        QVERIFY(!rk::irc::memberOf(a->dbId, "no-such-chat"));
        // a chat's session takes its handle when it opens
        rk::ChatSession reopened(a, *a->chats->find(ids[0]));
        QCOMPARE(reopened.context()->handle(), handles[0]);
    }

    // The user's post reaches every chat in the room, two chats of one database included.
    void userPostReachesTwoChatsOfOneDatabase() {
        const Chat one = readyChat(a), two = readyChat(a);
        makeRoom("pair", {member(a, one), member(a, two)});
        QString error;
        const std::optional<rk::irc::Reach> reach = rk::irc::userPost("pair", "say:both heard it", &error);
        QVERIFY2(reach, qPrintable(error));
        QCOMPARE(reach->reached.size(), 2);
        QVERIFY(reach->unreachable.isEmpty());
        QVERIFY2(rktest::waitFor([&] { return said(*one.w, "both heard it") && said(*two.w, "both heard it"); }, 60000),
                 qPrintable(one.w->messages.join('\n') + '\n' + two.w->messages.join('\n')));
        QVERIFY(one.w->rooms.size() == 1 && one.w->rooms[0].contains("\"direction\":\"in\"") && one.w->rooms[0].contains("\"peer\":\"you\""));
        QVERIFY(two.w->rooms.size() == 1);
        // with rooms_auto_answer off the post stays in the room
        rk::RikuganConfig::instance().roomsAutoAnswer = false;
        const std::optional<rk::irc::Reach> off = rk::irc::userPost("pair", "say:nobody", &error);
        rk::RikuganConfig::instance().roomsAutoAnswer = true;
        QVERIFY(off && off->off && off->reached.isEmpty());
        QVERIFY(rktest::waitFor([&] { return !one->busy() && !two->busy(); }, 30000));
    }

    // An agent's post reaches the other chats of its own database and of the others, never itself; it is signed with
    // its handle, and the woken chats show who posted.
    void agentPostReachesItsOwnDatabase() {
        const Chat poster = readyChat(a), mate = readyChat(a), other = readyChat(b);
        const rk::RoomMember me = member(a, poster);
        makeRoom("team", {me, member(a, mate), member(b, other)});
        runIn(*poster, *poster.w, calls({write("agent://#team", "say:the team heard")}));
        QVERIFY(poster.w->done);
        QVERIFY2(poster.w->rooms.size() == 1 && poster.w->rooms[0].contains("\"direction\":\"out\"") &&
                     poster.w->rooms[0].contains("\"reached\":2"),
                 qPrintable(poster.w->rooms.join('\n')));
        QVERIFY2(lastOf(poster.w->tools).contains("It reached 2 chat(s)") && lastOf(poster.w->tools).contains(me.name),
                 qPrintable(lastOf(poster.w->tools)));
        QVERIFY(rktest::waitFor([&] { return said(*mate.w, "the team heard") && said(*other.w, "the team heard"); }, 60000));
        QVERIFY(mate.w->rooms.size() == 1 && mate.w->rooms[0].contains("\"peer\":\"" + me.name + "\""));
        // the poster got no copy of its own post
        QVERIFY(!poster.w->rooms.join('\n').contains("\"direction\":\"in\""));
        QCOMPARE(rk::RoomStore::instance().messages("team", 0).first().from, me.name);
        // the woken runs held their chats busy and let them go
        QVERIFY(rktest::waitFor([&] { return !mate->busy() && !other->busy(); }, 30000));
        QCOMPARE(mate.w->busyOn, 2);
        QVERIFY(!mate.w->ends.isEmpty());
        for (const QString& e : std::as_const(mate.w->ends)) QCOMPARE(e, QStringLiteral("{\"type\":\"agent_end\"}"));
    }

    // A member chat whose session is closed reopens to take the post.
    void closedChatReopensForThePost() {
        const Chat sleeper = readyChat(b);
        sleeper->closeSession();
        QVERIFY(!sleeper->isOpen());
        makeRoom("wake-up", {member(b, sleeper)});
        QString error;
        const std::optional<rk::irc::Reach> reach = rk::irc::userPost("wake-up", "say:reopened and heard", &error);
        QVERIFY2(reach && reach->reached.size() == 1, qPrintable(error));
        QVERIFY(sleeper->isOpen());
        QVERIFY2(rktest::waitFor([&] { return said(*sleeper.w, "reopened and heard"); }, 60000), qPrintable(sleeper.w->messages.join('\n')));
        QVERIFY(rktest::waitFor([&] { return !sleeper->busy(); }, 30000));
    }

    // A member chat of a database that is no longer open waits for the post: it is named as waiting, in the result and
    // the card, and gets the post when its database and chat open again.
    void closedDatabaseWaits() {
        auto gone = makeDb("rooms-gone", dir.filePath("gone.bndb"));
        rk::ChatEntry e = gone->chats->create();
        e.title = "left behind";
        gone->chats->update(e);
        const rk::RoomMember lost = *rk::irc::memberOf(gone->dbId, e.chatId);
        const Chat poster = readyChat(a);
        makeRoom("half", {member(a, poster), lost});
        gone->stopBackgroundWork();
        gone.reset();
        // (references posted to the UI thread end there first)
        QVERIFY(rktest::waitFor([&] { return !rk::databases::find("rooms-gone"); }, 5000));
        QString error;
        const std::optional<rk::irc::Reach> reach = rk::irc::userPost("half", "hello", &error);
        QVERIFY(reach);
        QVERIFY2(reach->waiting == QStringList{lost.name + " (gone.bndb is not open)"}, qPrintable(reach->waiting.join(',')));
        QVERIFY(reach->unreachable.isEmpty());
        // the post woke the poster: its run starts, then ends
        QVERIFY(rktest::waitFor([&] { return poster.w->busyOn >= 2 && !poster->busy(); }, 30000));
        runIn(*poster, *poster.w, calls({write("agent://#half", "say:anyone")}));
        QVERIFY2(lastOf(poster.w->tools).contains(lost.name + " (gone.bndb is not open)"), qPrintable(lastOf(poster.w->tools)));
        QVERIFY2(lastOf(poster.w->rooms).contains("\"unreachable\":[\"" + lost.name), qPrintable(lastOf(poster.w->rooms)));
        const rk::RoomMember waiting = *rk::RoomStore::instance().room("half")->member(lost.db, lost.chat);
        QCOMPARE(rk::RoomStore::instance().unreadCount("half", waiting), 2);
    }

    // create_room invites the chats asked for (by chat id or handle), or every chat; it lists the members' handles.
    void createRoomInvitesTheChatsAskedFor() {
        auto entry = [](const std::shared_ptr<rk::DbContext>& db, const QString& title) {
            rk::ChatEntry e = db->chats->create();
            e.title = title;
            db->chats->update(e);
            return e;
        };
        const rk::ChatEntry mine = entry(a, "mine"), mate = entry(a, "mate"), other = entry(b, "other");
        rk::ChatContext chat;
        chat.chatId = mine.chatId;
        chat.dbId = a->dbId;
        chat.db = a;
        chat.host = a->host.get();
        chat.registry = &a->registry;
        chat.cache = &a->cache;
        auto runTool = [&](const QJsonObject& args) { return rk::ToolDispatcher::runDirect(*a->host, a->registry, &chat, "create_room", args); };
        QVERIFY(rk::chatToolVisible(chat, "create_room"));

        const QString subset = runTool({{"name", "Subset"}, {"invite", QJsonArray{other.chatId}}});
        std::optional<rk::RoomInfo> info = rk::RoomStore::instance().room("subset");
        QVERIFY2(info, qPrintable(subset));
        QCOMPARE(chatsOf(*info), (QStringList{a->dbId + '/' + mine.chatId, b->dbId + '/' + other.chatId}));
        const QString otherHandle = rk::irc::memberOf(b->dbId, other.chatId)->name;
        QVERIFY2(subset.contains("Created #subset") && subset.contains(otherHandle) && subset.contains(chat.handle()), qPrintable(subset));
        QCOMPARE(info->createdBy, chat.handle());
        // a handle invites too, into the room that exists
        const QString mateHandle = rk::irc::memberOf(a->dbId, mate.chatId)->name;
        const QString more = runTool({{"name", "subset"}, {"invite", QJsonArray{mateHandle.toUpper()}}});
        QVERIFY2(more.contains("exists"), qPrintable(more));
        QCOMPARE(rk::RoomStore::instance().room("subset")->members.size(), 3);
        // every chat, by default
        runTool({{"name", "everyone"}});
        QStringList every;
        for (const rk::RoomMember& c : rk::irc::openChats()) every << c.db + '/' + c.chat;
        every.sort();
        QCOMPARE(chatsOf(*rk::RoomStore::instance().room("everyone")), every);
        QVERIFY(every.contains(a->dbId + '/' + mate.chatId) && every.contains(b->dbId + '/' + other.chatId));
        QString unknown;
        try {
            runTool({{"name", "bad"}, {"invite", QJsonArray{"no-such-chat"}}});
        } catch (const rk::ToolError& e) {
            unknown = QString::fromUtf8(e.what());
        }
        QVERIFY2(unknown.contains("no open chat has the id or handle no-such-chat"), qPrintable(unknown));
        QVERIFY(!rk::RoomStore::instance().room("bad"));
    }

    // The first post to a room that does not exist creates it with every chat of the open databases; the closed ones
    // reopen to take the post.
    void firstPostInvitesEveryChat() {
        const Chat poster = readyChat(a), other = readyChat(b);
        rk::ChatEntry closed = a->chats->create();
        closed.title = "closed one";
        a->chats->update(closed);
        QVERIFY(!rk::RoomStore::instance().room("fresh"));
        runIn(*poster, *poster.w, calls({write("agent://#fresh", "hello everyone")}));
        const std::optional<rk::RoomInfo> info = rk::RoomStore::instance().room("fresh");
        QVERIFY(info);
        QStringList every;
        for (const rk::RoomMember& c : rk::irc::openChats()) every << c.db + '/' + c.chat;
        every.sort();
        QCOMPARE(chatsOf(*info), every);
        QVERIFY(every.contains(a->dbId + '/' + closed.chatId) && every.contains(b->dbId + '/' + other->chatId()));
        QCOMPARE(info->createdBy, member(a, poster).name);
        QVERIFY2(lastOf(poster.w->tools).contains("Created #fresh"), qPrintable(lastOf(poster.w->tools)));
        QVERIFY2(lastOf(poster.w->rooms).contains(QStringLiteral("\"reached\":%1").arg(every.size() - 1)), qPrintable(lastOf(poster.w->rooms)));
        // the closed chat opened in the hub to take it
        rk::ChatSession* reopened = rk::ui::ChatHub::instance().chats(a->dbId).value(closed.chatId).session;
        QVERIFY(reopened && reopened->isOpen());
        QVERIFY(rktest::waitFor([&] { return !reopened->busy() && !other->busy(); }, 30000));
    }

    // A message to a chat's handle reaches that chat, of this database too; a message to a database reaches one of its
    // chats, reopened when closed. The answer ends the asker's wait. A file write in the same chat still asks.
    void directMessagesReachOneChat() {
        const Chat asker = readyChat(a), mate = readyChat(a), far = readyChat(b);
        const QString me = member(a, asker).name, mateHandle = member(a, mate).name;
        const QString reply = calls({write("agent://" + me, "answer from the mate")});
        runIn(*asker, *asker.w, calls({write("agent://" + mateHandle, reply), QJsonArray{"wait", QJsonObject{}}}));
        bool reached = false;
        for (const QString& f : asker.w->tools + asker.w->messages) reached |= f.contains("answer from the mate") && !f.contains("calls:");
        QVERIFY2(reached, qPrintable((asker.w->tools + asker.w->messages).join('\n')));
        QVERIFY2(rktest::waitFor([&] { return !mate.w->tools.isEmpty() && mate.w->tools.first().contains("Sent to " + me); }, 30000),
                 qPrintable(mate.w->tools.join('\n')));
        QVERIFY(mate.w->rooms.value(0).contains("\"direction\":\"in\"") && mate.w->rooms.value(0).contains("\"peer\":\"" + me + "\""));
        QVERIFY(rktest::waitFor([&] { return !asker->busy() && !mate->busy(); }, 30000));

        // to a database whose chat is closed: it reopens and answers by the database's address
        far->closeSession();
        asker.w->tools.clear();
        asker.w->messages.clear();
        runIn(*asker, *asker.w, calls({write("notes.txt", "x"), write("agent://b.bndb", calls({write("agent://a.bndb", "b decrypts with RC4")})),
                                       QJsonArray{"wait", QJsonObject{}}}));
        QCOMPARE(asker.w->cards, QStringList{"write:write"});
        QVERIFY(far->isOpen());
        reached = false;
        for (const QString& f : asker.w->tools + asker.w->messages) reached |= f.contains("b decrypts with RC4") && !f.contains("calls:");
        QVERIFY2(reached, qPrintable((asker.w->tools + asker.w->messages).join('\n')));
        QVERIFY(rktest::waitFor([&] { return !far->busy(); }, 30000));
        // its own database and itself are refused
        const Run self = run(calls({write("agent://a.bndb", "hello")}));
        QVERIFY2(self.tools.value(0).contains("own database"), qPrintable(self.tools.join('\n')));
        runIn(*asker, *asker.w, calls({write("agent://" + me, "hello")}));
        QVERIFY2(lastOf(asker.w->tools).contains("is this chat"), qPrintable(lastOf(asker.w->tools)));
    }

    // list_rooms and read_room show the rooms (members by handle), the chats one can invite, and who wrote what.
    void roomToolsShowTheRooms() {
        const Chat poster = readyChat(a), other = readyChat(b);
        const rk::RoomMember me = member(a, poster), them = member(b, other);
        makeRoom("tools", {me, them});
        QString error;
        rk::RoomMessage m;
        m.room = "tools";
        m.from = me.name;
        m.body = "where is the key?";
        const std::optional<rk::RoomMessage> post = rk::RoomStore::instance().post(m, &error);
        QVERIFY(post);
        m.from = them.name;
        m.type = "answer";
        m.replyTo = post->id;
        m.body = "at 0x40a000";
        QVERIFY(rk::RoomStore::instance().post(m, &error));

        rk::ChatContext& chat = *poster->context();
        auto runTool = [&](const QString& tool, const QJsonObject& args) {
            return rk::ToolDispatcher::runDirect(*a->host, a->registry, &chat, tool, args);
        };
        const QString listed = runTool("list_rooms", {});
        QVERIFY2(listed.contains("#tools") && listed.contains(them.name + " (b.bndb") && listed.contains("This chat is " + me.name) &&
                     listed.contains(poster->chatId() + "  a.bndb") && listed.contains("[this chat]") && listed.contains("b.bndb"),
                 qPrintable(listed));
        const QString read = runTool("read_room", {{"room", "#tools"}});
        QVERIFY2(read.contains(them.name + " (answering " + me.name + "): at 0x40a000"), qPrintable(read));
        QVERIFY(runTool("read_room", {{"room", "#tools"}, {"limit", 1}}).contains("the last 1"));
        QVERIFY(runTool("read_room", {{"room", "nowhere"}}).contains("no messages"));
        QVERIFY(rk::chatToolVisible(chat, "read_room"));
        rk::ChatContext sub;
        sub.depth = 1;  // subagents keep to their own database
        QVERIFY(!rk::chatToolVisible(sub, "read_room") && !rk::chatToolVisible(sub, "create_room"));
    }

    // A run at the end of a chain of messages (kMaxWakeDepth from the user) wakes no idle chat (chats would answer each
    // other forever): its post waits in the room, and the idle chat gets it with the next post that may wake it. A run
    // one hop shorter still wakes it, and the run it wakes is then the end of the chain.
    void wokenRunsWakeNoIdleChat() {
        const Chat bystander = readyChat(a), listener = readyChat(b);
        // a chat of `a` whose session is closed, posting from runs deep in a chain of messages
        rk::ChatEntry entry = a->chats->create();
        entry.title = "woken sender";
        a->chats->update(entry);
        auto sender = std::make_shared<rk::ChatContext>();
        sender->chatId = entry.chatId;
        sender->dbId = a->dbId;
        sender->db = a;
        sender->host = a->host.get();
        sender->registry = &a->registry;
        sender->cache = &a->cache;
        makeRoom("quiet", {rk::irc::memberOf(*sender), member(b, listener)});
        auto send = [&](const QString& to, const QString& body) {
            rk::irc::outgoing(sender, {}, QJsonObject{{"id", "irc-t"}, {"to", to}, {"body", body}});
        };
        auto posts = [] { return rk::RoomStore::instance().messages("quiet", 0).size(); };
        sender->runDepth = rk::irc::kMaxWakeDepth;
        send("#quiet", "say:held back");
        QVERIFY(rktest::waitFor([&] { return posts() == 1; }, 10000));
        send("b.bndb", "say:must not run");
        QTest::qWait(1500);
        QCOMPARE(listener.w->busyOn, 1);  // only its own prompt
        QVERIFY(listener.w->rooms.isEmpty());
        const rk::RoomMember heard = member(b, listener);
        QCOMPARE(rk::RoomStore::instance().unreadCount("quiet", *rk::RoomStore::instance().room("quiet")->member(heard.db, heard.chat)), 1);
        sender->runDepth = rk::irc::kMaxWakeDepth - 1;
        // the post wakes the listener, the held one with it; its run is the chain's end, so its post must not wake the
        // (idle) sender
        send("#quiet", calls({write("agent://#quiet", "say:echo back")}));
        QVERIFY2(rktest::waitFor([&] { return posts() == 3; }, 60000), qPrintable(listener.w->tools.join('\n')));
        QVERIFY(rktest::waitFor([&] { return !listener.w->tools.isEmpty(); }, 30000));
        QVERIFY2(lastOf(listener.w->tools).contains("wakes no idle chat"), qPrintable(lastOf(listener.w->tools)));
        QVERIFY2(listener.w->rooms.join('\n').contains("held back"), qPrintable(listener.w->rooms.join('\n')));
        QVERIFY(!said(*listener.w, "must not run"));
        QVERIFY(rktest::waitFor([&] { return !listener->busy(); }, 30000));
        QTest::qWait(500);
        QCOMPARE(bystander.w->busyOn, 1);  // not in the room
    }

    // The user's workflow: a room of two chats of one database; both hear a post; one is removed and hears nothing
    // more, and cannot post its way back; invited again, it hears what is posted from then on (not what was said while
    // it was out).
    void inviteRemoveInviteAgain() {
        const Chat one = readyChat(a), two = readyChat(a);
        const rk::RoomMember m1 = member(a, one), m2 = member(a, two);
        makeRoom("crew", {m1, m2});
        QString error;
        QVERIFY(rk::irc::userPost("crew", "say:first round", &error));
        QVERIFY(rktest::waitFor([&] { return said(*one.w, "first round") && said(*two.w, "first round"); }, 60000));
        QVERIFY(rktest::waitFor([&] { return !one->busy() && !two->busy(); }, 30000));

        QVERIFY2(rk::irc::removeFromRoom("crew", m2.db, m2.chat, &error), qPrintable(error));
        QCOMPARE(chatsOf(*rk::RoomStore::instance().room("crew")), QStringList{m1.db + '/' + m1.chat});
        const std::optional<rk::irc::Reach> reach = rk::irc::userPost("crew", "say:while you were out", &error);
        QVERIFY(reach && reach->reached == QStringList{m1.name});
        QVERIFY(rktest::waitFor([&] { return said(*one.w, "while you were out"); }, 60000));
        QVERIFY(rktest::waitFor([&] { return !one->busy(); }, 30000));
        QVERIFY(!said(*two.w, "while you were out"));
        // a removed chat cannot post its way back in
        runIn(*two, *two.w, calls({write("agent://#crew", "let me in")}));
        QVERIFY2(lastOf(two.w->tools).contains("removed this chat from #crew"), qPrintable(lastOf(two.w->tools)));
        QVERIFY(!rk::RoomStore::instance().room("crew")->member(m2.db, m2.chat));

        QVERIFY(rk::RoomStore::instance().invite("crew", {m2}, &error));
        QVERIFY(rk::RoomStore::instance().room("crew")->removed.isEmpty());
        QVERIFY(rk::irc::userPost("crew", "say:welcome back", &error));
        QVERIFY(rktest::waitFor([&] { return said(*two.w, "welcome back"); }, 60000));
        QVERIFY(rktest::waitFor([&] { return !one->busy() && !two->busy(); }, 30000));
        QVERIFY2(!two.w->rooms.join('\n').contains("while you were out"), qPrintable(two.w->rooms.join('\n')));
    }

    // A post that could not reach a chat then (closed, and the posting run could not open it) arrives when the user
    // opens that chat; a chat that already had it does not get it again when it reopens.
    void closedChatGetsThePostWhenItOpens() {
        const Chat sleeper = readyChat(b);
        sleeper->closeSession();
        auto sender = std::make_shared<rk::ChatContext>();
        sender->chatId = QStringLiteral("woken-poster");
        sender->dbId = a->dbId;
        sender->db = a;
        sender->host = a->host.get();
        sender->registry = &a->registry;
        sender->cache = &a->cache;
        makeRoom("later", {rk::irc::memberOf(*sender), member(b, sleeper)});
        sender->runDepth = rk::irc::kMaxWakeDepth;  // deep in a chain of messages: it opens no chat
        rk::irc::outgoing(sender, {}, QJsonObject{{"id", "irc-l"}, {"to", "#later"}, {"body", "say:read it when you open"}});
        QVERIFY(rktest::waitFor([] { return rk::RoomStore::instance().messages("later", 0).size() == 1; }, 10000));
        QTest::qWait(1000);
        QVERIFY(!sleeper->isOpen());
        // the user opens it
        sleeper->ensureOpen();
        QVERIFY2(rktest::waitFor([&] { return said(*sleeper.w, "read it when you open"); }, 60000), qPrintable(sleeper.w->messages.join('\n')));
        QVERIFY(rktest::waitFor([&] { return !sleeper->busy(); }, 30000));
        const int runs = sleeper.w->busyOn;
        const rk::RoomMember m = member(b, sleeper);
        QCOMPARE(rk::RoomStore::instance().unreadCount("later", *rk::RoomStore::instance().room("later")->member(m.db, m.chat)), 0);
        sleeper->closeSession();
        sleeper->ensureOpen();
        QTest::qWait(1500);
        QCOMPARE(sleeper.w->busyOn, runs);
        QCOMPARE(sleeper.w->rooms.join('\n').count("read it when you open"), 1);
    }

    // A chat busy with its own work when a post comes reads it at its next step; an idle chat a woken run could not wake
    // gets it when the user next prompts it.
    void idleChatGetsTheMissedPostAtItsNextRun() {
        const Chat listener = readyChat(b);
        auto sender = std::make_shared<rk::ChatContext>();
        sender->chatId = QStringLiteral("woken-noter");
        sender->dbId = a->dbId;
        sender->db = a;
        sender->host = a->host.get();
        sender->registry = &a->registry;
        sender->cache = &a->cache;
        makeRoom("notes", {rk::irc::memberOf(*sender), member(b, listener)});
        sender->runDepth = rk::irc::kMaxWakeDepth;
        rk::irc::outgoing(sender, {}, QJsonObject{{"id", "irc-n"}, {"to", "#notes"}, {"body", "say:the key is 0x40a000"}});
        QVERIFY(rktest::waitFor([] { return rk::RoomStore::instance().messages("notes", 0).size() == 1; }, 10000));
        QTest::qWait(500);
        QCOMPARE(listener.w->busyOn, 1);
        runIn(*listener, *listener.w, "say:my own work");
        QVERIFY2(said(*listener.w, "the key is 0x40a000"), qPrintable(listener.w->messages.join('\n')));
        QCOMPARE(listener.w->rooms.join('\n').count("the key is 0x40a000"), 1);
        const rk::RoomMember m = member(b, listener);
        QCOMPARE(rk::RoomStore::instance().unreadCount("notes", *rk::RoomStore::instance().room("notes")->member(m.db, m.chat)), 0);
        QVERIFY(rktest::waitFor([&] { return !listener->busy(); }, 30000));
        QCOMPARE(listener.w->busyOn, 2);  // the post joined the user's run; it did not wake a separate one
    }

    // A post that mentions members wakes only them; the others get it at their next run.
    void mentionsWakeOnlyTheNamed() {
        const Chat one = readyChat(a), two = readyChat(b);
        const rk::RoomMember m1 = member(a, one), m2 = member(b, two);
        makeRoom("named", {m1, m2});
        QString error;
        const std::optional<rk::irc::Reach> reach = rk::irc::userPost("named", "@" + m1.name + " say:only you", &error);
        QVERIFY2(reach, qPrintable(error));
        QCOMPARE(reach->reached, QStringList{m1.name});
        QVERIFY2(reach->waiting.size() == 1 && reach->waiting[0].startsWith(m2.name + " (not mentioned"), qPrintable(reach->waiting.join(',')));
        QVERIFY(rktest::waitFor([&] { return said(*one.w, "only you"); }, 60000));
        QVERIFY(rktest::waitFor([&] { return !one->busy(); }, 30000));
        QCOMPARE(two.w->busyOn, 1);  // only its own prompt
        QCOMPARE(rk::RoomStore::mentions("@" + m1.name.toUpper() + ", @nobody and @" + m1.name, *rk::RoomStore::instance().room("named")),
                 QStringList{m1.name});
        // its next run brings it the post
        runIn(*two, *two.w, "say:back to work");
        QVERIFY2(rktest::waitFor([&] { return two.w->rooms.join('\n').contains("only you"); }, 30000), qPrintable(two.w->rooms.join('\n')));
        QVERIFY(rktest::waitFor([&] { return !two->busy(); }, 30000));
    }

    // Chats that talk directly inside a room's conversation do it in view: the room shows their messages (to whom), and
    // delivers them to nobody else.
    void directMessagesInARoomConversationShowThere() {
        const Chat asker = readyChat(a), helper = readyChat(b), bystander = readyChat(a);
        const rk::RoomMember ma = member(a, asker), mh = member(b, helper), mb = member(a, bystander);
        makeRoom("duo", {ma, mh, mb});
        QString error;
        // the user asks one chat to get help from another; it messages that chat directly
        QVERIFY(rk::irc::userPost("duo", "@" + ma.name + " " + calls({write("agent://" + mh.name, "say:helping now")}), &error));
        std::optional<rk::RoomMessage> direct;
        QVERIFY2(rktest::waitFor([&] {
            for (const rk::RoomMessage& m : rk::RoomStore::instance().messages("duo", 0))
                if (m.type == QLatin1String("direct")) direct = m;
            return direct.has_value();
        }, 60000),
                 qPrintable(asker.w->tools.join('\n')));
        QCOMPARE(direct->from, ma.name);
        QCOMPARE(direct->to, mh.name);
        QCOMPARE(direct->body, QString("say:helping now"));
        QVERIFY2(rktest::waitFor([&] { return !asker.w->tools.isEmpty() && lastOf(asker.w->tools).contains("shows in #duo too"); }, 30000),
                 qPrintable(asker.w->tools.join('\n')));
        // the helper got it directly, once
        QVERIFY(rktest::waitFor([&] { return said(*helper.w, "helping now"); }, 60000));
        QVERIFY(rktest::waitFor([&] { return !asker->busy() && !helper->busy(); }, 30000));
        int received = 0;
        for (const QString& row : std::as_const(helper.w->rooms)) {
            const QJsonObject card = QJsonDocument::fromJson(row.toUtf8()).object();
            if (card.value("direction") == QLatin1String("in") && card.value("peer") == ma.name &&
                card.value("room").toString().isEmpty() && card.value("body") == QLatin1String("say:helping now")) ++received;
        }
        QCOMPARE(received, 1);
        // nobody else is given a direct message from the room: the bystander waits for the user's post only
        const rk::RoomInfo info = *rk::RoomStore::instance().room("duo");
        QCOMPARE(rk::RoomStore::instance().unreadCount("duo", *info.member(mb.db, mb.chat)), 1);
        QCOMPARE(bystander.w->busyOn, 1);
        // read_room shows to whom
        const Run read = run(calls({{"read_room", QJsonObject{{"room", "#duo"}}}}));
        QVERIFY2(read.tools.value(0).contains(ma.name + " (directly to " + mh.name + "): say:helping now"), qPrintable(read.tools.join('\n')));
    }

    // Messages are ordered in time even when posted within one millisecond, so a member's mark names exactly what it
    // had; a member invited later starts at the room's newest message.
    void marksFollowTheLog() {
        makeRoom("marks", {rk::RoomMember{"amber-fox", "db-x", "x.bndb", "chat-1", "t"}});
        rk::RoomMessage m;
        m.room = "marks";
        m.from = "you";
        QString error;
        for (int i = 0; i < 20; ++i) {
            m.body = QString::number(i);
            QVERIFY(rk::RoomStore::instance().post(m, &error));
        }
        const QList<rk::RoomMessage> log = rk::RoomStore::instance().messages("marks", 0);
        for (qsizetype i = 1; i < log.size(); ++i) QVERIFY(log[i].ts > log[i - 1].ts);
        QCOMPARE(rk::RoomStore::instance().unread("marks", "db-x", "chat-1").size(), 20);
        rk::RoomStore::instance().markDelivered("marks", "db-x", "chat-1", log[9].ts);
        QCOMPARE(rk::RoomStore::instance().unread("marks", "db-x", "chat-1").first().body, QString("10"));
        rk::RoomStore::instance().markDelivered("marks", "db-x", "chat-1", log[2].ts);  // never back
        QCOMPARE(rk::RoomStore::instance().unread("marks", "db-x", "chat-1").size(), 10);
        QVERIFY(rk::RoomStore::instance().invite("marks", {rk::RoomMember{"teal-owl", "db-x", "x.bndb", "chat-2", "t"}}, &error));
        QVERIFY(rk::RoomStore::instance().unread("marks", "db-x", "chat-2").isEmpty());
        // what a member posted is never its unread
        m.from = "teal-owl";
        m.fromChat = "chat-2";
        m.body = "mine";
        QVERIFY(rk::RoomStore::instance().post(m, &error));
        QVERIFY(rk::RoomStore::instance().unread("marks", "db-x", "chat-2").isEmpty());
        QCOMPARE(rk::RoomStore::instance().unread("marks", "db-x", "chat-1").last().body, QString("mine"));
    }

    // A chat that answers a room post by messaging its sender (a chat, or the user) answers in the room: the room gets
    // the answer under the post, and the asking chat gets it too.
    void replyToARoomPostLandsInTheRoom() {
        const Chat asker = readyChat(a), helper = readyChat(b);
        const QString me = member(a, asker).name, them = member(b, helper).name;
        makeRoom("replies", {member(a, asker), member(b, helper)});
        runIn(*asker, *asker.w, calls({write("agent://#replies", calls({write("agent://" + me, "the key is at 0x40a000")})),
                                       QJsonArray{"wait", QJsonObject{}}}));
        const QList<rk::RoomMessage> first = rk::RoomStore::instance().messages("replies", 0);
        QVERIFY(!first.isEmpty());
        const auto got = answer("replies", first.first().id, them);
        QVERIFY2(got, qPrintable(helper.w->tools.join('\n')));
        QCOMPARE(got->body, QString("the key is at 0x40a000"));
        QCOMPARE(got->type, QString("answer"));
        QVERIFY2(rktest::waitFor([&] { return !helper.w->tools.isEmpty() && helper.w->tools.last().contains("Answered " + me + "'s post in #replies"); }, 30000),
                 qPrintable(helper.w->tools.join('\n')));
        bool reached = false;
        for (const QString& f : asker.w->tools + asker.w->messages) reached |= f.contains("the key is at 0x40a000") && !f.contains("calls:");
        QVERIFY2(reached, qPrintable((asker.w->tools + asker.w->messages).join('\n')));
        QVERIFY(rktest::waitFor([&] { return !helper->busy() && !asker->busy(); }, 30000));

        // the user's post: "user" is no chat, so its answer can only be the room's
        makeRoom("asks", {member(a, asker), member(b, helper)});
        QString error;
        QVERIFY(rk::irc::userPost("asks", calls({write("agent://user", "answered for you")}), &error));
        const QString post = rk::RoomStore::instance().messages("asks", 0).first().id;
        QVERIFY(answer("asks", post, me));
        QVERIFY(answer("asks", post, them));
        QVERIFY(rktest::waitFor([&] { return !helper->busy() && !asker->busy(); }, 30000));
        // with no room post from the user to answer, writing to "user" says where the user reads
        const Run lone = run(calls({write("agent://user", "hello")}));
        QVERIFY2(lone.tools.value(0).contains("the user is not a chat"), qPrintable(lone.tools.join('\n')));
    }

    // The room shows who is writing an answer (by handle): a woken chat until it posts or its run ends, a reopened one
    // too. The page says so, and stops saying it.
    void roomShowsWhoIsTyping() {
        rk::ui::RoomsPage page;
        page.resize(900, 600);
        page.show();
        page.setShown(true);
        auto typing = [](const QString& room) { return rk::irc::typing(room); };
        const Chat one = readyChat(a), two = readyChat(b);
        QStringList both{member(a, one).name, member(b, two).name};
        both.sort(Qt::CaseInsensitive);
        for (const QString& room : {"typing", "typing-post", "typing-quiet", "typing-closed"})
            makeRoom(room, {member(a, one), member(b, two)});
        QString error;
        // both chats are woken and work (slow_tool) before posting their answers
        QVERIFY(rk::irc::userPost("typing", calls({QJsonArray{"slow_tool", QJsonObject{}}, write("agent://#typing", "found it")}), &error));
        QVERIFY2(rktest::waitFor([&] { return typing("typing") == both; }, 10000), qPrintable(typing("typing").join(',')));
        // once the page lists the room (its refresh comes through the event loop)
        QVERIFY(rktest::waitFor([&] {
            page.selectRoom("typing");
            return page.selectedRoom() == QLatin1String("typing");
        }, 5000));
        QVERIFY2(rktest::waitFor([&] { return page.typingLine().startsWith(both[0] + " and " + both[1] + " are typing"); }, 5000),
                 qPrintable(page.typingLine()));
        QVERIFY(rktest::waitFor([&] { return typing("typing").isEmpty(); }, 30000));
        QVERIFY(rktest::waitFor([&] { return page.typingLine().isEmpty(); }, 5000));
        // the first chat to post answered in the room (the mock may let the second drop its script when the first's post
        // arrives in its turn; its mark ends with its run then)
        bool found = false;
        for (const rk::RoomMessage& m : rk::RoomStore::instance().messages("typing", 0)) found |= m.body == QLatin1String("found it");
        QVERIFY(found);
        QVERIFY(rktest::waitFor([&] { return !one->busy() && !two->busy(); }, 30000));
        // posting ends the typing at once, while the run goes on
        QVERIFY(rk::irc::userPost("typing-post", calls({write("agent://#typing-post", "posted first"), QJsonArray{"slow_tool", QJsonObject{}}}),
                                  &error));
        QVERIFY(rktest::waitFor([&] {
            int answers = 0;
            for (const rk::RoomMessage& m : rk::RoomStore::instance().messages("typing-post", 0)) answers += m.body == QLatin1String("posted first");
            return answers >= 1;
        }, 30000));
        QVERIFY(rktest::waitFor([&] { return typing("typing-post").size() < 2; }, 3000));
        QVERIFY(one->busy() || two->busy());  // still in slow_tool
        // a woken run that posts nothing stops typing when it ends
        QVERIFY(rk::irc::userPost("typing-quiet", "say:nothing to add", &error));
        QVERIFY(rktest::waitFor([&] { return one.w->busyOn >= 3 && two.w->busyOn >= 3 && !one->busy() && !two->busy(); }, 30000));
        QVERIFY2(typing("typing-quiet").isEmpty(), qPrintable(typing("typing-quiet").join(',')));
        // closed chats reopen and type while they work
        one->closeSession();
        two->closeSession();
        QVERIFY(rk::irc::userPost("typing-closed", calls({QJsonArray{"slow_tool", QJsonObject{}}}), &error));
        // each reopens and types while it works; they reopen one after the other, so their runs need not overlap
        QStringList seen;
        QVERIFY2(rktest::waitFor([&] {
            for (const QString& h : typing("typing-closed"))
                if (!seen.contains(h)) seen << h;
            seen.sort(Qt::CaseInsensitive);
            return seen == both;
        }, 30000),
                 qPrintable(seen.join(',')));
        QVERIFY(rktest::waitFor([&] { return typing("typing-closed").isEmpty(); }, 60000));
    }

    // "Typing" is what a room post set a chat working on: a chat busy with the user's own prompt when a post arrives
    // reads it at its next step but is not shown typing in the room, and a mark never outlives a run (the user's next
    // prompt starts clean).
    void typingNeverOutlivesTheAnswer() {
        const Chat busy = readyChat(a), idle = readyChat(b);
        makeRoom("busy-room", {member(a, busy), member(b, idle)});
        busy.w->done = false;
        busy->sendPrompt(calls({QJsonArray{"slow_tool", QJsonObject{}}}));
        QVERIFY(rktest::waitFor([&] { return busy->busy(); }, 5000));
        QString error;
        QVERIFY(rk::irc::userPost("busy-room", "@" + member(a, busy).name + " say:noted", &error));
        QTest::qWait(1500);
        QVERIFY2(rk::irc::typing("busy-room").isEmpty(), qPrintable(rk::irc::typing("busy-room").join(',')));
        QVERIFY(rktest::waitFor([&] { return busy.w->done && !busy->busy(); }, 60000));
        QVERIFY2(busy.w->rooms.join('\n').contains("say:noted"), qPrintable(busy.w->rooms.join('\n')));  // it read it
        QVERIFY(rk::irc::typing("busy-room").isEmpty());
        // a woken chat types, and its next prompt by the user ends it whatever its run did
        QVERIFY(rk::irc::userPost("busy-room", "@" + member(b, idle).name + " " + calls({QJsonArray{"slow_tool", QJsonObject{}}}), &error));
        QVERIFY2(rktest::waitFor([&] { return rk::irc::typing("busy-room") == QStringList{member(b, idle).name}; }, 10000),
                 qPrintable(rk::irc::typing("busy-room").join(',')));
        QVERIFY(rktest::waitFor([&] { return !idle->busy(); }, 60000));
        QVERIFY(rk::irc::typing("busy-room").isEmpty());
    }

    // The page shows what other binaries wrote as text, and counts what arrived while it was hidden.
    void pageEscapesAndCountsUnread() {
        rk::ui::RoomsPage page;
        QSignalSpy unread(&page, &rk::ui::RoomsPage::unreadChanged);
        page.setShown(false);
        makeRoom("page-test", {});
        rk::RoomMessage m;
        m.room = "page-test";
        m.from = "amber-fox";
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
