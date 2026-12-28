// Rooms between Rikugan processes: a second process of this test binary (--peer-probe) opens its own database and chat,
// sharing the test home with this one, the way an IDA and a Binary Ninja share ~/.rikugan. Its chat is offered here for
// invitation with its handle, a room post reaches it and wakes it, its answer in the room reaches this process's chat,
// a direct message by handle reaches it, and once the process is killed it is no longer listed.
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

#include "FakeHost.h"
#include "ScriptedMock.h"
#include "TestEnv.h"
#include "common/agent/ChatIndex.h"
#include "common/agent/ChatSession.h"
#include "common/agent/DbContext.h"
#include "common/agent/IrcBridge.h"
#include "common/agent/Peers.h"
#include "common/agent/Rooms.h"
#include "common/config/RikuganConfig.h"
#include "common/omc/AgentHome.h"
#include "common/ui/ChatHub.h"
#include "common/util/Log.h"

namespace {

class PeerHost : public rktest::FakeHost {
public:
    explicit PeerHost(QString id, const QString& path) : id_(std::move(id)) { dbPath = path; }
    QString databaseInstanceId() override { return id_; }

private:
    QString id_;
};

QString endpoint(int port) { return QStringLiteral("http://127.0.0.1:%1/v1").arg(port); }

void append(const QString& file, const QJsonObject& o) {
    QFile out(file);
    if (out.open(QIODevice::Append)) out.write(QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n');
}

// What a chat shows, one JSON line each, appended to `file`: its messages and room cards whole, the other frames by
// type, and when it starts and stops working (what the test prints when the other app did not answer).
void record(rk::ChatSession* s, const QString& file) {
    QObject::connect(s, &rk::ChatSession::frame, s, [file](const QJsonObject& f) {
        const QString type = f.value(QStringLiteral("type")).toString();
        if (type == QLatin1String("message_end") || type == QLatin1String("rikugan_room")) append(file, f);
        else if (type != QLatin1String("message_update")) append(file, QJsonObject{{"type", type}});
    });
    QObject::connect(s, &rk::ChatSession::busyChanged, s, [file](bool busy) { append(file, QJsonObject{{"type", "busy"}, {"busy", busy}}); });
}

// A ScriptedMock script with one call. Appended: QJsonArray{QJsonArray{...}} nests with GCC and copies with Clang and MSVC.
QString oneCall(const QString& tool, const QJsonObject& args) {
    QJsonArray script;
    script.append(QJsonArray{tool, args});
    return "calls:" + QString::fromUtf8(QJsonDocument(script).toJson(QJsonDocument::Compact));
}

}  // namespace

// The other process: argv = exe --peer-probe <mock port> <scripted mock port> <events file>. Its chat says "probe
// ready" once, then takes part in rooms until <events file>.quit appears.
int peerProbe(int argc, char** argv) {
    QApplication app(argc, argv);
    const int mockPort = QByteArray(argv[2]).toInt(), modePort = QByteArray(argv[3]).toInt();
    const QString events = QString::fromLocal8Bit(argv[4]);
    // Rikugan's own log lines go into the events file too
    rk::setLogSink([events](const QString& m) { append(events, QJsonObject{{"type", "log"}, {"text", m}}); });
    rk::RikuganConfig& cfg = rk::RikuganConfig::instance();
    cfg.customEndpoints = {{"mock", endpoint(mockPort), "openai-completions", "MOCK_KEY", {"mock-1"}},
                           {"modemock", endpoint(modePort), "openai-completions", "MOCK_KEY", {"m1"}}};
    cfg.model = QString::fromLatin1(rktest::ScriptedMock::kModel);
    cfg.autoContext = false;
    cfg.roomsAutoAnswer = true;
    rk::AgentHome::prepare();
    rk::irc::startPeers(QStringLiteral("probe"));  // before the chat's session opens: it gets the bridge
    auto db = rk::DbContext::create(std::make_unique<PeerHost>(QStringLiteral("peer-probe-db"),
                                                               QFileInfo(events).absolutePath() + QStringLiteral("/probe.bndb")));
    rk::ui::ChatHub& hub = rk::ui::ChatHub::instance();
    rk::ChatSession* s = hub.add(db, db->chats->create()).session;
    record(s, events);
    s->sendPrompt(QStringLiteral("say:probe ready"));
    QTimer quit;
    QObject::connect(&quit, &QTimer::timeout, &app, [&] {
        if (QFile::exists(events + QStringLiteral(".quit"))) app.quit();
    });
    quit.start(100);
    QTimer::singleShot(240000, &app, &QCoreApplication::quit);
    const int rc = app.exec();
    rk::irc::stopPeers();
    hub.closeAll();
    return rc;
}

class PeersTest : public QObject {
    Q_OBJECT

    QTemporaryDir dir;
    rktest::ScriptedMock mock;
    QProcess child;
    QString events;
    std::shared_ptr<rk::DbContext> local;
    rk::ChatSession* mine = nullptr;
    QStringList mineSaid;  // this process's chat: its assistant messages
    QString savedModel;
    bool savedAutoAnswer = true;

    static std::optional<rk::peers::Peer> probe() {
        for (const rk::peers::Peer& p : rk::peers::others())
            if (p.host == QLatin1String("probe")) return p;
        return std::nullopt;
    }

    static std::optional<rk::RoomMember> probeMember() {
        const std::optional<rk::peers::Peer> p = probe();
        if (!p || p->chats.isEmpty()) return std::nullopt;
        return rk::irc::memberOf(p->chats.first().db, p->chats.first().chat);
    }

    // What the other process's chat said (its assistant messages), from its events file.
    QStringList probeSaid() const {
        QStringList out;
        QFile f(events);
        if (!f.open(QIODevice::ReadOnly)) return out;
        for (const QByteArray& line : f.readAll().split('\n')) {
            const QJsonObject o = QJsonDocument::fromJson(line).object();
            const QJsonObject m = o.value(QStringLiteral("message")).toObject();
            if (m.value(QStringLiteral("role")).toString() != QLatin1String("assistant")) continue;
            for (const QJsonValue& part : m.value(QStringLiteral("content")).toArray()) out << part.toObject().value(QStringLiteral("text")).toString();
        }
        return out;
    }

    static bool contains(const QStringList& said, const QString& text) {
        return std::any_of(said.begin(), said.end(), [&](const QString& s) { return s.contains(text); });
    }

    // When the other app did not answer: its last events (frames, run state, log lines) and the messages still waiting in
    // its inbox (a message left there was never noticed).
    QByteArray whyNot() const {
        QStringList out;
        QFile f(events);
        if (f.open(QIODevice::ReadOnly)) {
            const QList<QByteArray> lines = f.readAll().split('\n');
            out << QStringLiteral("other app's last events:");
            for (qsizetype i = std::max<qsizetype>(0, lines.size() - 40); i < lines.size(); ++i)
                if (!lines[i].isEmpty()) out << QString::fromUtf8(lines[i]).left(300);
        }
        if (const std::optional<rk::peers::Peer> p = probe()) {
            const QDir inbox(QDir(rktest::env().home).filePath(".rikugan/peers/" + p->id + ".inbox"));
            out << QStringLiteral("waiting in its inbox: ") + inbox.entryList(QDir::Files).join(QStringLiteral(", "));
            for (const rk::peers::Chat& c : p->chats) out << QStringLiteral("its chat %1: %2").arg(c.handle, c.state);
        } else {
            out << QStringLiteral("the other app is not listed");
        }
        return out.join(QLatin1Char('\n')).toUtf8();
    }

    void runMine(const QString& prompt) {
        bool done = false;
        const auto c = QObject::connect(mine, &rk::ChatSession::promptFinished, mine, [&] { done = true; });
        mine->sendPrompt(prompt);
        rktest::waitFor([&] { return done; }, 60000);
        QObject::disconnect(c);
    }

private Q_SLOTS:
    void initTestCase() {
        QVERIFY(dir.isValid());
        QVERIFY(mock.start(dir.path()));
        rk::RikuganConfig& cfg = rk::RikuganConfig::instance();
        savedModel = cfg.model;
        savedAutoAnswer = cfg.roomsAutoAnswer;
        cfg.model = QString::fromLatin1(rktest::ScriptedMock::kModel);
        cfg.roomsAutoAnswer = true;
        rk::RoomStore::instance().setRoot({});  // the rooms both processes see: ~/.rikugan/rooms of the test home
        rk::irc::startPeers(QStringLiteral("test"));
        QVERIFY(rk::peers::running());
        local = rk::DbContext::create(std::make_unique<PeerHost>(QStringLiteral("peer-local-db"), dir.filePath("local.bndb")));
        mine = rk::ui::ChatHub::instance().add(local, local->chats->create()).session;
        QObject::connect(mine, &rk::ChatSession::frame, mine, [this](const QJsonObject& f) {
            if (f.value(QStringLiteral("type")).toString() != QLatin1String("message_end")) return;
            const QJsonObject m = f.value(QStringLiteral("message")).toObject();
            if (m.value(QStringLiteral("role")).toString() != QLatin1String("assistant")) return;
            for (const QJsonValue& part : m.value(QStringLiteral("content")).toArray()) mineSaid << part.toObject().value(QStringLiteral("text")).toString();
        });
        runMine(QStringLiteral("say:local ready"));

        events = dir.filePath("probe-events.jsonl");
        child.setProcessChannelMode(QProcess::ForwardedChannels);
        child.start(QCoreApplication::applicationFilePath(),
                    {QStringLiteral("--peer-probe"), QString::number(rktest::env().port), QString::number(rktest::env().modePort), events});
        QVERIFY(child.waitForStarted(10000));
        // its chat is ready, and published with a handle
        QVERIFY2(rktest::waitFor([&] { return contains(probeSaid(), "probe ready"); }, 60000), "the other process's chat never answered");
        QVERIFY2(rktest::waitFor([&] {
            rk::peers::refreshNow();
            return probeMember().has_value();
        }, 20000),
                 "the other process never published its chat");
    }

    void cleanupTestCase() {
        QFile quit(events + QStringLiteral(".quit"));
        if (quit.open(QIODevice::WriteOnly)) quit.close();
        if (child.state() != QProcess::NotRunning && !child.waitForFinished(15000)) child.kill();
        child.waitForFinished(5000);
        rk::irc::stopPeers();
        if (local) rk::ui::ChatHub::instance().closeDatabase(local->dbId);
        local.reset();
        rk::RikuganConfig& cfg = rk::RikuganConfig::instance();
        cfg.model = savedModel;
        cfg.roomsAutoAnswer = savedAutoAnswer;
        mock.stop();
    }

    // The invite list offers the other app's chat with its handle, its database's address and the app's name.
    void otherAppsChatsAreOffered() {
        const std::optional<rk::RoomMember> m = probeMember();
        QVERIFY(m);
        QVERIFY(!m->name.isEmpty());
        QCOMPARE(m->address, QString("probe.bndb"));
        QCOMPARE(rk::irc::hostOf(m->db), QString("probe"));  // an unknown host is named as published
        bool offered = false;
        for (const rk::RoomMember& c : rk::irc::openChats()) offered |= c.sameChat(*m) && c.name == m->name;
        QVERIFY(offered);
        const rk::irc::MemberState state = rk::irc::stateOf(*m);
        QVERIFY(state == rk::irc::MemberState::Open || state == rk::irc::MemberState::Running);
        // and the other app's database is listed with its address
        bool listed = false;
        for (const rk::irc::OtherDatabase& d : rk::irc::otherDatabases()) listed |= d.address == QLatin1String("probe.bndb");
        QVERIFY(listed);
    }

    // A room post that mentions the other app's chat reaches it, wakes it, and it answers.
    void postReachesTheOtherApp() {
        const rk::RoomMember them = *probeMember();
        const rk::RoomMember me = *rk::irc::memberOf(local->dbId, mine->chatId());
        QString error;
        QVERIFY2(rk::RoomStore::instance().create("across", "you", {them, me}, &error), qPrintable(error));
        const std::optional<rk::irc::Reach> reach = rk::irc::userPost("across", "@" + them.name + " say:hello from the other app", &error);
        QVERIFY2(reach, qPrintable(error));
        QCOMPARE(reach->reached, QStringList{them.name});
        QVERIFY2(rktest::waitFor([&] { return contains(probeSaid(), "hello from the other app"); }, 60000), whyNot().constData());
        // its mark moves: it was given the post (the other app writes the mark after it hands the post to its chat)
        QVERIFY2(rktest::waitFor([&] {
            const rk::RoomInfo info = *rk::RoomStore::instance().room("across");
            return rk::RoomStore::instance().unreadCount("across", *info.member(them.db, them.chat)) == 0;
        }, 10000),
                 whyNot().constData());
    }

    // The other app's chat, asked in a room of its own, posts in a room it shares with this process's chat: the post
    // reaches this process's chat, which wakes and answers.
    void itsAnswerComesBack() {
        const rk::RoomMember them = *probeMember();
        const rk::RoomMember me = *rk::irc::memberOf(local->dbId, mine->chatId());
        QString error;
        QVERIFY2(rk::RoomStore::instance().create("ask", "you", {them}, &error), qPrintable(error));
        QVERIFY2(rk::RoomStore::instance().create("back", "you", {them, me}, &error), qPrintable(error));
        const QString script = oneCall("write", QJsonObject{{"path", "agent://#back"}, {"content", "say:pong from the probe"}});
        QVERIFY(rk::irc::userPost("ask", script, &error));
        bool inRoom = false;
        QVERIFY2(rktest::waitFor([&] {
            for (const rk::RoomMessage& m : rk::RoomStore::instance().messages("back", 0))
                inRoom |= m.from == them.name && m.body.contains("pong from the probe");
            return inRoom;
        }, 60000),
                 whyNot().constData());
        QVERIFY2(rktest::waitFor([&] { return contains(mineSaid, "pong from the probe"); }, 60000), qPrintable(mineSaid.join('\n')));
    }

    // A direct message by handle reaches the other app's chat.
    void directMessageByHandle() {
        const rk::RoomMember them = *probeMember();
        const QString script = oneCall("write", QJsonObject{{"path", "agent://" + them.name}, {"content", "say:direct from the local chat"}});
        runMine(script);
        QVERIFY2(rktest::waitFor([&] { return contains(probeSaid(), "direct from the local chat"); }, 60000), whyNot().constData());
    }

    // A process that ends without a word (killed) is no longer offered, and what it left is removed.
    void aKilledProcessIsDropped() {
        const std::optional<rk::peers::Peer> p = probe();
        QVERIFY(p);
        const QString dbId = p->databases.first().id;
        child.kill();
        QVERIFY(child.waitForFinished(10000));
        QVERIFY(rktest::waitFor([&] {
            bool listed = false;
            for (const rk::RoomMember& c : rk::irc::openChats()) listed |= c.db == dbId;
            return !listed;
        }, 10000));
        QVERIFY(!rk::peers::ownerOf(dbId));
        QVERIFY(!QFileInfo::exists(QDir(rktest::env().home).filePath(".rikugan/peers/" + p->id + ".json")));
        // a member of a room whose app is gone waits for it, like a closed database
        const rk::RoomInfo info = *rk::RoomStore::instance().room("across");
        for (const rk::RoomMember& m : info.members)
            if (m.db == dbId) QCOMPARE(rk::irc::stateOf(m), rk::irc::MemberState::DatabaseClosed);
    }
};

RK_TEST(PeersTest)
#include "test_peers.moc"
