#include "common/agent/IrcBridge.h"

#include <QFileInfo>
#include <QMetaObject>
#include <QRegularExpression>

#include "common/agent/ChatContext.h"
#include "common/agent/Databases.h"
#include "common/agent/DbContext.h"
#include "common/agent/Rooms.h"
#include "common/agent/Subagents.h"
#include "common/agent/SystemPrompt.h"
#include "common/config/RikuganConfig.h"
#include "common/omc/OmcSession.h"
#include "common/security/Sanitize.h"
#include "common/tools/Tool.h"
#include "common/util/Log.h"
#include "common/util/ModuleLifetime.h"

namespace rk {

namespace {

constexpr int kAnswerTurns = 12;
constexpr int kRecentInPrompt = 10;

QString baseName(const DbContext& db) {
    static const QRegularExpression bad(QStringLiteral("[^A-Za-z0-9._-]+"));
    const QString path = db.host->inputPath().isEmpty() ? db.host->databasePath() : db.host->inputPath();
    QString s = QFileInfo(path).fileName();
    s.replace(bad, QStringLiteral("_"));
    while (s.startsWith(QLatin1Char('.'))) s.remove(0, 1);  // '#' is already gone: room names own it
    return s.isEmpty() ? QStringLiteral("database") : s.left(80);
}

// The other database's answer, into the asking chat's session, as a peer message from `from`.
void deliverTo(const std::weak_ptr<OmcSession>& asker, const QString& from, const QString& body) {
    if (const std::shared_ptr<OmcSession> s = asker.lock())
        s->sendControl(QJsonObject{{"type", "irc_deliver"}, {"from", from}, {"body", body}});
}

// Messages from other databases are data from other binaries: markers stripped, closing tags of Rikugan's blocks
// neutralized, before they reach a model.
QString clean(const QString& s) { return sanitize::stripInjectionMarkers(s).trimmed(); }

QString recentOf(const QString& room, const QString& skipId) {
    QStringList lines;
    for (const RoomMessage& m : RoomStore::instance().messages(room, kRecentInPrompt + 1)) {
        if (m.id == skipId) continue;
        lines << QStringLiteral("- %1: %2").arg(m.from, clean(m.body).left(600));
    }
    return lines.isEmpty() ? QStringLiteral("(none)") : lines.join(QLatin1Char('\n'));
}

struct Routed {
    bool ok = false;
    QString text;
};

Routed route(ChatContext& chat, const std::weak_ptr<OmcSession>& session, const QString& to, const QString& body, bool progress) {
    if (!chat.db) return {false, QStringLiteral("Failed: this chat has no database.")};
    const QString me = irc::databaseAddress(*chat.db);
    if (to.startsWith(QLatin1Char('#'))) {
        RoomMessage m;
        m.room = to;
        m.from = me;
        m.fromChat = chat.chatId;
        m.body = body;
        QString error;
        const std::optional<RoomMessage> posted = RoomStore::instance().post(m, &error);
        if (!posted) return {false, QStringLiteral("Failed: %1.").arg(error)};
        int asked = 0;
        if (!progress && RikuganConfig::instance().roomsAutoAnswer) {
            for (const auto& db : databases::all()) {
                if (db == chat.db || !db->responder) continue;
                RoomResponder::Question q{me, posted->room, posted->id, posted->body, session, {}};
                if (db->responder->enqueue(std::move(q))) ++asked;
            }
        }
        if (!asked)
            return {true, QStringLiteral("Posted to #%1. No other database is open here to answer; the post stays in the "
                                         "room for later.")
                              .arg(posted->room)};
        return {true, QStringLiteral("Posted to #%1. %2 other database(s) open here read it; an answer comes to you as a "
                                     "message from that database (use wait to collect it).")
                          .arg(posted->room)
                          .arg(asked)};
    }
    const std::shared_ptr<DbContext> target = irc::databaseAt(to);
    if (!target) {
        QStringList names;
        for (const auto& db : databases::all())
            if (db != chat.db) names << irc::databaseAddress(*db);
        return {false, QStringLiteral("Failed: no open database or room is named \"%1\". Rooms start with #. %2")
                           .arg(to, names.isEmpty() ? QStringLiteral("No other database is open.")
                                                    : QStringLiteral("Open databases: %1.").arg(names.join(QStringLiteral(", "))))};
    }
    if (target == chat.db) return {false, QStringLiteral("Failed: %1 is this chat's own database.").arg(to)};
    if (progress) return {true, QStringLiteral("Noted for %1.").arg(to)};  // a progress note asks nothing
    if (!target->responder || !target->responder->enqueue(RoomResponder::Question{me, {}, {}, body, session, to}))
        return {false, QStringLiteral("Failed: %1 is answering too many questions now; ask again later.").arg(to)};
    return {true, QStringLiteral("Sent to %1. Its read-only agent answers as a message from %1; use wait to collect it.").arg(to)};
}

}  // namespace

namespace irc {

bool enabled() { return databases::canOpenTab(); }

QString databaseAddress(const DbContext& db) {
    const QString base = baseName(db);
    int before = 0;
    for (const auto& d : databases::all()) {
        if (d.get() == &db) break;
        if (baseName(*d).compare(base, Qt::CaseInsensitive) == 0) ++before;
    }
    return before ? QStringLiteral("%1-%2").arg(base).arg(before + 1) : base;
}

std::shared_ptr<DbContext> databaseAt(const QString& address) {
    const QString want = address.trimmed();
    if (want.isEmpty() || want.startsWith(QLatin1Char('#'))) return nullptr;
    for (const auto& db : databases::all())
        if (databaseAddress(*db).compare(want, Qt::CaseInsensitive) == 0) return db;
    return nullptr;
}

void outgoing(const std::shared_ptr<ChatContext>& chat, const std::weak_ptr<OmcSession>& session, const QJsonObject& frame) {
    // routing writes the room's log and may wait on its lock: never on omc's event thread
    spawnThread([chat, session, frame]() mutable {
        const QString id = frame.value(QStringLiteral("id")).toString();
        const Routed r = chat ? route(*chat, session, frame.value(QStringLiteral("to")).toString().trimmed(),
                                      frame.value(QStringLiteral("body")).toString(), frame.value(QStringLiteral("progress")).toBool())
                              : Routed{false, QStringLiteral("Failed: no chat.")};
        if (const std::shared_ptr<OmcSession> s = session.lock())
            s->sendControl(QJsonObject{{"type", "irc_outgoing_result"}, {"id", id}, {"ok", r.ok}, {"text", r.text}});
        // the chat (and its database) go away on the UI thread, never on this one: this thread keeps no reference
        QMetaObject::invokeMethod(uiAnchor(), [keep = std::move(chat)] {}, Qt::QueuedConnection);
    });
}

bool userPost(const QString& room, const QString& body, QString* error) {
    RoomMessage m;
    m.room = room;
    m.from = QStringLiteral("you");
    m.body = body;
    const std::optional<RoomMessage> posted = RoomStore::instance().post(m, error);
    if (!posted) return false;
    if (RikuganConfig::instance().roomsAutoAnswer)
        for (const auto& db : databases::all())
            if (db->responder) db->responder->enqueue(RoomResponder::Question{QStringLiteral("you"), posted->room, posted->id, posted->body, {}, {}});
    return true;
}

}  // namespace irc

// ---- responder ----

RoomResponder::RoomResponder(std::weak_ptr<DbContext> db) : st_(std::make_shared<State>()), db_(std::move(db)) {
    st_->token = std::make_shared<CancelToken>();
}

RoomResponder::~RoomResponder() { stop(); }

bool RoomResponder::enqueue(Question q) {
    {
        std::lock_guard<std::mutex> g(st_->mu);
        if (st_->stopped || st_->queue.size() >= kMaxQueued) return false;
        st_->queue.push_back(std::move(q));
        if (st_->running) return true;
        st_->running = true;
    }
    spawnThread([st = st_, weak = db_] { run(st, weak); });
    return true;
}

void RoomResponder::stop() {
    std::lock_guard<std::mutex> g(st_->mu);
    st_->stopped = true;
    st_->queue.clear();
    st_->token->cancel();
}

namespace {

// One question, answered by a read-only agent of `db`. The agent's context ends here, before the caller lets the
// database go on the UI thread.
void answerOne(const std::shared_ptr<DbContext>& db, const RoomResponder::Question& q, const std::shared_ptr<CancelToken>& token) {
    const QString me = irc::databaseAddress(*db);
    const QString task = renderPrompt(promptPiece("prompts/agents/room_answer.md"),
                                      {{"database", me},
                                       {"from", q.from == QLatin1String("you") ? QStringLiteral("the user") : q.from},
                                       {"where", q.room.isEmpty() ? QStringLiteral("directly to this database")
                                                                  : QStringLiteral("in the room #%1").arg(q.room)},
                                       {"message", clean(q.body)},
                                       {"recent", q.room.isEmpty() ? QStringLiteral("(a direct question)") : recentOf(q.room, q.replyTo)}});
    const std::shared_ptr<ChatContext> ctx = serviceContext(db, QStringLiteral("answering another database"));
    SubagentSpec spec;
    spec.name = QStringLiteral("answer %1").arg(q.from);
    spec.task = task;
    spec.silent = true;
    spec.maxTurns = kAnswerTurns;
    spec.hostToolsOnly = true;
    const SubagentOutcome out = runSubagent(*ctx, spec, token);
    if (token->cancelled()) return;
    const QString answer = clean(out.text);
    const bool none = answer.isEmpty() || answer.startsWith(QLatin1String("NO_ANSWER"));
    if (q.room.isEmpty()) {
        // a direct question always gets an answer, so the asker's wait ends
        const QString text = !none ? answer
                             : !out.error.isEmpty() ? QStringLiteral("%1 could not answer: %2").arg(me, out.error)
                                                    : QStringLiteral("%1 found nothing in its database to answer that.").arg(me);
        deliverTo(q.asker, q.replyAs, text);
        return;
    }
    if (none) return;  // a room hears only from databases with something to say
    RoomMessage m;
    m.room = q.room;
    m.type = QStringLiteral("answer");
    m.from = me;
    m.replyTo = q.replyTo;
    m.body = answer;
    QString error;
    if (!RoomStore::instance().post(m, &error)) log(QStringLiteral("rooms: %1's answer in #%2 not saved: %3").arg(me, q.room, error));
    deliverTo(q.asker, me, QStringLiteral("(in #%1) %2").arg(q.room, answer));
}

}  // namespace

void RoomResponder::run(std::shared_ptr<State> st, std::weak_ptr<DbContext> weak) {
    for (;;) {
        Question q;
        {
            std::lock_guard<std::mutex> g(st->mu);
            if (st->stopped || st->queue.empty()) {
                st->running = false;
                return;
            }
            q = std::move(st->queue.front());
            st->queue.pop_front();
        }
        std::shared_ptr<DbContext> db = weak.lock();
        if (!db) {
            std::lock_guard<std::mutex> g(st->mu);
            st->running = false;
            return;
        }
        answerOne(db, q, st->token);
        // the database goes away on the UI thread, never on this one
        QMetaObject::invokeMethod(uiAnchor(), [keep = std::move(db)] {}, Qt::QueuedConnection);
    }
}

}  // namespace rk
