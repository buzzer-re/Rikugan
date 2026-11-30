#include "common/agent/FindingVerifier.h"

#include <QMetaObject>

#include "common/agent/ChatContext.h"
#include "common/agent/DbContext.h"
#include "common/agent/Notebook.h"
#include "common/agent/Subagents.h"
#include "common/agent/SystemPrompt.h"
#include "common/config/RikuganConfig.h"
#include "common/security/Sanitize.h"
#include "common/tools/Tool.h"
#include "common/util/ModuleLifetime.h"

namespace rk {

namespace {

constexpr int kMaxTurns = 12;

QString taskFor(const NotebookFinding& f) {
    auto clean = [](const QString& s) { return s.isEmpty() ? QStringLiteral("(none)") : sanitize::stripInjectionMarkers(s); };
    return renderPrompt(promptPiece("prompts/agents/verify_finding.md"),
                  {{"id", f.id},
                   {"category", f.category},
                   {"summary", clean(f.summary)},
                   {"address", f.address ? hex(*f.address) : QStringLiteral("(none)")},
                   {"function", clean(f.functionName)},
                   {"evidence", clean(f.evidence)}});
}

void verifyOne(const std::shared_ptr<DbContext>& db, const QString& id, const std::shared_ptr<CancelToken>& token) {
    const std::optional<NotebookFinding> f = db->notebook->get(id);
    if (!f) return;
    db->notebook->update(id, [](NotebookFinding& x) {
        x.status = QStringLiteral("verifying");
        x.verdictReason.clear();
    });
    const std::shared_ptr<ChatContext> ctx = serviceContext(db, QStringLiteral("verifier"));
    ctx->verifyingFinding = f->id;
    SubagentSpec spec;
    spec.name = QStringLiteral("verify %1").arg(f->id);
    spec.task = taskFor(*f);
    spec.silent = true;
    spec.maxTurns = kMaxTurns;
    spec.hostToolsOnly = true;
    spec.model = RikuganConfig::instance().verifierModel;
    const SubagentOutcome out = runSubagent(*ctx, spec, token);
    // no submit_verdict: the finding stays a draft, with why when there is something to say
    db->notebook->update(id, [&](NotebookFinding& x) {
        if (x.status != QLatin1String("verifying")) return;
        x.status = QStringLiteral("draft");
        if (token->cancelled()) x.verdictReason.clear();
        else if (!out.error.isEmpty()) x.verdictReason = QStringLiteral("The verifier failed: %1").arg(out.error);
        else x.verdictReason = QStringLiteral("The verifier ended without a verdict.");
    });
}

}  // namespace

FindingVerifier::FindingVerifier(std::weak_ptr<DbContext> db) : st_(std::make_shared<State>()), db_(std::move(db)) {
    st_->token = std::make_shared<CancelToken>();
}

FindingVerifier::~FindingVerifier() { stop(); }

void FindingVerifier::enqueue(const QString& id) {
    {
        std::lock_guard<std::mutex> g(st_->mu);
        if (st_->stopped) return;
        for (const QString& q : st_->queue)
            if (q == id) return;
        st_->queue.push_back(id);
        if (st_->running) return;
        st_->running = true;
    }
    spawnThread([st = st_, weak = db_] { run(st, weak); });
}

void FindingVerifier::stop() {
    std::lock_guard<std::mutex> g(st_->mu);
    st_->stopped = true;
    st_->queue.clear();
    st_->token->cancel();
}

void FindingVerifier::run(std::shared_ptr<State> st, std::weak_ptr<DbContext> weak) {
    for (;;) {
        QString id;
        {
            std::lock_guard<std::mutex> g(st->mu);
            if (st->stopped || st->queue.empty()) {
                st->running = false;
                return;
            }
            id = st->queue.front();
            st->queue.pop_front();
        }
        std::shared_ptr<DbContext> db = weak.lock();
        if (!db) {
            std::lock_guard<std::mutex> g(st->mu);
            st->running = false;
            return;
        }
        verifyOne(db, id, st->token);
        // the database goes away on the UI thread, never on this one
        QMetaObject::invokeMethod(uiAnchor(), [keep = std::move(db)] {}, Qt::QueuedConnection);
    }
}

}  // namespace rk
