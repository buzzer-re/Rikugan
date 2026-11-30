#pragma once
// Rooms and questions between the databases open in this host, on omc's own peer messaging. A chat's agent writes
// `write agent://<database>` or `write agent://#<room>` like any omc peer message; omc hands the addresses it does not
// know to Rikugan (irc_outgoing, OmcOptions::ircBridge) and Rikugan answers with the receipt:
//   - `<database>` (the database's address, its file name: databaseAddress): that database's responder, a read-only
//     agent with only its host tools, answers; the answer comes back into the asking chat as a peer message from that
//     address (irc_deliver), so a `wait` after the question ends with it.
//   - `#<room>`: the post goes to the room's log (Rooms.h), the sender's database joins the room, and each other
//     database open here reads it and answers through its responder when it can (rooms_auto_answer); answers go to
//     the room and to the asking chat. Answers never fan out again, so two databases cannot keep each other talking.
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

// An irc_outgoing frame from `chat`'s session (omc's event thread): routed on a thread of its own, answered with
// irc_outgoing_result on `session`.
void outgoing(const std::shared_ptr<ChatContext>& chat, const std::weak_ptr<OmcSession>& session, const QJsonObject& frame);
// The user posts in a room (Rooms page, UI thread): stored, and the member databases' responders may answer.
bool userPost(const QString& room, const QString& body, QString* error);

}  // namespace irc

// A database's answers to other databases' questions: one read-only agent run at a time, queued. DbContext owns it.
class RoomResponder {
public:
    struct Question {
        QString from;          // the asker's address ("you" for the user)
        QString room;          // empty: a direct question
        QString replyTo;       // the room message it answers
        QString body;
        std::weak_ptr<OmcSession> asker;  // the asking chat's session, for the answer
        QString replyAs;       // a direct question: the name the answer comes from, as the asker wrote it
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
