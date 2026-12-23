#include "common/agent/SessionListener.h"

#include <algorithm>

#include <QJsonArray>
#include <QJsonDocument>

#include "common/agent/IrcBridge.h"
#include "common/security/Sanitize.h"
#include "common/tools/ToolDispatcher.h"
#include "common/tools/ToolRegistry.h"

namespace rk {

SessionListener::SessionListener(std::shared_ptr<ChatContext> ctx, FrameFn onFrame)
    : ctx_(std::move(ctx)), frame_(std::move(onFrame)) {}

void SessionListener::setSession(const std::shared_ptr<OmcSession>& s) {
    std::lock_guard<std::mutex> g(mu_);
    session_ = s;
}

void SessionListener::setFrameFn(FrameFn fn) {
    std::lock_guard<std::mutex> g(mu_);
    frame_ = std::move(fn);
}

OmcSession::PromptOutcome SessionListener::promptWithUnread(OmcSession& session, const QString& text, const QJsonArray& images) {
    auto prepared = !session.closed() && session.isOpen() ? irc::prepareUnread(*ctx_) : nullptr;
    if (prepared) {
        std::lock_guard<std::mutex> g(mu_);
        preparedUnread_ = prepared;
    }
    auto outcome = session.prompt(text, images);
    if (prepared) {
        {
            std::lock_guard<std::mutex> g(mu_);
            preparedUnread_.reset();
        }
        irc::finishPrepared(ctx_, prepared);
    }
    return outcome;
}

void SessionListener::onFrame(std::string_view type, const std::string& json) {
    // disk / shell tool approvals are answered from the chat's grants or become a permission card; they never
    // reach the frame callback (the generic dialog card is for other omc dialogs)
    if (type == "extension_ui_request" && ctx_ && ctx_->permissions) {
        const QJsonObject f = QJsonDocument::fromJson(QByteArray::fromRawData(json.data(), qsizetype(json.size()))).object();
        const QString method = f.value(QStringLiteral("method")).toString();
        if (method == QLatin1String("cancel") && ctx_->permissions->cancelRequest(f.value(QStringLiteral("targetId")).toString()))
            return;
        if (method == QLatin1String("select")) {
            std::shared_ptr<OmcSession> s;
            {
                std::lock_guard<std::mutex> g(mu_);
                s = session_.lock();
            }
            if (s && ctx_->permissions->intercept(f, s, ctx_->subagentId)) return;
        }
    }
    // a peer message to a room or another database (omc's IRC bridge): routed off this thread, answered on the session
    if (type == "irc_outgoing" && ctx_) {
        std::weak_ptr<OmcSession> s;
        {
            std::lock_guard<std::mutex> g(mu_);
            s = session_;
        }
        irc::outgoing(ctx_, s, QJsonDocument::fromJson(QByteArray::fromRawData(json.data(), qsizetype(json.size()))).object());
        return;
    }
    // a run starts: how deep it is in a chain of messages (a prompt of Rikugan's in flight: 0) is decided here, before
    // any of its tool calls can send a message, never later on the UI thread
    if (type == "agent_start" && ctx_) {
        std::lock_guard<std::mutex> g(mu_);
        const std::shared_ptr<OmcSession> s = session_.lock();
        const int woken = ctx_->nextDepth.exchange(0);
        ctx_->runDepth = s && s->busy() ? 0 : std::max(1, woken);
        ctx_->waking = false;
        // No storage reads or delivery bookkeeping on omc's thread. The response to this quiet IRC command is
        // handled by OmcSession itself; it does not reenter SessionListener.
        if (s && preparedUnread_) {
            irc::sendPrepared(*preparedUnread_, *s);
            preparedUnread_.reset();
        }
    }
    FrameFn fn;
    {
        std::lock_guard<std::mutex> g(mu_);
        fn = frame_;
    }
    if (!fn) return;
    // a run's end, for runs omc starts itself (ChatSession): only that it ended, never the run's messages again (they
    // came as message_end, and a long run's copy would be parsed on the UI thread)
    if (type == "agent_end") {
        static const std::string kEnd = R"({"type":"agent_end"})";
        fn(type, kEnd);
        return;
    }
    fn(type, json);
}

void SessionListener::onHostToolCall(const QJsonObject& call) {
    std::shared_ptr<OmcSession> s;
    {
        std::lock_guard<std::mutex> g(mu_);
        s = session_.lock();
    }
    if (!s) return;  // closing: omc fails the call on its own when the session goes
    ToolDispatcher::instance().dispatch(ctx_, s, call);
}

void SessionListener::onHostToolCancel(const QString& targetId) {
    std::shared_ptr<OmcSession> s;
    {
        std::lock_guard<std::mutex> g(mu_);
        s = session_.lock();
    }
    if (s) ToolDispatcher::instance().cancel(s.get(), targetId);  // gone: its calls end with it
}

void SessionListener::onOpenFailed(const QString& error) {
    const QJsonObject f{{"type", "rikugan_open_failed"}, {"error", error}};
    onFrame("rikugan_open_failed", QJsonDocument(f).toJson(QJsonDocument::Compact).toStdString());
}

std::optional<QString> SessionListener::filterToolResult(const QString& tool, const QString& text) {
    // host tools went through ToolDispatcher already
    if (!ctx_ || (ctx_->registry && ctx_->registry->find(tool))) return std::nullopt;
    QString out = sanitize::stripInjectionMarkers(text);
    if (ctx_->profile.hasAnyIocFilter())
        out = sanitize::stripIocs(out, ctx_->profile.iocFilters, ctx_->profile.customFilterRules);
    if (out == text) return std::nullopt;
    return out;
}

}  // namespace rk
