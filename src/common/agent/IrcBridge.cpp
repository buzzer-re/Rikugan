#include "common/agent/IrcBridge.h"

#include <map>
#include <tuple>
#include <utility>
#include <vector>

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
constexpr qsizetype kCardBody = 600;

using Chats = std::vector<std::shared_ptr<ChatContext>>;
using Dbs = std::vector<std::shared_ptr<DbContext>>;

// References taken on a worker thread end on the UI thread: a chat context holds its database, and a database is
// released only there.
template <typename T>
void releaseOnUi(T&& keep) {
    QMetaObject::invokeMethod(uiAnchor(), [k = std::forward<T>(keep)] {}, Qt::QueuedConnection);
}

QString baseName(const DbContext& db) {
    static const QRegularExpression bad(QStringLiteral("[^A-Za-z0-9._-]+"));
    const QString path = db.host->inputPath().isEmpty() ? db.host->databasePath() : db.host->inputPath();
    QString s = QFileInfo(path).fileName();
    s.replace(bad, QStringLiteral("_"));
    while (s.startsWith(QLatin1Char('.'))) s.remove(0, 1);  // '#' is already gone: room names own it
    return s.isEmpty() ? QStringLiteral("database") : s.left(80);
}

QString addressIn(const DbContext& db, const Dbs& all) {
    const QString base = baseName(db);
    int before = 0;
    for (const auto& d : all) {
        if (d.get() == &db) break;
        if (baseName(*d).compare(base, Qt::CaseInsensitive) == 0) ++before;
    }
    return before ? QStringLiteral("%1-%2").arg(base).arg(before + 1) : base;
}

// Messages from other databases are data from other binaries: markers stripped before they reach a model.
QString clean(const QString& s) { return sanitize::stripInjectionMarkers(s).trimmed(); }

QString recentOf(const QString& room, const QString& skipId) {
    QStringList lines;
    for (const RoomMessage& m : RoomStore::instance().messages(room, kRecentInPrompt + 1)) {
        if (m.id == skipId) continue;
        lines << QStringLiteral("- %1: %2").arg(m.from, clean(m.body).left(600));
    }
    return lines.isEmpty() ? QStringLiteral("(none)") : lines.join(QLatin1Char('\n'));
}

// ---- the chats that take messages ----

struct Registry {
    std::mutex mu;
    std::vector<std::weak_ptr<ChatContext>> chats;
    // (asking database id, asked database id) -> the chat that asked last: the asked database's reply goes to it
    std::map<std::pair<QString, QString>, std::weak_ptr<ChatContext>> askers;
    // A room post a chat received, by (that chat, the sender's name as the chat saw it, lowercase): the chat's
    // first message back to that sender answers the post, so it goes into the room too.
    struct Pending {
        QString room, postId;
        std::weak_ptr<ChatContext> asker;  // the chat that posted (none for the user's posts)
    };
    std::map<std::pair<const ChatContext*, QString>, Pending> replies;
    // The rooms a chat is typing in (its run was woken by their posts), cleared when the run ends: (room, address).
    std::map<const ChatContext*, std::vector<std::pair<QString, QString>>> typingBy;
};

Registry& registry() {
    static Registry* r = new Registry;  // never destroyed: workers may route during static destruction
    return *r;
}

Chats liveChats() {
    Registry& r = registry();
    Chats out;
    std::lock_guard<std::mutex> g(r.mu);
    std::erase_if(r.chats, [](const std::weak_ptr<ChatContext>& w) { return w.expired(); });
    for (const std::weak_ptr<ChatContext>& w : r.chats)
        if (std::shared_ptr<ChatContext> c = w.lock()) out.push_back(std::move(c));
    return out;
}

bool same(const std::weak_ptr<ChatContext>& w, const std::shared_ptr<ChatContext>& c) {
    return !w.owner_before(c) && !c.owner_before(w);
}

// The chat of `db` that hears a message from `fromDbId`: the one that asked that database last (the message is its
// reply), else a running one, else the most recently used. Null when `db` has no live chat.
std::shared_ptr<ChatContext> listenerOf(const std::shared_ptr<DbContext>& db, const Chats& chats, const QString& fromDbId) {
    std::weak_ptr<ChatContext> asker;
    if (!fromDbId.isEmpty()) {
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        const auto it = r.askers.find({db->dbId, fromDbId});
        if (it != r.askers.end()) asker = it->second;
    }
    std::shared_ptr<ChatContext> best;
    for (const std::shared_ptr<ChatContext>& c : chats) {
        if (c->db != db || c->session.expired()) continue;
        if (same(asker, c)) return c;
        const bool running = c->running, bestRunning = best && best->running;
        if (!best || (running && !bestRunning) || (running == bestRunning && c->lastActiveMs > best->lastActiveMs)) best = c;
    }
    return best;
}

// A message into a chat's session, as omc delivers a peer's: a busy chat reads it at its next step, an idle one is
// woken, and that run wakes nobody else.
bool deliver(ChatContext& to, const QString& from, const QString& body, bool broadcast, bool progress = false) {
    const std::shared_ptr<OmcSession> s = to.session.lock();
    if (!s) return false;
    if (!to.running) to.roomWoken = true;
    s->sendControl(QJsonObject{{"type", "irc_deliver"}, {"from", from}, {"body", body}, {"broadcast", broadcast}, {"progress", progress}});
    return true;
}

// A message's card in a chat's transcript: "out" in the chat that sent it, "in" where it arrived. `room` empty: a
// message to or from one database (`peer`).
void card(const ChatContext& c, const char* direction, const QString& room, const QString& peer, const QString& body, int reached = -1) {
    if (!c.ui) return;
    QJsonObject e{{"type", "rikugan_room"},
                  {"direction", QString::fromLatin1(direction)},
                  {"room", room},
                  {"peer", peer},
                  {"body", clean(body).left(kCardBody)}};
    if (reached >= 0) e.insert(QStringLiteral("reached"), reached);
    c.ui->postUiEvent(e);
}

// A room post reaches one chat of each other open database, or its responder when it has none. A post from a run
// that a message woke reaches only busy chats. Returns how many databases it reached.
int spread(const RoomMessage& posted, const std::shared_ptr<DbContext>& fromDb, const std::weak_ptr<ChatContext>& asker,
           bool mayWake, const Chats& chats, const Dbs& dbs) {
    if (!RikuganConfig::instance().roomsAutoAnswer) return 0;
    // the user is "you" in the room; to an agent, the user
    const QString from = posted.from == QLatin1String("you") ? QStringLiteral("user") : posted.from;
    const QString text = QStringLiteral("[#%1] %2").arg(posted.room, clean(posted.body));
    int reached = 0;
    for (const std::shared_ptr<DbContext>& db : dbs) {
        if (db == fromDb) continue;
        if (const std::shared_ptr<ChatContext> c = listenerOf(db, chats, {})) {
            const bool idle = !c->running;
            if (idle && !mayWake) continue;  // it reads the room when it next runs
            if (!deliver(*c, from, text, true)) continue;
            card(*c, "in", posted.room, posted.from, posted.body);
            ++reached;
            const QString address = addressIn(*db, dbs);
            {
                Registry& r = registry();
                std::lock_guard<std::mutex> g(r.mu);
                r.replies[{c.get(), from.toLower()}] = Registry::Pending{posted.room, posted.id, asker};
                // woken for this post: its run is the answer being written
                if (idle) r.typingBy[c.get()].emplace_back(posted.room, address);
            }
            if (idle) RoomStore::instance().setTyping(posted.room, address, true);
        } else if (mayWake && db->responder &&
                   db->responder->enqueue(RoomResponder::Question{posted.from, posted.room, posted.id, posted.body, asker, {}})) {
            ++reached;
        }
    }
    return reached;
}

struct Routed {
    bool ok = false;
    QString text;
};

Routed toRoom(const std::shared_ptr<ChatContext>& chat, const QString& me, const QString& room, const QString& body, bool progress,
              const Chats& chats, const Dbs& dbs) {
    {
        // posting in the room answers the posts this chat got from it: its later messages are its own again
        const QString id = RoomStore::slug(room);
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        std::erase_if(r.replies, [&](const auto& e) { return e.first.first == chat.get() && e.second.room == id; });
    }
    RoomMessage m;
    m.room = room;
    m.from = me;
    m.fromChat = chat->chatId;
    m.body = body;
    QString error;
    const std::optional<RoomMessage> posted = RoomStore::instance().post(m, &error);
    if (!posted) return {false, QStringLiteral("Failed: %1.").arg(error)};
    const bool mayWake = !chat->roomWoken;
    const int reached = progress ? 0 : spread(*posted, chat->db, chat, mayWake, chats, dbs);
    card(*chat, "out", posted->room, {}, posted->body, reached);
    if (reached)
        return {true, QStringLiteral("Posted to #%1. It reached %2 other database(s); their agents answer in the room, and an "
                                     "answer meant for you comes as a message from that database. read_room shows the room.")
                          .arg(posted->room)
                          .arg(reached)};
    if (dbs.size() < 2)
        return {true, QStringLiteral("Posted to #%1. No other database is open here; the post stays in the room.").arg(posted->room)};
    if (!mayWake)
        return {true, QStringLiteral("Posted to #%1. This run began with a message, so it wakes no idle chat: the other "
                                     "databases read the post when they next run.")
                          .arg(posted->room)};
    return {true, QStringLiteral("Posted to #%1. It reached no other database (room messages are turned off in Settings); "
                                 "the post stays in the room.")
                      .arg(posted->room)};
}

// A chat's first message back to the sender of a room post it received answers that post: it goes into the room
// (answering the post) and to the chat that posted it. nullopt when `to` sent this chat no room post.
std::optional<Routed> answerInRoom(const std::shared_ptr<ChatContext>& chat, const QString& me, const QString& to,
                                   const QString& body) {
    std::optional<Registry::Pending> pending;
    {
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        const auto it = r.replies.find({chat.get(), to.toLower()});
        if (it == r.replies.end()) return std::nullopt;
        pending = it->second;
        r.replies.erase(it);
    }
    RoomMessage m;
    m.room = pending->room;
    m.type = QStringLiteral("answer");
    m.from = me;
    m.fromChat = chat->chatId;
    m.replyTo = pending->postId;
    m.body = body;
    QString error;
    const std::optional<RoomMessage> posted = RoomStore::instance().post(m, &error);
    if (!posted) return Routed{false, QStringLiteral("Failed: %1.").arg(error)};
    card(*chat, "out", posted->room, {}, posted->body);
    std::shared_ptr<ChatContext> asker = pending->asker.lock();
    bool delivered = false;
    // the loop guard holds here too: a woken run does not wake an idle asker, which reads the room when it next runs
    if (asker && (asker->running || !chat->roomWoken)) {
        delivered = deliver(*asker, me, QStringLiteral("[#%1] %2").arg(posted->room, clean(posted->body)), false);
        if (delivered) card(*asker, "in", posted->room, me, posted->body);
    }
    releaseOnUi(std::move(asker));
    return Routed{true, delivered ? QStringLiteral("Answered %1's post in #%2; %1 got the answer too.").arg(to, posted->room)
                                  : QStringLiteral("Answered %1's post in #%2, where %1 reads it.").arg(to, posted->room)};
}

Routed toDatabase(const std::shared_ptr<ChatContext>& chat, const QString& me, const QString& to, const QString& body,
                  bool progress, const Chats& chats, const Dbs& dbs) {
    if (!progress)
        if (std::optional<Routed> r = answerInRoom(chat, me, to, body)) return *r;
    std::shared_ptr<DbContext> target;
    for (const std::shared_ptr<DbContext>& d : dbs)
        if (addressIn(*d, dbs).compare(to, Qt::CaseInsensitive) == 0) target = d;
    if (!target) {
        QStringList names;
        for (const std::shared_ptr<DbContext>& d : dbs)
            if (d != chat->db) names << addressIn(*d, dbs);
        if (to.compare(QLatin1String("user"), Qt::CaseInsensitive) == 0 || to.compare(QLatin1String("you"), Qt::CaseInsensitive) == 0)
            return {false, QStringLiteral("Failed: the user is not a database. The user reads the rooms: answer in the "
                                          "room with write agent://#<room>.")};
        return {false, QStringLiteral("Failed: no open database or room is named \"%1\". Rooms start with #. %2")
                           .arg(to, names.isEmpty() ? QStringLiteral("No other database is open.")
                                                    : QStringLiteral("Open databases: %1.").arg(names.join(QStringLiteral(", "))))};
    }
    if (target == chat->db) return {false, QStringLiteral("Failed: %1 is this chat's own database.").arg(to)};
    const QString address = addressIn(*target, dbs);
    {
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        r.askers[{chat->db->dbId, target->dbId}] = chat;
    }
    if (const std::shared_ptr<ChatContext> c = listenerOf(target, chats, chat->db->dbId)) {
        if (!c->running && chat->roomWoken)
            return {false, QStringLiteral("Not delivered: %1's chat is idle, and this run began with a message, so it cannot "
                                          "start another. Post it in a room, where %1 reads it when it next runs.")
                               .arg(address)};
        if (!deliver(*c, me, clean(body), false, progress)) return {false, QStringLiteral("Failed: %1's chat just closed.").arg(address)};
        if (!progress) {
            card(*chat, "out", {}, address, body);
            card(*c, "in", {}, me, body);
        }
        return {true, progress ? QStringLiteral("Noted for %1.").arg(address)
                               : QStringLiteral("Sent to %1's agent. Its answer comes as a message from %1; wait collects it.").arg(address)};
    }
    if (progress) return {true, QStringLiteral("Noted for %1.").arg(address)};
    if (!target->responder || !target->responder->enqueue(RoomResponder::Question{me, {}, {}, body, chat, to}))
        return {false, QStringLiteral("Failed: %1 is answering too many questions now; ask again later.").arg(address)};
    card(*chat, "out", {}, address, body);
    return {true, QStringLiteral("Sent to %1. It has no open chat, so a read-only agent answers from its binary as a message "
                                 "from %1; wait collects it.")
                      .arg(address)};
}

}  // namespace

namespace irc {

bool enabled() { return databases::canOpenTab(); }

QString databaseAddress(const DbContext& db) {
    Dbs all = databases::all();
    const QString a = addressIn(db, all);
    releaseOnUi(std::move(all));
    return a;
}

std::shared_ptr<DbContext> databaseAt(const QString& address) {
    const QString want = address.trimmed();
    if (want.isEmpty() || want.startsWith(QLatin1Char('#'))) return nullptr;
    Dbs all = databases::all();
    std::shared_ptr<DbContext> found;
    for (const std::shared_ptr<DbContext>& db : all)
        if (addressIn(*db, all).compare(want, Qt::CaseInsensitive) == 0) found = db;
    releaseOnUi(std::move(all));
    return found;
}

void attach(const std::shared_ptr<ChatContext>& chat) {
    Registry& r = registry();
    std::lock_guard<std::mutex> g(r.mu);
    for (const std::weak_ptr<ChatContext>& w : r.chats)
        if (same(w, chat)) return;
    r.chats.push_back(chat);
}

void detach(const ChatContext* chat) {
    std::vector<std::pair<QString, QString>> typing;
    {
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        // by address: the context may be gone already; an expired entry goes with it
        std::erase_if(r.chats, [chat](const std::weak_ptr<ChatContext>& w) {
            const std::shared_ptr<ChatContext> c = w.lock();
            return !c || c.get() == chat;
        });
        std::erase_if(r.replies, [chat](const auto& e) { return e.first.first == chat; });
        if (const auto it = r.typingBy.find(chat); it != r.typingBy.end()) {
            typing = std::move(it->second);
            r.typingBy.erase(it);
        }
    }
    for (const auto& [room, who] : typing) RoomStore::instance().setTyping(room, who, false);
}

void runEnded(const ChatContext* chat) {
    std::vector<std::pair<QString, QString>> typing;
    {
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        if (const auto it = r.typingBy.find(chat); it != r.typingBy.end()) {
            typing = std::move(it->second);
            r.typingBy.erase(it);
        }
    }
    for (const auto& [room, who] : typing) RoomStore::instance().setTyping(room, who, false);
}

void outgoing(const std::shared_ptr<ChatContext>& chat, const std::weak_ptr<OmcSession>& session, const QJsonObject& frame) {
    // routing writes the room's log and may wait on its lock: never on omc's event thread
    spawnThread([chat, session, frame]() mutable {
        const QString id = frame.value(QStringLiteral("id")).toString();
        Routed r{false, QStringLiteral("Failed: no chat.")};
        Chats chats;
        Dbs dbs;
        if (chat && chat->db) {
            chats = liveChats();
            dbs = databases::all();
            const QString me = addressIn(*chat->db, dbs);
            const QString to = frame.value(QStringLiteral("to")).toString().trimmed();
            const QString body = frame.value(QStringLiteral("body")).toString();
            const bool progress = frame.value(QStringLiteral("progress")).toBool();
            r = to.startsWith(QLatin1Char('#')) ? toRoom(chat, me, to, body, progress, chats, dbs)
                                                : toDatabase(chat, me, to, body, progress, chats, dbs);
        }
        if (const std::shared_ptr<OmcSession> s = session.lock())
            s->sendControl(QJsonObject{{"type", "irc_outgoing_result"}, {"id", id}, {"ok", r.ok}, {"text", r.text}});
        // the chats and databases go away on the UI thread, never on this one: this thread keeps no reference
        releaseOnUi(std::make_tuple(std::move(chat), std::move(chats), std::move(dbs)));
    });
}

bool userPost(const QString& room, const QString& body, QString* error) {
    RoomMessage m;
    m.room = room;
    m.from = QStringLiteral("you");
    m.body = body;
    const std::optional<RoomMessage> posted = RoomStore::instance().post(m, error);
    if (!posted) return false;
    spread(*posted, nullptr, {}, true, liveChats(), databases::all());  // UI thread: the references end here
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
// database go on the UI thread; the asking chat is handed back to it.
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
    // the room sees this database writing while its agent looks, until its answer is posted (which clears the mark)
    // or the question ends without one
    struct Typing {
        QString room, who;
        Typing(QString r, QString w) : room(std::move(r)), who(std::move(w)) {
            if (!room.isEmpty()) RoomStore::instance().setTyping(room, who, true);
        }
        ~Typing() {
            if (!room.isEmpty()) RoomStore::instance().setTyping(room, who, false);
        }
        Typing(const Typing&) = delete;
        Typing& operator=(const Typing&) = delete;
    };
    const Typing typing(q.room, me);
    const SubagentOutcome out = runSubagent(*ctx, spec, token);
    if (token->cancelled()) return;
    const QString answer = clean(out.text);
    const bool none = answer.isEmpty() || answer.startsWith(QLatin1String("NO_ANSWER"));
    std::shared_ptr<ChatContext> asker = q.asker.lock();
    if (q.room.isEmpty()) {
        // a direct question always gets an answer, so the asker's wait ends
        const QString text = !none ? answer
                             : !out.error.isEmpty() ? QStringLiteral("%1 could not answer: %2").arg(me, out.error)
                                                    : QStringLiteral("%1 found nothing in its database to answer that.").arg(me);
        if (asker && deliver(*asker, q.replyAs, text, false)) card(*asker, "in", {}, me, text);
    } else if (!none) {  // a room hears only from databases with something to say
        RoomMessage m;
        m.room = q.room;
        m.type = QStringLiteral("answer");
        m.from = me;
        m.replyTo = q.replyTo;
        m.body = answer;
        QString error;
        if (!RoomStore::instance().post(m, &error)) log(QStringLiteral("rooms: %1's answer in #%2 not saved: %3").arg(me, q.room, error));
        if (asker && deliver(*asker, me, QStringLiteral("[#%1] %2").arg(q.room, answer), false)) card(*asker, "in", q.room, me, answer);
    }
    releaseOnUi(std::move(asker));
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
        releaseOnUi(std::move(db));
    }
}

}  // namespace rk
