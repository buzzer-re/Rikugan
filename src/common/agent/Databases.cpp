#include "common/agent/Databases.h"

#include <algorithm>
#include <map>
#include <mutex>

#include <QDateTime>
#include <QFileInfo>

#include "common/agent/ChatContext.h"
#include "common/agent/DbContext.h"
#include "common/agent/Subagents.h"
#include "common/tools/ToolDispatcher.h"
#include "common/util/ModuleLifetime.h"

namespace rk::databases {

namespace {

std::mutex g_mu;
std::vector<std::weak_ptr<DbContext>> g_all;
std::map<QString, qint64> g_openedAt;  // by database id
TabOpener g_tabOpener;

QString canonical(const QString& path) {
    const QFileInfo fi(path);
    const QString c = fi.canonicalFilePath();
    return c.isEmpty() ? fi.absoluteFilePath() : c;
}

bool matches(const DbContext& db, const QString& idOrPath) {
    if (db.dbId == idOrPath) return true;
    const QString want = canonical(idOrPath);
    for (const QString& p : {db.host->databasePath(), db.host->inputPath()})
        if (!p.isEmpty() && canonical(p) == want) return true;
    return false;
}

}  // namespace

void add(const std::shared_ptr<DbContext>& db) {
    std::lock_guard<std::mutex> g(g_mu);
    g_all.erase(std::remove_if(g_all.begin(), g_all.end(), [](const std::weak_ptr<DbContext>& w) { return w.expired(); }),
                g_all.end());
    g_all.push_back(db);
    // the time is kept for a database id seen again, so its address does not change when it is opened again
    g_openedAt.try_emplace(db->dbId, QDateTime::currentMSecsSinceEpoch());
}

qint64 openedAt(const QString& dbId) {
    std::lock_guard<std::mutex> g(g_mu);
    for (const std::weak_ptr<DbContext>& w : g_all)
        if (auto db = w.lock(); db && db->dbId == dbId) {
            const auto it = g_openedAt.find(dbId);
            return it == g_openedAt.end() ? 0 : it->second;
        }
    return 0;
}

std::vector<std::shared_ptr<DbContext>> all() {
    std::lock_guard<std::mutex> g(g_mu);
    std::vector<std::shared_ptr<DbContext>> out;
    for (const std::weak_ptr<DbContext>& w : g_all)
        if (auto db = w.lock()) out.push_back(db);
    return out;
}

std::shared_ptr<DbContext> find(const QString& idOrPath) {
    if (idOrPath.trimmed().isEmpty()) return nullptr;
    for (const std::shared_ptr<DbContext>& db : all())
        if (matches(*db, idOrPath.trimmed())) return db;
    return nullptr;
}

void setTabOpener(TabOpener opener) {
    std::lock_guard<std::mutex> g(g_mu);
    g_tabOpener = std::move(opener);
}

bool canOpenTab() {
    std::lock_guard<std::mutex> g(g_mu);
    return bool(g_tabOpener);
}

std::shared_ptr<DbContext> openTab(const QString& path, const std::shared_ptr<CancelToken>& token, QString* error) {
    if (auto open = find(path)) return open;
    TabOpener opener;
    {
        std::lock_guard<std::mutex> g(g_mu);
        opener = g_tabOpener;
    }
    if (!opener) {
        if (error) *error = QStringLiteral("this host cannot open another tab");
        return nullptr;
    }
    if (!QFileInfo(path).isFile()) {
        if (error) *error = QStringLiteral("no such file: %1").arg(path);
        return nullptr;
    }
    return opener(path, token, error);
}

bool readableFromAnother(const ToolSpec& spec) {
    if (spec.category == QLatin1String("chat")) return false;
    return !spec.has(Mutating) && !spec.has(Script) && !spec.has(Blocking) && !spec.has(External) && !spec.has(Internal);
}

ToolResult runOn(const QString& dbId, const QString& tool, const QJsonObject& args, const std::shared_ptr<CancelToken>& token) {
    std::shared_ptr<DbContext> db;
    for (const auto& d : all())
        if (d->dbId == dbId) db = d;  // by id only, never a path: list_databases gives the ids
    if (!db) return ToolResult::error(QStringLiteral("Error: no open database %1 (see list_databases)").arg(dbId));
    ToolResult r;
    const ToolSpec* spec = db->registry.find(tool);
    if (!spec || !readableFromAnother(*spec)) {
        r = ToolResult::error(QStringLiteral("Error: %1 cannot run on another database").arg(tool));
    } else if (spec->has(RequiresDecompiler) && !db->host->hasDecompiler()) {
        r = ToolResult::error(QStringLiteral("Error: %1 needs a decompiler, and that database has none").arg(tool));
    } else {
        const std::shared_ptr<ChatContext> ctx = serviceContext(db, QStringLiteral("another database"));
        if (ctx->profile.deniedTools.contains(tool)) {
            r = ToolResult::error(QStringLiteral("Error: the analysis profile denies %1").arg(tool));
        } else {
            try {
                r = ToolResult::ok(ToolDispatcher::runDirect(*db->host, db->registry, ctx.get(), tool, args, token));
            } catch (const ToolError& e) {
                r = ToolResult::error(QStringLiteral("Error: %1").arg(e.message()));
            } catch (const std::exception& e) {
                r = ToolResult::error(QStringLiteral("Error: %1").arg(QString::fromUtf8(e.what())));
            }
        }
    }
    // the user may close that tab meanwhile: its database goes away on the UI thread, never on this worker
    QMetaObject::invokeMethod(uiAnchor(), [keep = std::move(db)] {}, Qt::QueuedConnection);
    return r;
}

}  // namespace rk::databases
