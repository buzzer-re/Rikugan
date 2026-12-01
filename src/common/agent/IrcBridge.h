#pragma once
// Rooms and messages between the databases open in this host, on omc's own peer messaging. A chat's agent writes
// `write agent://<database>` or `write agent://#<room>` like any omc peer message; omc hands the addresses it does not
// know to Rikugan (irc_outgoing, OmcOptions::ircBridge), and Rikugan delivers them with irc_deliver:
//   - `<database>` (the database's address, its file name: databaseAddress): to that database's chat (the one that
//     asked this database last, else its running or most recent chat), as a message from the sender's address; its
//     agent answers with `write agent://<sender>`. A database with no live chat answers through its responder, a
//     read-only agent with only its host tools.
//   - `#<room>`: the post goes to the room's log (Rooms.h) and, as an omc broadcast leg, to one chat of each other
//     database open here (rooms_auto_answer), or to that database's responder when it has no live chat.
// A busy chat reads a message at its next step; an idle one is woken with a turn of its own. A run that a message
// woke wakes no other chat with what it sends (it still reaches busy chats and the rooms), so chats cannot keep each
// other running. Every message shows as a card in the chats it leaves and reaches (rikugan_room).
// Only where one host holds several databases (Binary Ninja's tabs: databases::canOpenTab).
#include <deque>
#include <memory>
#include <mutex>

#include <QJsonObject>
#include <QString>

namespace rk {

class CancelToken;
class OmcSession;
struct ChatContext;
struct DbContext;

namespace irc {

// Whether chats get the bridge (a host with several databases).
bool enabled();
// The address of an open database: its file name, "-2", "-3" ... when another open one has the same; never starts
// with '#'. The same while both stay open.
QString databaseAddress(const DbContext& db);
std::shared_ptr<DbContext> databaseAt(const QString& address);

// The chats that take messages: a top-level chat whose bridged session opened (ChatSession), until it closes.
void attach(const std::shared_ptr<ChatContext>& chat);
void detach(const ChatContext* chat);
// `chat`'s run ended (ChatSession): it is no longer typing in the rooms whose posts woke it.
void runEnded(const ChatContext* chat);

// An irc_outgoing frame from `chat`'s session (omc's event thread): routed on a thread of its own, answered with
// irc_outgoing_result on `session`.
void outgoing(const std::shared_ptr<ChatContext>& chat, const std::weak_ptr<OmcSession>& session, const QJsonObject& frame);
// The user posts in a room (Rooms page, UI thread): stored, and it reaches the other databases like an agent's post.
bool userPost(const QString& room, const QString& body, QString* error);

}  // namespace irc

// A database's answers to questions while it has no live chat: one read-only agent run at a time, queued. DbContext
// owns it.
class RoomResponder {
public:
    struct Question {
        QString from;      // the asker's address ("you" for the user)
        QString room;      // empty: a direct question
        QString replyTo;   // the room message it answers
        QString body;
        std::weak_ptr<ChatContext> asker;  // the asking chat, for the answer
        QString replyAs;   // a direct question: the name the answer comes from, as the asker wrote it
    };
    static constexpr size_t kMaxQueued = 8;

    explicit RoomResponder(std::weak_ptr<DbContext> db);
    ~RoomResponder();
    RoomResponder(const RoomResponder&) = delete;
    RoomResponder& operator=(const RoomResponder&) = delete;

    // false when the queue is full (the asker is told so).
    bool enqueue(Question q);
    void stop();

private:
    struct State {
        std::mutex mu;
        std::deque<Question> queue;
        bool running = false;
        bool stopped = false;
        std::shared_ptr<CancelToken> token;
    };
    static void run(std::shared_ptr<State> st, std::weak_ptr<DbContext> weak);

    std::shared_ptr<State> st_;
    std::weak_ptr<DbContext> db_;
};

}  // namespace rk
