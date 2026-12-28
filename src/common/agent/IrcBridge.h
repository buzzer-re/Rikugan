#pragma once
// Rooms and messages between the chats of the databases open in this host, on omc's own peer messaging. A chat's
// agent writes `write agent://<to>` or `write agent://#<room>` like any omc peer message; omc hands the addresses it
// does not know to Rikugan (irc_outgoing, OmcOptions::ircBridge), and Rikugan delivers them with irc_deliver:
//   - `#<room>`: the post goes to the room's log (Rooms.h) and, as an omc broadcast leg (rooms_auto_answer), to every
//     chat in the room but the sender's, signed with the sender's handle. A chat that posts in a room it is not in
//     joins it; the first post to a room that does not exist creates it with every chat of the open databases.
//   - `<handle>` (a chat's room name, "amber-fox"): to that chat, signed with the sender's handle.
//   - `<database>` (the database's address, its file name: databaseAddress): to one chat of that database (the one
//     that asked this database last, else its running or most recent chat), as a message from the sender's address.
// A chat whose session is closed is reopened (the UI's ChatOpener) to take the message; a chat of a database that is no
// longer open is named as not reached. A busy chat reads a message at its next step; an idle one is woken with a turn
// of its own. A run that a message woke wakes no other chat with what it sends (it still reaches busy chats and the
// rooms), so chats cannot keep each other running. Every message shows as a card in the chats it leaves and reaches
// (rikugan_room). The chats of the other Rikugan processes on this machine (another IDA, a Binary Ninja: Peers.h) take
// part too, once startPeers ran: their process delivers to them, by the same rules, from a message in its inbox. On
// where a host holds several databases (Binary Ninja's tabs), or where this process takes part with the others.
#include <functional>
#include <memory>
#include <optional>

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include "common/agent/Rooms.h"

namespace rk {

class OmcSession;
struct ChatContext;
struct DbContext;

namespace irc {
// How many messages deep from the user a run may be and still wake an idle chat (ChatContext::runDepth): the user's
// post or prompt is 0, the chat it wakes runs at 1, and so on. Three lets the user ask one chat to get help from another
// and have the answer come back, and stops two chats from keeping each other running.
inline constexpr int kMaxWakeDepth = 3;

// Whether chats get the bridge (a host with several databases, or a process that takes part with the others).
bool enabled();
// Plugin init, UI thread: this process takes part in rooms with the other Rikugan processes on this machine, as `host`
// ("ida" or "binja"). Unload: stopPeers.
void startPeers(const QString& host);
void stopPeers();
// The host of the Rikugan process that has `dbId` open ("IDA Pro", "Binary Ninja"), or empty when it is this one's or
// none has it. UI thread.
QString hostOf(const QString& dbId);
// The databases open in the other Rikugan processes, with their addresses.
struct OtherDatabase {
    QString address, file, host;
};
QList<OtherDatabase> otherDatabases();
// The address of an open database: its file name, "-2", "-3" ... when another open one has the same; never starts
// with '#'. The same while both stay open.
QString databaseAddress(const DbContext& db);
std::shared_ptr<DbContext> databaseAt(const QString& address);

// How a chat whose session is closed takes a message: the UI (ChatHub, which owns the chats' sessions) opens it,
// resuming its session, and returns its context; null when it cannot. Opening may close another idle session (the
// live-session limit). UI thread.
using ChatOpener = std::function<std::shared_ptr<ChatContext>(const std::shared_ptr<DbContext>& db, const QString& chatId)>;
void setChatOpener(ChatOpener opener);

// The chats a room can hold: every used chat of every open database, oldest database first (`name` empty for a chat
// with no handle yet). UI thread.
QList<RoomMember> openChats();
// A chat as a room member, its handle given now when it has none: an adjective and an animal ("amber-fox"), unique
// among the chats of the open databases and the rooms' members ("-2", "-3" ... on a clash), saved in chats.json.
// nullopt for an unknown chat. UI thread.
std::optional<RoomMember> memberOf(const QString& dbId, const QString& chatId);
// The same for a chat's context (a context outside its database's chat list keeps its handle in the context only).
RoomMember memberOf(ChatContext& chat);

// Where a member chat is now, for the Rooms page. UI thread.
enum class MemberState {
    Running,         // its agent is working
    Open,            // its session is open and idle: a message wakes it
    Closed,          // its session is closed: a message reopens it (its unread messages arrive when it opens)
    DatabaseClosed,  // its database is not open here: messages wait for it
    Deleted,         // its chat no longer exists
};
MemberState stateOf(const RoomMember& m);
// The user takes a chat out of a room (Rooms page): it gets nothing more from it and cannot post its way back in; it
// stops typing there. False with *error.
bool removeFromRoom(const QString& room, const QString& db, const QString& chat, QString* error);
// Gives a chat its room messages it has not had (RoomMember::delivered), as messages from their senders, on a thread
// of its own. A chat that is idle is woken by them unless `mayWake` is false (then they wait for its next run). Called
// when its session opens, when a run of it starts and when a room it is in gets a post. Any thread.
void deliverUnread(const std::shared_ptr<ChatContext>& chat, bool mayWake);
// A normal prompt's room backlog: prepare and finish on its worker, send only the prepared frames from agent_start.
// No marks move if omc refuses the prompt or runs a command without invoking the agent.
struct PreparedUnread;
std::shared_ptr<PreparedUnread> prepareUnread(ChatContext& chat);
void sendPrepared(PreparedUnread& prepared, OmcSession& session);
void finishPrepared(const std::shared_ptr<ChatContext>& chat, const std::shared_ptr<PreparedUnread>& prepared);
// The chats that take messages: a top-level chat whose bridged session opened (ChatSession), until it closes.
void attach(const std::shared_ptr<ChatContext>& chat);
void detach(const ChatContext* chat);
// `chat`'s run started or ended (ChatSession): the rooms it writes an answer in show it typing while the run lasts,
// and its answers there end with the run.
void runStarted(const ChatContext* chat);
void runEnded(const ChatContext* chat);
// Who is writing an answer in `room` now (handles, sorted): a chat a room message woke (or a direct message of the
// room's conversation reached) whose run is going on and which has not posted there since. Computed from the chats'
// live state, so it never outlasts a run. UI thread; RoomStore::notifier() signals the room when it may have changed.
QStringList typing(const QString& room);
// The user prompted `chat` itself (ChatSession): its direct messages are its own again, not part of a room's
// conversation (the room they started in no longer shows them).
void userPrompted(const ChatContext* chat);

// An irc_outgoing frame from `chat`'s session (omc's event thread): routed on a thread of its own, answered with
// irc_outgoing_result on `session`.
void outgoing(const std::shared_ptr<ChatContext>& chat, const std::weak_ptr<OmcSession>& session, const QJsonObject& frame);

// Where a post went: the handles of the chats it reached now, of those it waits for (their database is closed, or they
// are idle and the posting run cannot wake them: each gets it when its session opens or its next run starts), of
// those that will never get it (with why: the chat was deleted, or could not be opened), and whether room messages are
// off (rooms_auto_answer). Nothing posted is lost: every member has the room's messages it has not had.
struct Reach {
    QStringList reached;
    QStringList waiting;
    QStringList unreachable;
    bool off = false;
};
// The user posts in a room (Rooms page, UI thread): stored, and it reaches every chat in the room. nullopt with
// *error when it was not stored.
std::optional<Reach> userPost(const QString& room, const QString& body, QString* error);

}  // namespace irc
}  // namespace rk
