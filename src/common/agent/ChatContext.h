#pragma once
// What a tool call needs to know about the chat it runs for. Shared (shared_ptr) between the UI-thread
// ChatSession, the omc listener and tool workers; fields are set before the chat's session opens unless marked.
#include <atomic>
#include <functional>
#include <memory>
#include <string_view>

#include <QJsonObject>
#include <QSet>
#include <QString>
#include <QStringList>

#include "common/agent/Permissions.h"
#include "common/config/Profile.h"
#include "common/tools/MutationLog.h"
#include "common/tools/Tool.h"

namespace rk {

class Host;
class OmcSession;
class ResultCache;
class ToolRegistry;
struct DbContext;

enum class ApprovalChoice { Allow, AlwaysAllow, Deny };

// ApprovalChoice as frames carry it ("allow", "always", "deny").
inline QString approvalChoiceName(ApprovalChoice c) {
    return c == ApprovalChoice::Allow ? QStringLiteral("allow") : c == ApprovalChoice::AlwaysAllow ? QStringLiteral("always") : QStringLiteral("deny");
}
inline ApprovalChoice approvalChoiceFromName(const QString& s) {
    return s == QLatin1String("allow") ? ApprovalChoice::Allow : s == QLatin1String("always") ? ApprovalChoice::AlwaysAllow : ApprovalChoice::Deny;
}

struct ApprovalRequest {
    enum Kind { Script, Mutation };
    Kind kind = Script;
    QString toolName;
    QJsonObject arguments;
    QString reason;
    QString subagentId;  // the subagent asking (its own chat shows the card too); empty: the chat's agent
};

struct UserAnswer {
    bool cancelled = false;
    QString text;
};

// Implemented by the chat's UI side. Every method may be called from any non-UI thread and blocks it until the
// user answers or `token` is cancelled (then the card closes and the answer is Deny / cancelled).
class ChatUi {
public:
    virtual ~ChatUi() = default;
    virtual ApprovalChoice askApproval(const ApprovalRequest& req, const std::shared_ptr<CancelToken>& token) = 0;
    virtual UserAnswer askUser(const QString& question, const QStringList& options,
                               const std::shared_ptr<CancelToken>& token) = 0;
    // A mode decision card: kind "plan" (payload {text, steps:[...]}; answers "approve", "regenerate",
    // "cancel" or "reject:<feedback>") or "save" (payload {patches:[{address, original_hex, new_hex, description}]};
    // answers "save" or "discard"). Cancelled -> UserAnswer.cancelled.
    virtual UserAnswer askDecision(const QString& kind, const QJsonObject& payload,
                                   const std::shared_ptr<CancelToken>& token) = 0;
    // A frame for the chat view that did not come from omc (subagent progress, mode events): {"type": ...}.
    virtual void postUiEvent(const QJsonObject& event) = 0;
};

struct ChatContext {
    QString chatId;
    QString dbId;
    std::shared_ptr<DbContext> db;  // host, registry, cache
    Host* host = nullptr;
    ToolRegistry* registry = nullptr;
    ResultCache* cache = nullptr;
    QString artifactsDir;
    AnalysisProfile profile;
    // shared with the chat's subagents
    std::shared_ptr<MutationLog> mutations = std::make_shared<MutationLog>();
    std::shared_ptr<ChatUi> ui;  // null for headless chats (bulk renamer workers)
    // "Allow for this chat" on a script card, on a database-change card (shared with subagents, both ways)
    std::atomic<bool> alwaysAllowScripts{false};
    std::atomic<bool> alwaysAllowMutations{false};
    // disk / shell tool approvals (shared with subagents)
    std::shared_ptr<PermissionState> permissions = std::make_shared<PermissionState>();
    // the chat's omc session (set when it opens; read by tool workers for sendControl)
    std::weak_ptr<OmcSession> session;

    // Mode phase: a read-only phase refuses Mutating and Script tools.
    void setPhase(const QString& name, bool readOnly);
    QString phase() const;
    bool phaseReadOnly() const;

    // Chat tools shown only in some states (record_patch, research_note).
    void setToolShown(const QString& name, bool shown);
    bool toolShown(const QString& name) const;

    // Subagent depth: spawn_subagent is not offered to depth >= 1.
    int depth = 0;
    // set by the mode driver while /explore, /modify or /research run (shared with their subagents)
    std::shared_ptr<class ModeState> mode;
    // the tool call that spawned this subagent context (Agents tab), empty for chats
    QString subagentId;
    // the finding a verifier agent checks (FindingVerifier): only it gets submit_verdict
    QString verifyingFinding;
    // Rooms (IrcBridge), kept current by ChatSession: a run is in progress (the user's, or one omc started when a
    // message woke the session). `runDepth`: how many messages the current (or last) run is from the user: 0 for a
    // prompt, d+1 for a run a message from a depth-d run woke. Only a run below irc::kMaxWakeDepth wakes an idle chat
    // with what it sends, so chats cannot keep each other running. Set at each run's start on omc's event thread
    // (SessionListener), before any of the run's tool calls, from `nextDepth` (the deepest message that woke it).
    // `waking`: a message was given to the idle chat and its run has not started yet (its session is not closed for
    // the limit).
    std::atomic<bool> running{false};
    std::atomic<int> runDepth{0};
    std::atomic<int> nextDepth{0};
    std::atomic<bool> waking{false};
    std::atomic<qint64> lastActiveMs{0};
    // The chat's name in rooms ("amber-fox", ChatEntry::handle): empty until it first joins one. Any thread.
    void setHandle(const QString& handle);
    QString handle() const;

    // Observer of the chat's omc frame types (called on omc threads, must not block): the mode driver counts
    // turn_start with it to cap phases.
    void setFrameHook(std::function<void(std::string_view type)> fn);
    void notifyFrame(std::string_view type);

private:
    mutable std::mutex mu_;
    QString phase_;
    bool readOnly_ = false;
    QSet<QString> shown_;
    std::function<void(std::string_view)> frameHook_;
    QString handle_;
};

}  // namespace rk
