#include "common/agent/ChatSession.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>

#include <QCoreApplication>
#include <QDateTime>
#include <QEvent>
#include <QFileInfo>
#include <QJsonDocument>
#include <QList>
#include <QPointer>

#include "common/agent/ChatTools.h"
#include "common/agent/Mentions.h"
#include "common/agent/DbContext.h"
#include "common/agent/IrcBridge.h"
#include "common/agent/SessionListener.h"
#include "common/agent/Subagents.h"
#include "common/agent/SystemPrompt.h"
#include "common/config/RikuganConfig.h"
#include "common/omc/AuthSync.h"
#include "common/omc/EventQueue.h"
#include "common/omc/OmcSession.h"
#include "common/util/Files.h"
#include "common/util/Log.h"

namespace rk {

namespace {

constexpr int kMaxLiveSessions = 4;
QList<ChatSession*> g_lru;  // UI thread; front = most recent

std::string dump(const QJsonObject& o) { return compactJson(o).toStdString(); }

QJsonObject approvalJson(const ApprovalRequest& r) {
    return QJsonObject{{"kind", r.kind == ApprovalRequest::Mutation ? "mutation" : "script"},
                       {"toolName", r.toolName},
                       {"arguments", r.arguments},
                       {"reason", r.reason}};
}

ApprovalRequest approvalFromJson(const QJsonObject& o) {
    ApprovalRequest r;
    r.kind = o.value(QStringLiteral("kind")).toString() == QLatin1String("mutation") ? ApprovalRequest::Mutation
                                                                                    : ApprovalRequest::Script;
    r.toolName = o.value(QStringLiteral("toolName")).toString();
    r.arguments = o.value(QStringLiteral("arguments")).toObject();
    r.reason = o.value(QStringLiteral("reason")).toString();
    return r;
}

}  // namespace

// Cards asked from tool workers. Requests and cancellations reach the UI through the chat's EventQueue (which
// survives the ChatSession being destroyed); answers come back through answer*() on the UI thread.
class ChatUiBridge : public ChatUi {
public:
    explicit ChatUiBridge(std::shared_ptr<EventQueue> q) : q_(std::move(q)) {}

    // A subagent's card shows in its own chat too (its transcript in SubagentRegistry), answered through this chat:
    // the end of the card (answered, cancelled) reaches both copies.
    ApprovalChoice askApproval(const ApprovalRequest& req, const std::shared_ptr<CancelToken>& token) override {
        const int id = open();
        const std::string card = dump(QJsonObject{{"type", "rikugan_approval"}, {"requestId", id}, {"request", approvalJson(req)}});
        q_->push(card);
        if (!req.subagentId.isEmpty()) SubagentRegistry::instance().appendFrame(req.subagentId, card);
        const Answer a = wait(id, token);
        const std::string end = dump(a.cancelled ? QJsonObject{{"type", "rikugan_card_cancelled"}, {"requestId", id}}
                                                 : QJsonObject{{"type", "rikugan_card_resolved"},
                                                               {"requestId", id},
                                                               {"choice", approvalChoiceName(a.choice)}});
        if (!a.cancelled) q_->push(end);  // the chat's copy, when the subagent's chat answered (wait() sends a cancel)
        if (!req.subagentId.isEmpty()) SubagentRegistry::instance().appendFrame(req.subagentId, end);
        return a.cancelled ? ApprovalChoice::Deny : a.choice;
    }

    UserAnswer askUser(const QString& question, const QStringList& options,
                       const std::shared_ptr<CancelToken>& token) override {
        const int id = open();
        q_->push(dump(QJsonObject{{"type", "rikugan_question"},
                                  {"requestId", id},
                                  {"question", question},
                                  {"options", QJsonArray::fromStringList(options)}}));
        const Answer a = wait(id, token);
        return UserAnswer{a.cancelled, a.text};
    }

    UserAnswer askDecision(const QString& kind, const QJsonObject& payload, const std::shared_ptr<CancelToken>& token) override {
        const int id = open();
        q_->push(dump(QJsonObject{{"type", "rikugan_decision"}, {"requestId", id}, {"kind", kind}, {"payload", payload}}));
        const Answer a = wait(id, token);
        return UserAnswer{a.cancelled, a.text};
    }

    void postUiEvent(const QJsonObject& event) override { q_->push(dump(event)); }

    void answerApproval(int id, ApprovalChoice c) {
        std::lock_guard<std::mutex> g(mu_);
        auto it = pending_.find(id);
        if (it == pending_.end()) return;
        it->second.done = true;
        it->second.choice = c;
        cv_.notify_all();
    }

    void answerQuestion(int id, const UserAnswer& a) {
        std::lock_guard<std::mutex> g(mu_);
        auto it = pending_.find(id);
        if (it == pending_.end()) return;
        it->second.done = true;
        it->second.cancelled = a.cancelled;
        it->second.text = a.text;
        cv_.notify_all();
    }

    // The chat is going away: every open card resolves as cancelled.
    void detach() {
        std::lock_guard<std::mutex> g(mu_);
        detached_ = true;
        for (auto& [id, a] : pending_) {
            a.done = true;
            a.cancelled = true;
        }
        cv_.notify_all();
    }

private:
    struct Answer {
        bool done = false;
        bool cancelled = false;
        ApprovalChoice choice = ApprovalChoice::Deny;
        QString text;
    };

    int open() {
        std::lock_guard<std::mutex> g(mu_);
        const int id = next_++;
        pending_[id] = Answer{};
        if (detached_) pending_[id] = Answer{true, true, ApprovalChoice::Deny, {}};
        return id;
    }

    Answer wait(int id, const std::shared_ptr<CancelToken>& token) {
        std::unique_lock<std::mutex> lk(mu_);
        while (!pending_[id].done) {
            cv_.wait_for(lk, std::chrono::milliseconds(100));
            if (!pending_[id].done && token && token->cancelled()) {
                pending_[id].done = true;
                pending_[id].cancelled = true;
                lk.unlock();
                q_->push(dump(QJsonObject{{"type", "rikugan_card_cancelled"}, {"requestId", id}}));
                lk.lock();
            }
        }
        Answer a = pending_[id];
        pending_.erase(id);
        return a;
    }

    std::shared_ptr<EventQueue> q_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::map<int, Answer> pending_;
    int next_ = 1;
    bool detached_ = false;
};

ChatSession::ChatSession(std::shared_ptr<DbContext> db, ChatEntry entry, QObject* parent)
    : QObject(parent), db_(std::move(db)), entry_(std::move(entry)) {
    static const int reg = [] {
        qRegisterMetaType<rk::ApprovalRequest>();
        qRegisterMetaType<rk::ChatEntry>();
        return 0;
    }();
    (void)reg;
    events_ = std::make_shared<EventQueue>(this);
    bridge_ = std::make_shared<ChatUiBridge>(events_);
    ctx_ = std::make_shared<ChatContext>();
    ctx_->chatId = entry_.chatId;
    ctx_->setHandle(entry_.handle);
    ctx_->dbId = db_->dbId;
    ctx_->db = db_;
    ctx_->host = db_->host.get();
    ctx_->registry = &db_->registry;
    ctx_->cache = &db_->cache;
    ctx_->artifactsDir = db_->artifactsDir();
    ctx_->profile = activeProfile();
    ctx_->ui = bridge_;
    std::weak_ptr<EventQueue> wq = events_;
    ctx_->mutations->setOnChanged([wq] {
        if (auto q = wq.lock()) q->push(R"({"type":"rikugan_mutations_changed"})");
    });
    ctx_->permissions->setSink([wq](const QJsonObject& f) {
        if (auto q = wq.lock()) q->push(dump(f));
    });
}

ChatSession::~ChatSession() {
    g_lru.removeAll(this);
    // its mode job and every agent it started end with it (their own sessions do not see this one close)
    if (jobToken_) jobToken_->cancel();
    SubagentRegistry::instance().cancelChat(entry_.chatId);
    ctx_->mutations->setOnChanged({});
    ctx_->permissions->setSink({});
    ctx_->permissions->cancelAll();
    irc::detach(ctx_.get());  // no room message goes to a session that is closing
    bridge_->detach();
    events_->detach();
    if (listener_) listener_->setFrameFn({});
    if (session_) session_->close();
}

bool ChatSession::isOpen() const { return session_ && !session_->closed(); }

void ChatSession::touch(ChatSession* s) {
    g_lru.removeAll(s);
    g_lru.prepend(s);
    int open = 0;
    for (ChatSession* c : g_lru) open += c->isOpen() ? 1 : 0;
    for (qsizetype i = g_lru.size() - 1; i >= 0 && open > kMaxLiveSessions; --i) {
        ChatSession* c = g_lru[i];
        // a chat a message is waking (its run has not started yet) stays open for it
        if (c != s && c->isOpen() && !c->busy() && !c->ctx_->waking) {
            c->closeSession();
            --open;
        }
    }
}

void ChatSession::ensureOpen() {
    // a session omc refused to start (no model yet) is tried again: a model may have been connected since
    if (session_ && session_->openFailed()) closeSession();
    if (!isOpen()) openSession();
    touch(this);
}

void ChatSession::openSession() {
    const RikuganConfig& cfg = RikuganConfig::instance();
    QStringList builtin = builtinTools(ctx_->profile);
    const std::shared_ptr<ChatContext> ctx = ctx_;
    // rooms and questions to the other databases open here (IrcBridge.h), for the chats themselves: messages go out
    // with write agent://..., and omc's wait collects the answers
    const bool bridged = irc::enabled() && ctx_->depth == 0;
    if (bridged && builtin.contains(QStringLiteral("write"))) builtin << QStringLiteral("wait");
    // its room handle, given while it was closed, is in its system prompt
    if (const ChatEntry* e = db_->chats->find(entry_.chatId); e && !e->handle.isEmpty()) {
        entry_.handle = e->handle;
        ctx_->setHandle(e->handle);
    }

    OmcOptions o;
    o.cwd = db_->scratchDir();
    o.sessionDir = db_->sessionsDir();
    o.resume = entry_.sessionFile;
    o.model = cfg.model;
    o.thinking = cfg.thinking;
    o.systemPrompt = buildSystemPrompt(*db_, *ctx_, builtin);
    o.builtinTools = builtin;
    o.hostTools = chatHostTools(*ctx);
    o.ircBridge = bridged;
    // a name the user chose (or a fork's) is the session's too; otherwise omc names it after the first exchange
    if (entry_.titleByUser) o.title = entry_.title;

    std::weak_ptr<EventQueue> wq = events_;
    std::weak_ptr<ChatContext> wctx = ctx_;
    auto reloading = std::make_shared<std::atomic<bool>>(false);
    listener_ = std::make_shared<SessionListener>(ctx_, [wq, wctx, reloading](std::string_view type, const std::string& json) {
        if (*reloading && type == "command_output") return;  // the /reload below is not the user's
        if (auto c = wctx.lock()) c->notifyFrame(type);
        if (auto q = wq.lock()) q->push(json);
    });
    session_ = OmcSession::open(o, listener_);
    listener_->setSession(session_);
    ctx_->session = session_;
    if (o.ircBridge) irc::attach(ctx_);
    if (!entry_.sessionFile.isEmpty()) {
        transcriptPending_ = true;
        // while the provider's prompt cache holds the chat's last request, omc resumes with the system prompt and tools
        // of that request: its /reload takes the ones of this opening (no model call; nothing happens when they match)
        session_->post([reloading](OmcSession& s) {
            *reloading = true;
            const QJsonObject r = s.request(QJsonObject{{"type", "prompt"}, {"message", "/reload"}});
            *reloading = false;
            if (s.isOpen() && !r.value(QStringLiteral("success")).toBool())
                log(QStringLiteral("Rikugan: the chat keeps its earlier system prompt: %1").arg(r.value(QStringLiteral("error")).toString()));
        });
        session_->post([wq](OmcSession& s) {
            const QJsonObject r = s.request(QJsonObject{{"type", "get_messages"}});
            if (auto q = wq.lock())
                q->push(dump(QJsonObject{{"type", "rikugan_transcript"},
                                         {"messages", r.value(QStringLiteral("data")).toObject().value(QStringLiteral("messages"))}}));
        });
    }
    session_->post([wq](OmcSession& s) {
        if (auto q = wq.lock()) q->push(dump(QJsonObject{{"type", "rikugan_state"}, {"state", s.cachedState()}}));
    });
    Q_EMIT openChanged(true);
}

void ChatSession::closeSession() {
    if (!session_) return;
    irc::detach(ctx_.get());
    if (listener_) listener_->setFrameFn({});
    ctx_->permissions->cancelAll();
    session_->close();
    session_.reset();
    listener_.reset();
    ctx_->session.reset();
    // a run omc started ends with its session
    if (omcRun_) {
        omcRun_ = false;
        setBusy(false);
    }
    Q_EMIT openChanged(false);
}

void ChatSession::hostToolsChanged() {
    if (!session_) return;
    if (!busy_) {
        closeSession();
        return;
    }
    const QJsonArray tools = chatHostTools(*ctx_);
    session_->post([tools](OmcSession& s) { s.request(QJsonObject{{"type", "set_host_tools"}, {"tools", tools}}); });
    reopenWhenIdle_ = true;
}

void ChatSession::settingsChanged() {
    if (busy_) {
        reopenWhenIdle_ = true;
        return;
    }
    ctx_->profile = activeProfile();
    closeSession();
}

void ChatSession::sendPrompt(const QString& text, const QJsonArray& givenImages, const QList<Attachment>& givenAttachments) {
    QJsonArray images = givenImages;
    QList<Attachment> attachments = givenAttachments;
    if (images.isEmpty()) {
        // a queued message going out now: the images it was typed with
        for (qsizetype i = 0; i < queuedImages_.size(); ++i)
            if (queuedImages_[i].first == text) {
                images = queuedImages_.takeAt(i).second;
                break;
            }
    }
    if (attachments.isEmpty()) {
        for (qsizetype i = 0; i < queuedAttachments_.size(); ++i)
            if (queuedAttachments_[i].first == text) {
                attachments = queuedAttachments_.takeAt(i).second;
                break;
            }
    }
    if (busy_) {
        if (!images.isEmpty()) queuedImages_.append({text, images});
        if (!attachments.isEmpty()) queuedAttachments_.append({text, attachments});
        // a message typed while the agent works reaches it at its next turn (omc's steer); commands, a chat whose
        // session never started, and messages whose files and mentions need the worker wait for the run to end
        const bool needsWorker = !attachments.isEmpty() || !findMentions(text).isEmpty();
        if (!text.startsWith(QLatin1Char('/')) && !needsWorker && session_ && session_->isOpen() && !session_->openFailed()) {
            steering_ << text;
            QJsonObject steer{{"type", "steer"}, {"message", text}};
            if (!images.isEmpty()) steer.insert(QStringLiteral("images"), images);
            session_->sendControl(steer);
        } else {
            queue_ << text;
        }
        queueUpdated();
        return;
    }
    ensureOpen();
    setBusy(true);
    // the user's turn: what it posts in rooms may wake the other chats (SessionListener sees the prompt in flight), and
    // its direct messages are no longer a room's conversation
    irc::userPrompted(ctx_.get());
    ctx_->lastActiveMs = QDateTime::currentMSecsSinceEpoch();
    if (entry_.title.isEmpty()) entry_.title = ChatIndex::titleFrom(text);
    entry_.lastActiveAt = QDateTime::currentMSecsSinceEpoch();
    persistEntry();
    std::weak_ptr<EventQueue> wq = events_;
    std::shared_ptr<DbContext> db = db_;
    std::shared_ptr<ChatContext> ctx = ctx_;
    session_->post([wq, db, ctx, listener = listener_, text, images, attachments](OmcSession& s) {
        // omc recognises its commands (/skill:x, /compact ...) only at the start of the text
        QString prefix;
        if (!text.startsWith(QLatin1Char('/')))
            prefix = expandMentions(*db, *ctx, text, nullptr) + stageAttachments(db->scratchDir(), attachments, ctx->profile) +
                     contextPrefix(*db, *ctx);
        const OmcSession::PromptOutcome out = listener->promptWithUnread(s, prefix + text, images);
        AuthSync::run();
        if (auto q = wq.lock())
            q->push(dump(QJsonObject{{"type", "rikugan_prompt_done"},
                                     {"status", out.status},
                                     {"error", out.error},
                                     {"text", out.lastText},
                                     {"state", s.cachedState()}}));
    });
}

void ChatSession::runJob(std::function<void(OmcSession&)> job, std::function<void()> done) {
    runJob([job = std::move(job)](OmcSession& s, const std::shared_ptr<CancelToken>&) { job(s); }, std::move(done));
}

void ChatSession::runJob(std::function<void(OmcSession&, const std::shared_ptr<CancelToken>&)> job,
                         std::function<void()> done) {
    ensureOpen();
    setBusy(true);
    const int id = nextJob_++;
    jobDone_[id] = std::move(done);
    auto token = std::make_shared<CancelToken>();
    jobToken_ = token;
    std::weak_ptr<EventQueue> wq = events_;
    session_->post([wq, id, token, job = std::move(job)](OmcSession& s) {
        job(s, token);
        if (auto q = wq.lock()) q->push(dump(QJsonObject{{"type", "rikugan_job_done"}, {"jobId", id}, {"state", s.cachedState()}}));
    });
}

void ChatSession::postLocal(const QJsonObject& event) { Q_EMIT frame(event); }

void ChatSession::stop() {
    if (session_)
        for (const QString& t : std::as_const(steering_))
            session_->sendControl(QJsonObject{{"type", "remove_queued_message"}, {"message", t}, {"queue", "steering"}});
    if (!queue_.isEmpty() || !steering_.isEmpty()) {
        queue_.clear();
        steering_.clear();
        queueUpdated();
    }
    if (jobToken_) jobToken_->cancel();  // a mode waiting on a card or a subagent
    ctx_->permissions->cancelAll();
    if (session_) session_->abort();
}

// index into queued(): the steered messages first, then the ones waiting for the run to end
void ChatSession::removeQueued(int index) {
    if (index < 0 || index >= steering_.size() + queue_.size()) return;
    if (index < steering_.size()) {
        if (session_)
            session_->sendControl(QJsonObject{{"type", "remove_queued_message"}, {"message", steering_[index]}, {"queue", "steering"}});
        steering_.removeAt(index);
    } else {
        queue_.removeAt(index - steering_.size());
    }
    queueUpdated();
}

void ChatSession::sendQueuedNow(int index) {
    QStringList order = queued();
    if (index < 0 || index >= order.size()) return;
    const QString text = order.takeAt(index);
    if (!busy_) {
        removeQueued(index);
        if (text.startsWith(QLatin1Char('/')) && commandRunner_) commandRunner_(text);
        else sendPrompt(text);
        return;
    }
    stop();  // drops both queues (and omc's copy of the steered ones)
    // what waits now goes out when the stopped run ends: this message first, the others after it, all as prompts
    queue_ = QStringList{text} + order;
    queueUpdated();
}

// The run ended before the agent took these (a mode waiting on a card, a run that stopped early): they leave omc's
// queue and go out as the next prompts.
void ChatSession::reclaimSteering() {
    if (steering_.isEmpty()) return;
    if (session_)
        for (const QString& t : std::as_const(steering_))
            session_->sendControl(QJsonObject{{"type", "remove_queued_message"}, {"message", t}, {"queue", "steering"}});
    queue_ = steering_ + queue_;
    steering_.clear();
    queueUpdated();
}

void ChatSession::setTitle(const QString& title) {
    entry_.title = title;
    entry_.titleByUser = true;
    persistEntry();
    // the session file carries the name too, and omc stops naming it
    if (session_ && isOpen()) session_->post([title](OmcSession& s) { s.request(QJsonObject{{"type", "set_session_name"}, {"name", title}}); });
}

void ChatSession::setModel(const QString& model) {
    changeSetting(QJsonObject{{"type", "set_model"}, {"provider", model.section(QLatin1Char('/'), 0, 0)},
                              {"modelId", model.section(QLatin1Char('/'), 1)}});
}

void ChatSession::setThinkingLevel(const QString& level) {
    changeSetting(QJsonObject{{"type", "set_thinking_level"}, {"level", level}});
}

// A session setting: the request, then the state the panel shows.
void ChatSession::changeSetting(const QJsonObject& request) {
    ensureOpen();
    session_->post([request](OmcSession& s) {
        s.request(request);
        s.refreshState();
    });
    std::weak_ptr<EventQueue> wq = events_;
    session_->post([wq](OmcSession& s) {
        if (auto q = wq.lock()) q->push(dump(QJsonObject{{"type", "rikugan_state"}, {"state", s.cachedState()}}));
    });
}

void ChatSession::fork(std::function<void(const ChatEntry&)> done, std::function<void(const QString&)> failed) {
    if (busy_) {
        failed(QStringLiteral("The chat is busy."));
        return;
    }
    if (entry_.sessionFile.isEmpty()) {
        failed(QStringLiteral("Nothing to fork yet."));
        return;
    }
    // a separate session on the same file: `fork` moves that session to the new file, this chat stays
    OmcOptions o;
    o.cwd = db_->scratchDir();
    o.sessionDir = db_->sessionsDir();
    o.resume = entry_.sessionFile;
    o.builtinTools = {QStringLiteral("read")};
    QPointer<ChatSession> self(this);
    auto forker = OmcSession::open(o, std::make_shared<SessionListener>(ctx_, nullptr));
    auto result = std::make_shared<QJsonObject>();
    std::weak_ptr<EventQueue> wq = events_;
    const QString source = entry_.chatId;
    forker->post([wq, result](OmcSession& s) {
        const QJsonObject r = s.request(QJsonObject{{"type", "fork"}});
        if (auto q = wq.lock()) q->push(dump(QJsonObject{{"type", "rikugan_fork_done"}, {"response", r}}));
        s.close();
    });
    // the reply is handled in drain(): stash the callbacks
    forkDone_ = [this, done, failed, source](const QJsonObject& r) {
        const QString file = r.value(QStringLiteral("data")).toObject().value(QStringLiteral("sessionFile")).toString();
        if (!r.value(QStringLiteral("success")).toBool() || file.isEmpty()) {
            failed(r.value(QStringLiteral("error")).toString(QStringLiteral("fork failed")));
            return;
        }
        ChatEntry e = db_->chats->create(source);
        e.sessionFile = file;
        e.title = entry_.title.isEmpty() ? QStringLiteral("Fork") : entry_.title + QStringLiteral(" (fork)");
        e.titleByUser = true;  // its own name: the copied session name must not replace it
        db_->chats->update(e);
        done(e);
    };
}

void ChatSession::answerApproval(int requestId, ApprovalChoice choice) { bridge_->answerApproval(requestId, choice); }
void ChatSession::answerQuestion(int requestId, const UserAnswer& answer) { bridge_->answerQuestion(requestId, answer); }
void ChatSession::answerPermission(const QString& key, PermissionChoice choice) { ctx_->permissions->answer(key, choice); }

void ChatSession::answerUiRequest(const QString& id, const QJsonObject& answer) {
    if (!session_) return;
    QJsonObject f = answer;
    f.insert(QStringLiteral("type"), QStringLiteral("extension_ui_response"));
    f.insert(QStringLiteral("id"), id);
    session_->sendControl(f);
}

bool ChatSession::event(QEvent* e) {
    if (e->type() == EventQueue::DrainEvent) {
        drain();
        return true;
    }
    return QObject::event(e);
}

void ChatSession::persistEntry() {
    db_->chats->update(entry_);
    Q_EMIT entryChanged(entry_);
}

void ChatSession::setBusy(bool busy) {
    busy_ = busy;
    ctx_->running = busy;
    if (busy) {
        ++suggestionFor_;
        suggestion_.clear();
        turnRan_ = false;
        irc::runStarted(ctx_.get());  // a room answer it writes shows as typing while this run lasts
    } else {
        ctx_->waking = false;
        irc::runEnded(ctx_.get());  // done answering the room posts that woke it
    }
    Q_EMIT busyChanged(busy);
}

void ChatSession::finishPrompt(const QString& status, const QString& error, const QString& text) {
    setBusy(false);
    Q_EMIT promptFinished(status, error, text);
    const bool answered = turnRan_ && status == QLatin1String("completed");
    startNext();
    if (answered && !busy_) requestSuggestion();
}

// omc's composer prediction: one side request on the chat's model, outside the conversation. The next prompt cancels it.
void ChatSession::requestSuggestion() {
    if (!RikuganConfig::instance().suggestNextMessage || !isOpen()) return;
    std::weak_ptr<EventQueue> wq = events_;
    session_->post([wq, at = suggestionFor_](OmcSession& s) {
        s.requestAsync(QJsonObject{{"type", "predict_prompt"}}, [wq, at](const QJsonObject& r) {
            if (auto q = wq.lock()) q->push(dump(QJsonObject{{"type", "rikugan_suggestion"}, {"at", at}, {"response", r}}));
        });
    });
}

void ChatSession::startNext() {
    if (busy_) return;
    reclaimSteering();
    if (reopenWhenIdle_) {
        reopenWhenIdle_ = false;
        ctx_->profile = activeProfile();
        closeSession();
    }
    // images of messages the agent took while it ran are in omc's hands: only the waiting ones keep theirs
    queuedImages_.removeIf([this](const QPair<QString, QJsonArray>& e) { return !queue_.contains(e.first); });
    queuedAttachments_.removeIf([this](const QPair<QString, QList<Attachment>>& e) { return !queue_.contains(e.first); });
    if (queue_.isEmpty()) return;
    const QString next = queue_.takeFirst();
    queueUpdated();
    if (next.startsWith(QLatin1Char('/')) && commandRunner_) commandRunner_(next);
    else sendPrompt(next);
}

// The queue changed: the panel shows it.
void ChatSession::queueUpdated() {
    Q_EMIT queueChanged(queued());
}

void ChatSession::queueCommand(const QString& text) {
    queue_ << text;
    queueUpdated();
    if (!busy_) startNext();
}

void ChatSession::drain() {
    for (const std::string& raw : events_->drain()) {
        const QJsonObject f = QJsonDocument::fromJson(QByteArray::fromStdString(raw)).object();
        const QString type = f.value(QStringLiteral("type")).toString();
        if (type == QLatin1String("rikugan_prompt_done")) {
            const QJsonObject st = f.value(QStringLiteral("state")).toObject();
            if (!st.isEmpty()) onState(st);
            finishPrompt(f.value(QStringLiteral("status")).toString(), f.value(QStringLiteral("error")).toString(),
                         f.value(QStringLiteral("text")).toString());
        } else if (type == QLatin1String("rikugan_job_done")) {
            std::function<void()> fn;
            auto jt = jobDone_.find(f.value(QStringLiteral("jobId")).toInt());
            if (jt != jobDone_.end()) {
                fn = std::move(jt->second);
                jobDone_.erase(jt);
            }
            const QJsonObject st = f.value(QStringLiteral("state")).toObject();
            if (!st.isEmpty()) onState(st);
            setBusy(false);
            if (fn) fn();
            if (!busy_) startNext();
        } else if (type == QLatin1String("rikugan_state")) {
            const QJsonObject st = f.value(QStringLiteral("state")).toObject();
            if (!st.isEmpty()) onState(st);
        } else if (type == QLatin1String("rikugan_suggestion")) {
            if (f.value(QStringLiteral("at")).toInt() != suggestionFor_) continue;
            const QJsonObject r = f.value(QStringLiteral("response")).toObject();
            if (!r.value(QStringLiteral("success")).toBool() && isOpen())
                log(QStringLiteral("Rikugan: no message suggestion: %1").arg(r.value(QStringLiteral("error")).toString()));
            suggestion_ = r.value(QStringLiteral("data")).toObject().value(QStringLiteral("prediction")).toString();
            Q_EMIT suggestionChanged();
        } else if (type == QLatin1String("rikugan_transcript")) {
            transcriptPending_ = false;
            Q_EMIT transcriptLoaded(f.value(QStringLiteral("messages")).toArray());
        } else if (type == QLatin1String("rikugan_approval")) {
            Q_EMIT approvalRequested(f.value(QStringLiteral("requestId")).toInt(),
                                     approvalFromJson(f.value(QStringLiteral("request")).toObject()));
        } else if (type == QLatin1String("rikugan_question")) {
            QStringList opts;
            for (const QJsonValue& v : f.value(QStringLiteral("options")).toArray()) opts << v.toString();
            Q_EMIT questionAsked(f.value(QStringLiteral("requestId")).toInt(), f.value(QStringLiteral("question")).toString(), opts);
        } else if (type == QLatin1String("rikugan_decision")) {
            Q_EMIT decisionRequested(f.value(QStringLiteral("requestId")).toInt(), f.value(QStringLiteral("kind")).toString(),
                                     f.value(QStringLiteral("payload")).toObject());
        } else if (type == QLatin1String("rikugan_card_cancelled")) {
            Q_EMIT cardCancelled(f.value(QStringLiteral("requestId")).toInt());
        } else if (type == QLatin1String("rikugan_card_resolved")) {
            Q_EMIT approvalResolved(f.value(QStringLiteral("requestId")).toInt(),
                                    approvalChoiceFromName(f.value(QStringLiteral("choice")).toString()));
        } else if (type == QLatin1String("rikugan_fork_done")) {
            if (forkDone_) {
                auto cb = std::move(forkDone_);
                forkDone_ = nullptr;
                cb(f.value(QStringLiteral("response")).toObject());
            }
        } else if (type == QLatin1String("notice") && f.value(QStringLiteral("level")).toString() == QLatin1String("title")) {
            // omc named the session after its first exchange (as omc and omp do)
            adoptTitle(f.value(QStringLiteral("message")).toString());
        } else {
            // the agent took (or still holds) the steered messages
            if (type == QLatin1String("queue_update")) {
                QStringList held;
                for (const QJsonValue& v : f.value(QStringLiteral("steering")).toArray()) held << v.toString();
                if (held != steering_) {
                    steering_ = held;
                    queueUpdated();
                }
            }
            // a run omc started itself (a peer or room message woke the session, or a background result came): busy
            // until its agent_end, then what waits runs (SessionListener marked it a woken run)
            if (type == QLatin1String("agent_start") && !busy_) {
                omcRun_ = true;
                setBusy(true);
            } else if (type == QLatin1String("agent_end") && omcRun_) {
                omcRun_ = false;
                setBusy(false);
                startNext();
            }
            if (type == QLatin1String("agent_start")) turnRan_ = true;
            // Mode jobs and omc-initiated runs do not use the normal prompt's prepared room deliveries.
            if (type == QLatin1String("agent_start") && (omcRun_ || !jobDone_.empty()) && irc::enabled() && ctx_->depth == 0)
                irc::deliverUnread(ctx_, false);
            // the context it uses now: after each turn, and as soon as a compaction ends (before the next turn)
            if ((type == QLatin1String("turn_end") || type == QLatin1String("auto_compaction_end") ||
                 type == QLatin1String("manual_compaction_end")) &&
                session_) {
                std::weak_ptr<EventQueue> wq = events_;
                session_->refreshStateAsync([wq](const QJsonObject& st) {
                    if (auto q = wq.lock()) q->push(dump(QJsonObject{{"type", "rikugan_state"}, {"state", st}}));
                });
            }
            Q_EMIT frame(f);
        }
    }
}

void ChatSession::onState(const QJsonObject& st) {
    // the session file omc wrote (lazily, after the first answer; also for a run a message woke): only once it is on
    // disk, since a chat resumes from it
    const QString file = st.value(QStringLiteral("sessionFile")).toString();
    if (!file.isEmpty() && file != entry_.sessionFile && QFileInfo::exists(file)) {
        entry_.sessionFile = file;
        persistEntry();
    }
    // a title omc gave the session while this chat was closed
    adoptTitle(st.value(QStringLiteral("sessionName")).toString());
    Q_EMIT stateChanged(st);
}

void ChatSession::adoptTitle(const QString& title) {
    const QString t = title.trimmed();
    if (t.isEmpty() || entry_.titleByUser || t == entry_.title) return;
    entry_.title = t;
    persistEntry();
}

}  // namespace rk
