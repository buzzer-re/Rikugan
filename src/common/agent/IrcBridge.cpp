#include "common/agent/IrcBridge.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <set>
#include <mutex>
#include <tuple>
#include <utility>
#include <vector>

#include <QFileInfo>
#include <QJsonArray>
#include <QMetaObject>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSet>

#include "common/agent/ChatContext.h"
#include "common/agent/ChatIndex.h"
#include "common/agent/Databases.h"
#include "common/agent/DbContext.h"
#include "common/config/RikuganConfig.h"
#include "common/host/Host.h"
#include "common/omc/OmcSession.h"
#include "common/security/Sanitize.h"
#include "common/tools/Tool.h"
#include "common/util/ModuleLifetime.h"

namespace rk {

struct irc::PreparedUnread {
    struct Delivery {
        RoomInfo room;
        QList<RoomMessage> unread;
        qsizetype first;
        int hop;
        QJsonObject frame;
    };
    QList<Delivery> deliveries;
    std::atomic<bool> sent{false};
    bool wakeAfter = false;  // under pumpMutex: a concurrent wake-capable pump found this snapshot reserved
};

namespace {

constexpr qsizetype kCardBody = 600;

using Chats = std::vector<std::shared_ptr<ChatContext>>;
using Dbs = std::vector<std::shared_ptr<DbContext>>;

// References taken on a worker thread end on the UI thread: a chat context holds its database, and a database is
// released only there.
template <typename T>
void releaseOnUi(T&& keep) {
    QMetaObject::invokeMethod(uiAnchor(), [k = std::forward<T>(keep)] {}, Qt::QueuedConnection);
}

// Runs `f` on the UI thread (the host's main thread; inline there) and returns its value: chats.json, the chats'
// sessions and the opener live there. nullopt when Rikugan is shutting down.
template <typename F>
auto onUi(const ChatContext& chat, F&& f) -> std::optional<std::invoke_result_t<F&>> {
    try {
        return onMain(*chat.db->host, MainAccess::Read, std::forward<F>(f));
    } catch (const ToolError&) {
        return std::nullopt;
    }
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

// Messages from other chats are data from other binaries: markers stripped before they reach a model.
QString clean(const QString& s) { return sanitize::stripInjectionMarkers(s).trimmed(); }

bool isUserName(const QString& s) {
    return s.compare(QLatin1String("user"), Qt::CaseInsensitive) == 0 || s.compare(QLatin1String("you"), Qt::CaseInsensitive) == 0;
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
    // The rooms a chat is writing an answer in: a room message woke it, and it has not posted there since. It shows as
    // typing there only while its run goes on (irc::typing); its run's end, its post or leaving the room ends it.
    std::map<const ChatContext*, std::set<QString>> answering;
    // The room a chat's conversation is in: the room whose messages it was last given, or the room of the direct
    // message from a chat in that conversation. Its direct messages to the room's other members go into the room too
    // (type "direct"), so the user follows the whole conversation there. Cleared when the user prompts the chat.
    std::map<const ChatContext*, QString> roomOf;
    irc::ChatOpener opener;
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

// A chat whose session is open, by database and chat id.
std::shared_ptr<ChatContext> liveChat(const QString& dbId, const QString& chatId) {
    for (const std::shared_ptr<ChatContext>& c : liveChats())
        if (c->dbId == dbId && c->chatId == chatId && !c->session.expired()) return c;
    return nullptr;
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

// A chat whose session is closed opens to take a message (the UI's opener). UI thread.
std::shared_ptr<ChatContext> openChat(const std::shared_ptr<DbContext>& db, const QString& chatId) {
    if (std::shared_ptr<ChatContext> c = liveChat(db->dbId, chatId)) return c;
    irc::ChatOpener opener;
    {
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        opener = r.opener;
    }
    return opener ? opener(db, chatId) : nullptr;
}

// The chat of `db` a message to the database goes to when none is open: its most recently used one, else its newest,
// else a new one. UI thread.
QString chatToOpen(const std::shared_ptr<DbContext>& db) {
    const ChatEntry* best = nullptr;
    for (const ChatEntry& e : db->chats->chats()) {
        const bool used = !e.sessionFile.isEmpty() || !e.title.isEmpty();
        const bool bestUsed = best && (!best->sessionFile.isEmpty() || !best->title.isEmpty());
        if (!best || (used && !bestUsed) ||
            (used == bestUsed && std::max(e.lastActiveAt, e.createdAt) > std::max(best->lastActiveAt, best->createdAt)))
            best = &e;
    }
    return best ? best->chatId : db->chats->create().chatId;
}

// ---- handles ----

const char* const kAdjectives[] = {"amber", "azure", "bold",   "brisk", "calm",   "clever", "coral",   "crimson", "dusky",  "eager",
                                   "gentle", "golden", "hazel", "ivory", "jade",  "keen",   "lively",  "lucky",   "misty",  "nimble",
                                   "olive", "quiet",  "rapid",  "rosy",  "rusty", "sage",   "scarlet", "silver",  "sleek",  "snowy",
                                   "stormy", "sunny", "swift",  "tawny", "teal",  "velvet", "violet",  "wild",    "witty",  "zesty"};
const char* const kAnimals[] = {"badger", "beaver", "bison",  "crane",   "falcon", "ferret", "finch", "fox",    "gecko",  "heron",
                                "ibis",   "jackal", "koala",  "lemur",   "lynx",   "marten", "mole",  "moose",  "newt",   "ocelot",
                                "orca",   "osprey", "otter",  "owl",     "panda",  "puffin", "quail", "raven",  "robin",  "seal",
                                "shrike", "sparrow", "stoat", "swan",    "tapir",  "tern",   "viper", "walrus", "wren",   "yak"};

// A handle no chat of the open databases, no attached chat and no room member has. UI thread.
QString freshHandle() {
    QSet<QString> taken = RoomStore::instance().memberNames();
    for (const std::shared_ptr<DbContext>& db : databases::all())
        for (const ChatEntry& e : db->chats->chats())
            if (!e.handle.isEmpty()) taken.insert(e.handle.toLower());
    for (const std::shared_ptr<ChatContext>& c : liveChats()) taken.insert(c->handle().toLower());
    QRandomGenerator* rnd = QRandomGenerator::global();
    const QString base = QStringLiteral("%1-%2").arg(QLatin1String(kAdjectives[rnd->bounded(int(std::size(kAdjectives)))]),
                                                    QLatin1String(kAnimals[rnd->bounded(int(std::size(kAnimals)))]));
    QString h = base;
    for (int n = 2; taken.contains(h); ++n) h = QStringLiteral("%1-%2").arg(base).arg(n);
    return h;
}

// ---- delivery ----

QJsonObject deliveryFrame(const QString& from, const QString& body, bool broadcast, bool progress = false) {
    return {{"type", "irc_deliver"}, {"from", from}, {"body", body}, {"broadcast", broadcast}, {"progress", progress}};
}

// A busy chat reads the message at its next step. An idle chat wakes, and that run is one deeper than the run that
// sent it (`hop`, ChatContext::runDepth). A session that is still opening takes it once omc has it.
bool deliver(ChatContext& to, const QJsonObject& frame, int hop) {
    const std::shared_ptr<OmcSession> s = to.session.lock();
    if (!s || s->closed()) return false;
    if (!to.running) to.waking = true;  // its run starts soon: the live-session limit leaves it open
    // the next run omc starts for it is at least one deeper, whatever the UI thread knows of its runs yet (omc may end
    // the current one before it reads this, and start another for it); a prompt starts at 0 again
    for (int d = to.nextDepth.load(); d < hop + 1 && !to.nextDepth.compare_exchange_weak(d, hop + 1);) {
    }
    if (s->isOpen()) s->sendControl(frame);
    else s->post([frame](OmcSession& o) { o.sendControl(frame); });
    return true;
}

bool deliver(ChatContext& to, const QString& from, const QString& body, bool broadcast, int hop, bool progress = false) {
    return deliver(to, deliveryFrame(from, body, broadcast, progress), hop);
}

// Whether what `chat`'s run sends may wake an idle chat (the loop guard).
bool canWake(const ChatContext& chat) { return chat.runDepth < irc::kMaxWakeDepth; }

// A message's card in a chat's transcript: "out" in the chat that sent it, "in" where it arrived. `room` empty: a
// message to or from one chat or database (`peer`).
void card(const ChatContext& c, const char* direction, const QString& room, const QString& peer, const QString& body,
          int reached = -1, const QStringList& unreachable = {}) {
    if (!c.ui) return;
    QJsonObject e{{"type", "rikugan_room"},
                  {"direction", QString::fromLatin1(direction)},
                  {"room", room},
                  {"peer", peer},
                  {"body", clean(body).left(kCardBody)}};
    if (reached >= 0) e.insert(QStringLiteral("reached"), reached);
    if (!unreachable.isEmpty()) e.insert(QStringLiteral("unreachable"), QJsonArray::fromStringList(unreachable));
    c.ui->postUiEvent(e);
}

// ---- room delivery: every member has the room's messages it has not had (RoomMember::delivered) ----

constexpr int kBacklog = 8;  // more unread than this: a note for the older ones, then these

// Marks `chat` as writing an answer in `room`, or no longer, and redraws the room when that changes.
void setAnswering(const ChatContext* chat, const QString& room, bool on) {
    bool changed = false;
    {
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        if (on) {
            changed = r.answering[chat].insert(room).second;
        } else if (const auto it = r.answering.find(chat); it != r.answering.end()) {
            changed = it->second.erase(room) > 0;
            if (it->second.empty()) r.answering.erase(it);
        }
    }
    if (changed) RoomStore::instance().changed(room);
}

// Ends every answer `chat` was writing (its run ended, its session closed) and redraws those rooms.
void dropAnswering(const ChatContext* chat) {
    std::set<QString> rooms;
    {
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        if (const auto it = r.answering.find(chat); it != r.answering.end()) {
            rooms = std::move(it->second);
            r.answering.erase(it);
        }
    }
    for (const QString& room : rooms) RoomStore::instance().changed(room);
}

std::mutex& pumpMutex() {
    static std::mutex* m = new std::mutex;  // never destroyed, as the registry
    return *m;
}

// The chat that posted `m`, while its session is open (an answer goes back to it).
std::weak_ptr<ChatContext> senderOf(const RoomInfo& room, const RoomMessage& m) {
    if (m.fromChat.isEmpty()) return {};
    for (const RoomMember& x : room.members)
        if (x.chat == m.fromChat) return liveChat(x.db, x.chat);
    return {};
}

QString senderName(const RoomMessage& m) { return m.from == QLatin1String("you") ? QStringLiteral("user") : m.from; }

// One frame per room: one wake at the depth of the deepest message. A batch comes from the room and names each sender.
QList<irc::PreparedUnread::Delivery> collectUnread(ChatContext& c) {
    QList<irc::PreparedUnread::Delivery> out;
    RoomStore& store = RoomStore::instance();
    for (RoomInfo& room : store.roomsWith(c.dbId, c.chatId)) {
        const RoomMember* me = room.member(c.dbId, c.chatId);
        QList<RoomMessage> unread = store.unread(room.id, c.dbId, c.chatId);
        if (!me || unread.isEmpty()) continue;
        if (c.handle().isEmpty()) c.setHandle(me->name);
        const qsizetype first = std::max<qsizetype>(0, unread.size() - kBacklog);
        int hop = 0;
        for (const RoomMessage& m : unread) hop = std::max(hop, m.hop);
        QString from, body;
        if (unread.size() == 1) {
            from = senderName(unread.first());
            body = QStringLiteral("[#%1] %2").arg(room.id, clean(unread.first().body));
        } else {
            from = QStringLiteral("#") + room.id;
            QStringList lines;
            if (first > 0)
                lines << QStringLiteral("[#%1] %2 earlier messages you have not seen are in the room; read_room shows them.")
                             .arg(room.id)
                             .arg(first);
            for (qsizetype i = first; i < unread.size(); ++i)
                lines << QStringLiteral("[#%1] %2: %3").arg(room.id, senderName(unread[i]), clean(unread[i].body));
            body = lines.join(QStringLiteral("\n\n"));
        }
        out.push_back({std::move(room), std::move(unread), first, hop, deliveryFrame(from, body, true)});
    }
    return out;
}

void recordDelivery(const ChatContext& c, const irc::PreparedUnread::Delivery& delivery) {
    for (qsizetype i = delivery.first; i < delivery.unread.size(); ++i) {
        const RoomMessage& m = delivery.unread[i];
        card(c, "in", delivery.room.id, m.from, m.body);
        const std::weak_ptr<ChatContext> poster = senderOf(delivery.room, m);  // takes the registry's lock itself
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        if (std::ranges::none_of(r.chats, [&](const auto& w) { return w.lock().get() == &c; })) continue;
        r.replies[{&c, senderName(m).toLower()}] = Registry::Pending{delivery.room.id, m.id, poster};
        r.roomOf[&c] = delivery.room.id;
    }
    RoomStore::instance().markDelivered(delivery.room.id, c.dbId, c.chatId, delivery.unread.last().ts);
}

using Reservations = std::map<const ChatContext*, std::shared_ptr<irc::PreparedUnread>>;
Reservations& reservations() {
    static auto* prepared = new Reservations;  // under pumpMutex
    return *prepared;
}

// Workers commit prepared deliveries before another pump can read their cursor, or an outgoing reply needs routing.
void commitPrepared(const ChatContext& c, irc::PreparedUnread& prepared) {
    if (!prepared.sent.load(std::memory_order_acquire)) return;
    for (const auto& delivery : std::as_const(prepared.deliveries)) recordDelivery(c, delivery);
    prepared.deliveries.clear();
}

// Gives `c` its unread messages and moves its marks past what it got. One pump at a time so a message goes only once.
void pump(const std::shared_ptr<ChatContext>& c, bool mayWake) {
    std::lock_guard<std::mutex> one(pumpMutex());
    if (!RikuganConfig::instance().roomsAutoAnswer) return;
    if (const std::shared_ptr<OmcSession> s = c->session.lock(); !s || s->closed()) return;  // when it opens
    if (const auto it = reservations().find(c.get()); it != reservations().end()) {
        auto& prepared = *it->second;
        if (!prepared.sent.load(std::memory_order_acquire)) {
            prepared.wakeAfter |= mayWake;
            return;
        }
        commitPrepared(*c, prepared);
        mayWake |= std::exchange(prepared.wakeAfter, false);
    }
    if (!c->running && !mayWake) return;
    for (const auto& delivery : collectUnread(*c)) {
        const bool idle = !c->running;
        if (idle && !mayWake) break;
        if (!deliver(*c, delivery.frame, delivery.hop)) break;  // closed meanwhile: they wait
        recordDelivery(*c, delivery);
        if (idle) setAnswering(c.get(), delivery.room.id, true);  // woken by the room: its run is the answer being written
    }
}

// A room post reaches every chat in the room but the sender's: an open one now, a closed one by opening it (its unread
// messages go to it as it opens). A post that names members (`@handle`, `mentioned`) wakes only them: the others read
// it at their next run. A post from a run kMaxWakeDepth messages from the user wakes no idle chat: those get it at
// their next run. A chat whose database is closed gets it when that database and the chat open again. UI thread.
irc::Reach spread(const QList<RoomMember>& members, const QStringList& mentioned, const std::shared_ptr<ChatContext>& sender,
                  bool mayWake) {
    irc::Reach out;
    if (!RikuganConfig::instance().roomsAutoAnswer) {
        out.off = true;
        return out;
    }
    for (const RoomMember& m : members) {
        const bool named = mentioned.isEmpty() || mentioned.contains(m.name.toLower());
        const bool wake = mayWake && named;
        const QString later = named ? m.name : QStringLiteral("%1 (not mentioned: at its next run)").arg(m.name);
        if (sender && m.db == sender->dbId && m.chat == sender->chatId) continue;
        const std::shared_ptr<DbContext> db = databases::find(m.db);
        if (!db || db->dbId != m.db) {
            out.waiting << QStringLiteral("%1 (%2 is not open)").arg(m.name, m.address);
            continue;
        }
        if (!db->chats->find(m.chat)) {
            out.unreachable << QStringLiteral("%1 (its chat was deleted)").arg(m.name);
            continue;
        }
        if (const std::shared_ptr<ChatContext> c = liveChat(m.db, m.chat)) {
            if (c->running || wake) {
                irc::deliverUnread(c, wake);
                out.reached << m.name;
            } else {
                out.waiting << later;
            }
            continue;
        }
        if (!wake) {
            out.waiting << later;
            continue;
        }
        if (openChat(db, m.chat)) out.reached << m.name;  // opening it delivers (irc::attach)
        else out.unreachable << QStringLiteral("%1 (its chat could not be opened)").arg(m.name);
    }
    return out;
}

QString notReached(const irc::Reach& r) {
    QString s;
    if (!r.waiting.isEmpty())
        s += QStringLiteral(" Waiting for (they get it when they next run or open): %1.").arg(r.waiting.join(QStringLiteral(", ")));
    if (!r.unreachable.isEmpty()) s += QStringLiteral(" Not reached: %1.").arg(r.unreachable.join(QStringLiteral(", ")));
    return s;
}

struct Routed {
    bool ok = false;
    QString text;
};

// This chat's handle, given now when it has none. Empty when Rikugan is shutting down.
QString handleOf(const std::shared_ptr<ChatContext>& chat) {
    const QString h = chat->handle();
    if (!h.isEmpty()) return h;
    return onUi(*chat, [&] { return irc::memberOf(*chat).name; }).value_or(QString());
}

Routed toRoom(const std::shared_ptr<ChatContext>& chat, const QString& room, const QString& body, bool progress) {
    const QString id = RoomStore::slug(room);
    if (id.isEmpty()) return {false, QStringLiteral("Failed: a room name needs letters or digits (e.g. #loader-family).")};
    {
        // posting in the room answers the posts this chat got from it: its later messages are its own again
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        std::erase_if(r.replies, [&](const auto& e) { return e.first.first == chat.get() && e.second.room == id; });
    }
    RoomStore& store = RoomStore::instance();
    // who this chat is in rooms, and, for a room that does not exist yet, every chat it invites
    struct Join {
        RoomMember me;
        QList<RoomMember> everyone;
        bool fresh = false;
        bool member = false;
        bool removed = false;
    };
    const std::optional<Join> join = onUi(*chat, [&] {
        Join j;
        j.me = irc::memberOf(*chat);
        const std::optional<RoomInfo> existing = store.room(id);
        j.fresh = !existing;
        j.member = existing && existing->member(j.me.db, j.me.chat);
        j.removed = existing && !j.member && existing->wasRemoved(j.me.db, j.me.chat);
        if (j.fresh)
            for (const RoomMember& c : irc::openChats())
                if (!c.sameChat(j.me))
                    if (std::optional<RoomMember> m = irc::memberOf(c.db, c.chat)) j.everyone << *m;
        return j;
    });
    if (!join) return {false, QStringLiteral("Failed: Rikugan is shutting down.")};
    if (join->removed)
        return {false, QStringLiteral("Failed: the user removed this chat from #%1, so it cannot post there. Only the user can "
                                      "invite it again.")
                           .arg(id)};
    QString error;
    std::optional<RoomInfo> info;
    if (join->fresh) info = store.create(id, join->me.name, QList<RoomMember>{join->me} + join->everyone, &error);
    const bool created = info.has_value();
    // a room that existed (or that another chat created meanwhile): this chat joins it
    if (!info && !join->member) info = store.invite(id, {join->me}, &error);
    else if (!info) info = store.room(id);
    if (!info) return {false, QStringLiteral("Failed: %1.").arg(error.isEmpty() ? QStringLiteral("#%1 cannot be read").arg(id) : error)};
    RoomMessage m;
    m.room = id;
    m.from = join->me.name;
    m.fromChat = chat->chatId;
    m.hop = chat->runDepth;
    m.body = body;
    setAnswering(chat.get(), id, false);  // its answer is here
    const std::optional<RoomMessage> posted = store.post(m, &error);
    if (!posted) return {false, QStringLiteral("Failed: %1.").arg(error)};
    const bool mayWake = canWake(*chat);
    irc::Reach reach;
    if (!progress)
        reach = onUi(*chat, [&] { return spread(info->members, RoomStore::mentions(posted->body, *info), chat, mayWake); })
                    .value_or(irc::Reach{});
    card(*chat, "out", posted->room, {}, posted->body, int(reach.reached.size()), reach.unreachable + reach.waiting);

    QString head = QStringLiteral("Posted to #%1 as %2.").arg(posted->room, join->me.name);
    if (created)
        head = QStringLiteral("Created #%1 with every chat of the open databases (%2 besides you) and the user, and posted in it as %3.")
                   .arg(posted->room)
                   .arg(info->members.size() - 1)
                   .arg(join->me.name);
    else if (!join->member)
        head = QStringLiteral("Joined #%1 and posted in it as %2.").arg(posted->room, join->me.name);
    const qsizetype others = std::count_if(info->members.begin(), info->members.end(),
                                           [&](const RoomMember& x) { return !x.sameChat(join->me); });
    if (progress) return {true, head};
    if (!reach.reached.isEmpty())
        return {true, QStringLiteral("%1 It reached %2 chat(s): %3. Their agents answer in the room, and an answer meant for you comes "
                                     "as a message from that chat. read_room shows the room.%4")
                          .arg(head)
                          .arg(reach.reached.size())
                          .arg(reach.reached.join(QStringLiteral(", ")), notReached(reach))};
    if (reach.off)
        return {true, QStringLiteral("%1 It reached no chat (room messages are turned off in Settings); the post stays in the room.").arg(head)};
    if (!reach.waiting.isEmpty() && !mayWake)
        return {true, QStringLiteral("%1 This run is the end of a chain of %3 messages from the user, so it wakes no idle chat: the "
                                     "post waits in the room, and each of the room's chats gets it when it next runs or opens.%2")
                          .arg(head, notReached(reach))
                          .arg(int(chat->runDepth))};
    if (!others)
        return {true, QStringLiteral("%1 No other chat is in the room yet; create_room invites chats (list_rooms lists them). The "
                                     "user reads the room.")
                          .arg(head)};
    return {true, QStringLiteral("%1 It reached no chat now.%2 The post stays in the room.").arg(head, notReached(reach))};
}

// A chat's first message back to the sender of a room post it received answers that post: it goes into the room
// (answering the post) and to the chat that posted it. nullopt when `to` sent this chat no room post.
std::optional<Routed> answerInRoom(const std::shared_ptr<ChatContext>& chat, const QString& to, const QString& body) {
    std::optional<Registry::Pending> pending;
    {
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        const auto it = r.replies.find({chat.get(), to.toLower()});
        if (it == r.replies.end()) return std::nullopt;
        pending = it->second;
        r.replies.erase(it);
    }
    const QString me = handleOf(chat);
    if (me.isEmpty()) return Routed{false, QStringLiteral("Failed: Rikugan is shutting down.")};
    RoomMessage m;
    m.room = pending->room;
    m.type = QStringLiteral("answer");
    m.from = me;
    m.fromChat = chat->chatId;
    m.hop = chat->runDepth;
    m.replyTo = pending->postId;
    m.body = body;
    QString error;
    setAnswering(chat.get(), pending->room, false);  // its answer is here
    const std::optional<RoomMessage> posted = RoomStore::instance().post(m, &error);
    if (!posted) return Routed{false, QStringLiteral("Failed: %1.").arg(error)};
    card(*chat, "out", posted->room, {}, posted->body);
    std::shared_ptr<ChatContext> asker = pending->asker.lock();
    bool delivered = false;
    // the loop guard holds here too: a run deep in a chain of messages does not wake an idle asker, which reads the room
    // when it next runs
    if (asker && (asker->running || canWake(*chat))) {
        delivered = deliver(*asker, me, QStringLiteral("[#%1] %2").arg(posted->room, clean(posted->body)), false, chat->runDepth);
        if (delivered) card(*asker, "in", posted->room, me, posted->body);
    }
    releaseOnUi(std::move(asker));
    return Routed{true, delivered ? QStringLiteral("Answered %1's post in #%2; %1 got the answer too.").arg(to, posted->room)
                                  : QStringLiteral("Answered %1's post in #%2, where %1 reads it.").arg(to, posted->room)};
}

// A direct message between two chats of the room their conversation is in (Registry::roomOf) goes into that room too, as
// a "direct" message the room shows and delivers to nobody else; the recipient's conversation is then in that room as
// well, so its answer shows there too. The room's id, or empty when the message stays between the two.
QString mirrorInRoom(const std::shared_ptr<ChatContext>& from, const std::shared_ptr<ChatContext>& to, const QString& body) {
    QString room;
    {
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        if (const auto it = r.roomOf.find(from.get()); it != r.roomOf.end()) room = it->second;
    }
    if (room.isEmpty()) return {};
    const std::optional<RoomInfo> info = RoomStore::instance().room(room);
    const RoomMember* a = info ? info->member(from->dbId, from->chatId) : nullptr;
    const RoomMember* b = info ? info->member(to->dbId, to->chatId) : nullptr;
    if (!a || !b) return {};
    RoomMessage m;
    m.room = room;
    m.type = QStringLiteral("direct");
    m.from = a->name;
    m.fromChat = from->chatId;
    m.to = b->name;
    m.body = body;
    QString error;
    setAnswering(from.get(), room, false);  // what it says shows in the room
    if (!RoomStore::instance().post(m, &error)) return {};
    {
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        r.roomOf[to.get()] = room;
    }
    setAnswering(to.get(), room, true);  // its answer shows there too: it types there while it works on it
    return room;
}

// A direct message: to a chat by its handle, or to one chat of a database by its address. The target chat opens when
// its session is closed.
Routed toPeer(const std::shared_ptr<ChatContext>& chat, const QString& to, const QString& body, bool progress,
              std::vector<std::shared_ptr<ChatContext>>& keep) {
    if (!progress)
        if (std::optional<Routed> r = answerInRoom(chat, to, body)) return *r;
    if (isUserName(to))
        return {false, QStringLiteral("Failed: the user is not a chat. The user reads the rooms: answer in the room with write "
                                      "agent://#<room>.")};
    struct Target {
        std::shared_ptr<ChatContext> chat;
        QString name;  // the target as the result names it
        QString me;    // the sender as the target sees it
        QString error;
        bool database = false;
        bool asleep = false;  // idle, and this run cannot wake it
    };
    const bool mayWake = canWake(*chat);
    const std::optional<Target> found = onUi(*chat, [&]() -> Target {
        Target t;
        const Dbs dbs = databases::all();
        std::shared_ptr<DbContext> db;
        QString chatId;
        for (const std::shared_ptr<DbContext>& d : dbs)
            if (addressIn(*d, dbs).compare(to, Qt::CaseInsensitive) == 0) {
                db = d;
                t.database = true;
                t.name = addressIn(*d, dbs);
            }
        if (!db)
            for (const std::shared_ptr<DbContext>& d : dbs)
                for (const ChatEntry& e : d->chats->chats())
                    if (!e.handle.isEmpty() && e.handle.compare(to, Qt::CaseInsensitive) == 0) {
                        db = d;
                        chatId = e.chatId;
                        t.name = e.handle;
                    }
        if (!db) {
            QStringList names;
            for (const std::shared_ptr<DbContext>& d : dbs)
                if (d != chat->db) names << addressIn(*d, dbs);
            t.error = QStringLiteral("Failed: no open database, chat or room is named \"%1\". Rooms start with #; list_rooms lists "
                                     "the chats' handles. %2")
                          .arg(to, names.isEmpty() ? QStringLiteral("No other database is open.")
                                                   : QStringLiteral("Other open databases: %1.").arg(names.join(QStringLiteral(", "))));
            return t;
        }
        if (t.database && db == chat->db) {
            t.error = QStringLiteral("Failed: %1 is this chat's own database. Write to one of its chats by its handle "
                                     "(list_rooms lists them).")
                          .arg(to);
            return t;
        }
        if (!t.database && db->dbId == chat->dbId && chatId == chat->chatId) {
            t.error = QStringLiteral("Failed: %1 is this chat.").arg(t.name);
            return t;
        }
        if (t.database) {
            {
                Registry& r = registry();
                std::lock_guard<std::mutex> g(r.mu);
                r.askers[{chat->db->dbId, db->dbId}] = chat;
            }
            // a database's address is signed with the sender's: the reply comes back the same way
            t.me = addressIn(*chat->db, dbs);
            t.chat = listenerOf(db, liveChats(), chat->db->dbId);
        } else {
            t.me = irc::memberOf(*chat).name;
            t.chat = liveChat(db->dbId, chatId);
        }
        if (t.chat && !t.chat->running && !mayWake) t.asleep = true;
        if (t.chat || progress) return t;
        if (!mayWake) {
            t.asleep = true;
            return t;
        }
        t.chat = openChat(db, t.database ? chatToOpen(db) : chatId);
        if (!t.chat) t.error = QStringLiteral("Failed: %1's chat could not be opened.").arg(t.name);
        return t;
    });
    if (!found) return {false, QStringLiteral("Failed: Rikugan is shutting down.")};
    if (found->chat) keep.push_back(found->chat);
    if (!found->error.isEmpty()) return {false, found->error};
    const QString& name = found->name;
    if (found->asleep)
        return {false, QStringLiteral("Not delivered: %1's chat is idle, and this run is the end of a chain of %2 messages from "
                                      "the user, so it cannot start another. Post it in a room, where %1 reads it when it next "
                                      "runs.")
                           .arg(name)
                           .arg(int(chat->runDepth))};
    if (!found->chat) return {true, QStringLiteral("Noted for %1.").arg(name)};  // progress for a closed chat
    if (!deliver(*found->chat, found->me, clean(body), false, chat->runDepth, progress))
        return {false, QStringLiteral("Failed: %1's chat just closed.").arg(name)};
    if (progress) return {true, QStringLiteral("Noted for %1.").arg(name)};
    card(*chat, "out", {}, name, body);
    card(*found->chat, "in", {}, found->me, body);
    const QString room = mirrorInRoom(chat, found->chat, body);
    const QString shown = room.isEmpty() ? QString() : QStringLiteral(" It shows in #%1 too, where the user follows your conversation.").arg(room);
    return {true, found->database ? QStringLiteral("Sent to %1's agent. Its answer comes as a message from %1; wait collects it.%2").arg(name, shown)
                                  : QStringLiteral("Sent to %1. Its answer comes as a message from %1; wait collects it.%2").arg(name, shown)};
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

void setChatOpener(ChatOpener opener) {
    Registry& r = registry();
    std::lock_guard<std::mutex> g(r.mu);
    r.opener = std::move(opener);
}

QList<RoomMember> openChats() {
    QList<RoomMember> out;
    const Dbs dbs = databases::all();
    for (const std::shared_ptr<DbContext>& db : dbs) {
        const QString address = addressIn(*db, dbs);
        QList<ChatEntry> chats = db->chats->chats();
        std::sort(chats.begin(), chats.end(), [](const ChatEntry& a, const ChatEntry& b) { return a.createdAt < b.createdAt; });
        for (const ChatEntry& e : std::as_const(chats)) {
            // a chat created and never used is no one to talk to, unless its session is open
            if (e.sessionFile.isEmpty() && e.title.isEmpty() && e.handle.isEmpty() && !liveChat(db->dbId, e.chatId)) continue;
            out << RoomMember{e.handle, db->dbId, address, e.chatId, e.title};
        }
    }
    return out;
}

std::optional<RoomMember> memberOf(const QString& dbId, const QString& chatId) {
    const std::shared_ptr<DbContext> db = databases::find(dbId);
    if (!db || db->dbId != dbId) return std::nullopt;
    const ChatEntry* e = db->chats->find(chatId);
    if (!e) return std::nullopt;
    QString handle = e->handle;
    if (handle.isEmpty()) {
        handle = freshHandle();
        db->chats->setHandle(chatId, handle);
        e = db->chats->find(chatId);
    }
    if (const std::shared_ptr<ChatContext> c = liveChat(dbId, chatId)) c->setHandle(handle);
    return RoomMember{handle, dbId, databaseAddress(*db), chatId, e->title};
}

RoomMember memberOf(ChatContext& chat) {
    if (chat.db)
        if (std::optional<RoomMember> m = memberOf(chat.dbId, chat.chatId)) {
            chat.setHandle(m->name);
            return *m;
        }
    QString handle = chat.handle();
    if (handle.isEmpty()) {
        handle = freshHandle();
        chat.setHandle(handle);
    }
    return RoomMember{handle, chat.dbId, chat.db ? databaseAddress(*chat.db) : QString(), chat.chatId, {}};
}

MemberState stateOf(const RoomMember& m) {
    const std::shared_ptr<DbContext> db = databases::find(m.db);
    if (!db || db->dbId != m.db) return MemberState::DatabaseClosed;
    if (!db->chats->find(m.chat)) return MemberState::Deleted;
    const std::shared_ptr<ChatContext> c = liveChat(m.db, m.chat);
    if (!c) return MemberState::Closed;
    return c->running ? MemberState::Running : MemberState::Open;
}

bool removeFromRoom(const QString& room, const QString& db, const QString& chat, QString* error) {
    if (!RoomStore::instance().remove(room, db, chat, error)) return false;
    const QString id = RoomStore::slug(room);
    std::vector<const ChatContext*> chats;
    {
        // what it was answering there is no longer its to answer
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        std::erase_if(r.replies, [&](const auto& e) {
            return e.second.room == id && e.first.first->dbId == db && e.first.first->chatId == chat;
        });
        for (const auto& [c, rooms] : r.answering)
            if (c->dbId == db && c->chatId == chat) chats.push_back(c);
        std::erase_if(r.roomOf, [&](const auto& e) { return e.second == id && e.first->dbId == db && e.first->chatId == chat; });
    }
    for (const ChatContext* c : chats) setAnswering(c, id, false);
    return true;
}

void deliverUnread(const std::shared_ptr<ChatContext>& chat, bool mayWake) {
    if (!chat || !chat->db || chat->depth != 0) return;
    spawnThread([chat, mayWake]() mutable {
        pump(chat, mayWake);
        releaseOnUi(std::move(chat));
    });
}

std::shared_ptr<PreparedUnread> prepareUnread(ChatContext& chat) {
    if (!chat.db || chat.depth != 0 || !enabled() || !RikuganConfig::instance().roomsAutoAnswer) return {};
    std::lock_guard<std::mutex> one(pumpMutex());
    auto deliveries = collectUnread(chat);
    if (deliveries.isEmpty()) return {};
    auto prepared = std::make_shared<PreparedUnread>();
    prepared->deliveries = std::move(deliveries);
    if (!reservations().emplace(&chat, prepared).second) return {};
    return prepared;
}

void sendPrepared(PreparedUnread& prepared, OmcSession& session) {
    // libomc dispatches this control inline. In agent_start the agent is already running, so a broadcast is a quiet
    // aside for this run's next boundary, not a wake or a synthetic user-authored steering prompt.
    if (session.closed()) return;
    for (const auto& delivery : std::as_const(prepared.deliveries)) session.sendControl(delivery.frame);
    prepared.sent.store(true, std::memory_order_release);
}

void finishPrepared(const std::shared_ptr<ChatContext>& chat, const std::shared_ptr<PreparedUnread>& prepared) {
    if (!prepared) return;
    bool wake = false;
    {
        std::lock_guard<std::mutex> one(pumpMutex());
        commitPrepared(*chat, *prepared);
        reservations().erase(chat.get());
        wake = prepared->wakeAfter;
    }
    if (wake) pump(chat, true);
}

void attach(const std::shared_ptr<ChatContext>& chat) {
    {
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        for (const std::weak_ptr<ChatContext>& w : r.chats)
            if (same(w, chat)) return;
        r.chats.push_back(chat);
    }
    // what its rooms said while it was closed (or before it joined a database open again) reaches it now
    deliverUnread(chat, true);
}

void detach(const ChatContext* chat) {
    {
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        // by address: the context may be gone already; an expired entry goes with it
        std::erase_if(r.chats, [chat](const std::weak_ptr<ChatContext>& w) {
            const std::shared_ptr<ChatContext> c = w.lock();
            return !c || c.get() == chat;
        });
        std::erase_if(r.replies, [chat](const auto& e) { return e.first.first == chat; });
        r.roomOf.erase(chat);  // by address: the context may go with its session
    }
    dropAnswering(chat);
}

void runStarted(const ChatContext* chat) {
    std::set<QString> rooms;
    {
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        if (const auto it = r.answering.find(chat); it != r.answering.end()) rooms = it->second;
    }
    for (const QString& room : rooms) RoomStore::instance().changed(room);  // it types there now
}

void runEnded(const ChatContext* chat) { dropAnswering(chat); }

QStringList typing(const QString& room) {
    const QString id = RoomStore::slug(room);
    QStringList out;
    for (const std::shared_ptr<ChatContext>& c : liveChats()) {
        bool answering = false;
        {
            Registry& r = registry();
            std::lock_guard<std::mutex> g(r.mu);
            const auto it = r.answering.find(c.get());
            answering = it != r.answering.end() && it->second.count(id);
        }
        if (answering && c->running && !c->handle().isEmpty()) out << c->handle();
    }
    out.sort(Qt::CaseInsensitive);
    return out;
}

void userPrompted(const ChatContext* chat) {
    {
        Registry& r = registry();
        std::lock_guard<std::mutex> g(r.mu);
        r.roomOf.erase(chat);
    }
    dropAnswering(chat);  // the user's run writes no room's answer (a mark the last run left behind goes too)
}

void outgoing(const std::shared_ptr<ChatContext>& chat, const std::weak_ptr<OmcSession>& session, const QJsonObject& frame) {
    // routing writes the room's log and may wait on its lock: never on omc's event thread
    spawnThread([chat, session, frame]() mutable {
        const QString id = frame.value(QStringLiteral("id")).toString();
        Routed r{false, QStringLiteral("Failed: no chat.")};
        std::vector<std::shared_ptr<ChatContext>> keep;
        if (chat && chat->db) {
            {
                std::lock_guard<std::mutex> one(pumpMutex());
                if (const auto it = reservations().find(chat.get()); it != reservations().end()) commitPrepared(*chat, *it->second);
            }
            const QString to = frame.value(QStringLiteral("to")).toString().trimmed();
            const QString body = frame.value(QStringLiteral("body")).toString();
            const bool progress = frame.value(QStringLiteral("progress")).toBool();
            r = to.startsWith(QLatin1Char('#')) ? toRoom(chat, to, body, progress) : toPeer(chat, to, body, progress, keep);
        }
        if (const std::shared_ptr<OmcSession> s = session.lock())
            s->sendControl(QJsonObject{{"type", "irc_outgoing_result"}, {"id", id}, {"ok", r.ok}, {"text", r.text}});
        // the chats go away on the UI thread, never on this one: this thread keeps no reference
        releaseOnUi(std::make_tuple(std::move(chat), std::move(keep)));
    });
}

std::optional<Reach> userPost(const QString& room, const QString& body, QString* error) {
    RoomMessage m;
    m.room = room;
    m.from = QStringLiteral("you");
    m.body = body;
    const std::optional<RoomMessage> posted = RoomStore::instance().post(m, error);
    if (!posted) return std::nullopt;
    const std::optional<RoomInfo> info = RoomStore::instance().room(posted->room);
    if (!info) return spread({}, {}, nullptr, true);
    return spread(info->members, RoomStore::mentions(posted->body, *info), nullptr, true);
}

}  // namespace irc
}  // namespace rk
