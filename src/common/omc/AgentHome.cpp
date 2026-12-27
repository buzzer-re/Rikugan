#include "common/omc/AgentHome.h"

#include <atomic>
#include <mutex>

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QMetaObject>
#include <QSet>
#include <QUrl>

#include <omc.h>

#include "common/config/Paths.h"
#include "common/config/RikuganConfig.h"
#include "common/omc/AuthSync.h"
#include "common/omc/ExternalLogins.h"
#include "common/omc/ServiceSession.h"
#include "common/omc/YamlWriter.h"
#include "common/util/Embedded.h"
#include "common/util/Env.h"
#include "common/util/Files.h"
#include "common/util/Log.h"
#include "common/util/ModuleLifetime.h"

namespace rk {

namespace {

QString g_standaloneAgentDir;
QString g_baseCa;  // the CA file the environment named at start (prepare), under the connections' certificates
std::atomic<bool> g_discover{false};  // the latest applyProviderSettings' switch, for its reload thread
// omc's extendedContext as this process last set it: in config.yml at start (omc reads that once), then by
// /extended-context on a provider settings change
std::atomic<bool> g_extended{true};
constexpr char kMarker[] = ".rikugan-builtin";

QString firstExisting(std::initializer_list<const char*> files) {
    for (const char* f : files)
        if (QFileInfo::exists(QString::fromLatin1(f))) return QString::fromLatin1(f);
    return {};
}

void writeManagedConfig() {
    // omc reads its global settings once per process: these keep omc's side costs and host-unsafe paths off.
    // Approvals: omc's own mode stays yolo (Rikugan gates host tools itself); the disk and shell tools are set to
    // "prompt", so omc asks before each call and Rikugan answers from the chat's grants (Permissions.h).
    QJsonObject approval;
    for (const char* t : {"read", "write", "edit", "ast_edit", "grep", "glob", "bash"}) approval.insert(QLatin1String(t), "prompt");
    const QJsonObject cfg{
        {"tools", QJsonObject{{"approvalMode", "yolo"}, {"approval", approval}}},
        {"goal", QJsonObject{{"continuationModes", QJsonArray{"rpc"}}}},
        {"power", QJsonObject{{"sleepPrevention", "off"}}},
        {"providers", QJsonObject{{"cacheWarming", "off"}}},
        {"skills", QJsonObject{{"compressDescriptions", false}}},
        {"memory", QJsonObject{{"backend", "off"}}},
        {"mcp", QJsonObject{{"enableProjectConfig", false}}},
        // the host's MCP tools turned on or off during a run reach the model at its next step
        {"context", QJsonObject{{"applyToolChangesImmediately", true}}},
        {"extendedContext", RikuganConfig::instance().extendedContext},
    };
    g_extended = RikuganConfig::instance().extendedContext;
    writeFileAtomic(paths::omcAgentDir() + QStringLiteral("/config.yml"), toYaml(cfg));
}

void writeProjectPrompt() {
    const QString text = embeddedText("prompts/omc/project-prompt.md");
    if (text.isEmpty()) return;
    writeFileAtomic(paths::omcAgentDir() + QStringLiteral("/prompts/coding-agent/prompts/system/project-prompt.md"),
                    text.toUtf8());
}

// Custom connections' trusted certificates (a self-signed server, a private CA): omc trusts one extra CA file on top of
// the system store, so they join the file named in the environment at start (the system bundle on Linux, or the
// user's own) in one bundle. Returns the file omc should trust: that bundle, or the start's file when no connection
// names a certificate.
QString writeTrustBundle() {
    QByteArray certs;
    for (const CustomEndpoint& e : RikuganConfig::instance().customEndpoints) {
        if (e.caFile.isEmpty() || e.ignoreCertificate) continue;
        bool ok = false;
        const QByteArray pem = readFile(expandHome(e.caFile), &ok);
        if (!ok || !pem.contains("-----BEGIN CERTIFICATE-----")) {
            log(QStringLiteral("Rikugan: the certificate %1 of the connection %2 is not a readable PEM certificate")
                    .arg(e.caFile, e.id));
            continue;
        }
        certs += pem + '\n';
    }
    if (certs.isEmpty()) return g_baseCa;
    const QByteArray base = g_baseCa.isEmpty() ? QByteArray() : readFile(g_baseCa) + '\n';
    const QString path = paths::omcAgentDir() + QStringLiteral("/trusted-ca.pem");
    return writeFileAtomic(path, base + certs) ? path : g_baseCa;
}

// The hosts of the connections whose certificate is not checked, as omc_set_tls takes them.
QByteArray insecureHosts() {
    QStringList hosts;
    for (const CustomEndpoint& e : RikuganConfig::instance().customEndpoints)
        if (e.ignoreCertificate)
            if (const QString h = QUrl(e.baseUrl.trimmed()).host(); !h.isEmpty()) hosts << h;
    hosts.removeDuplicates();
    return hosts.join(QLatin1Char(',')).toUtf8();
}

// omc trusts the bundle and skips the ignored hosts from its next connection on
void applyTls() {
    const QString ca = writeTrustBundle();
    if (ca.isEmpty()) unsetEnv("OMC_EXTRA_CA_CERTS");
    else setEnv("OMC_EXTRA_CA_CERTS", ca);
    omc_set_tls(ca.isEmpty() ? nullptr : ca.toUtf8().constData(), insecureHosts().constData());
}

void applyDiscoveryEnv(bool on) {
    if (on) unsetEnv("OMC_NO_LOCAL_DISCOVERY");
    else setEnv("OMC_NO_LOCAL_DISCOVERY", QStringLiteral("1"));
}

}  // namespace

QString AgentHome::standaloneAgentDir() { return g_standaloneAgentDir; }

void AgentHome::prepare() {
    static bool done = false;
    if (done) return;
    done = true;

    const QString userAgent = qEnvironmentVariable("OMC_CODING_AGENT_DIR");
    const QString userConfig = qEnvironmentVariable("OMC_CONFIG_DIR");
    g_standaloneAgentDir = !userAgent.isEmpty()   ? expandHome(userAgent)
                           : !userConfig.isEmpty() ? expandHome(userConfig) + QStringLiteral("/agent")
                                                   : homeDir() + QStringLiteral("/.omc/agent");

    setEnv("OMC_CONFIG_DIR", paths::omcConfigDir());
    unsetEnv("OMC_CODING_AGENT_DIR");
    unsetEnv("PI_CODING_AGENT_DIR");
    // chats are named by omc after their first exchange; a stale value from the environment would stop it
    unsetEnv("OMC_NO_TITLE");
    unsetEnv("PI_NO_TITLE");
    applyDiscoveryEnv(RikuganConfig::instance().discoverLocalModels);
    if (qEnvironmentVariableIsEmpty("OMC_EXTRA_CA_CERTS")) {
        // the libcrypto a host loads first (Binary Ninja bundles one) may look for CAs elsewhere
        const QString ca = firstExisting(
            {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/cert.pem"});
        if (!ca.isEmpty()) setEnv("OMC_EXTRA_CA_CERTS", ca);
    }
    for (const char* var : {"OMC_EXTRA_CA_CERTS", "NODE_EXTRA_CA_CERTS", "SSL_CERT_FILE"})
        if (g_baseCa = qEnvironmentVariable(var); !g_baseCa.isEmpty()) break;

    ensureDir(paths::omcAgentDir());
    applyTls();
    writeManagedConfig();
    syncSkills();
    writeProjectPrompt();
    writeModelsYaml();
    // Claude Code's and Codex's logins before the first session reads auth.json
    if (RikuganConfig::instance().useExternalLogins) ExternalLogins::syncFiles(rikuganAuthPath(), {}, false);
}

void AgentHome::applyProviderSettings(std::function<void()> done) {
    applyTls();
    writeModelsYaml();
    const bool discover = RikuganConfig::instance().discoverLocalModels;
    applyDiscoveryEnv(discover);
    g_discover = discover;
    const bool extended = RikuganConfig::instance().extendedContext;
    spawnThread([done = std::move(done), extended] {
        // one reload at a time, each with the latest switch: two quick saves never leave the older one in effect
        static std::mutex mu;
        {
            std::lock_guard lock(mu);
            omc_reload_models(g_discover.load());
        }
        // omc's global settings are read once per process: its own command changes extendedContext and re-applies
        // every model's window at once (on the service session's worker; it runs without the model)
        if (g_extended.exchange(extended) != extended)
            if (const std::shared_ptr<OmcSession> s = ServiceSession::get())
                s->post([extended](OmcSession& o) {
                    const OmcSession::PromptOutcome r = o.prompt(extended ? QStringLiteral("/extended-context on")
                                                                          : QStringLiteral("/extended-context off"));
                    if (r.status != QLatin1String("completed"))
                        log(QStringLiteral("Rikugan: extended context was not changed: %1").arg(r.error));
                });
        if (done) QMetaObject::invokeMethod(uiAnchor(), done, Qt::QueuedConnection);
    });
}

void AgentHome::writeModelsYaml() {
    const RikuganConfig& c = RikuganConfig::instance();
    const QString path = paths::omcAgentDir() + QStringLiteral("/models.yml");
    // the service session's model: no key and no `auth: none`, so omc never counts it as available or picks it as a
    // default, while naming it explicitly still opens a session (app_resolve_model_pattern searches the whole catalog)
    QJsonObject providers{{serviceProvider(), QJsonObject{{"baseUrl", "http://127.0.0.1:9/v1"},
                                                          {"api", "openai-completions"},
                                                          {"models", QJsonArray{QJsonObject{{"id", "settings"}}}}}}};
    for (const CustomEndpoint& e : c.customEndpoints) {
        QJsonArray models;
        for (const QString& m : e.models) {
            // catalog.c fill_model: contextWindow defaults to 128000, maxTokens to min(window, 32000)
            QJsonObject model{{"id", m}};
            if (e.contextWindow > 0) model.insert(QStringLiteral("contextWindow"), e.contextWindow);
            if (e.maxTokens > 0) model.insert(QStringLiteral("maxTokens"), e.maxTokens);
            models.append(model);
        }
        QJsonObject p{{"baseUrl", e.baseUrl},
                      {"api", e.api.isEmpty() ? QStringLiteral("openai-completions") : e.api},
                      {"apiKey", e.apiKey.isEmpty() ? QStringLiteral("rikugan-no-key") : e.apiKey},
                      {"models", models}};
        providers.insert(e.id, p);
    }
    writeFileAtomic(path, toYaml(QJsonObject{{"providers", providers}}), 0600);
}

QString AgentHome::serviceProvider() { return QStringLiteral("rikugan-service"); }
QString AgentHome::serviceModel() { return serviceProvider() + QStringLiteral("/settings"); }

namespace {

// Every built-in skill slug of this build: skills/<slug>/<rest> among the embedded files.
QSet<QString> embeddedSkillSlugs() {
    QSet<QString> slugs;
    for (const EmbeddedFile& f : embeddedFiles()) {
        const QString p = QString::fromUtf8(f.path.data(), qsizetype(f.path.size()));
        if (p.startsWith(QLatin1String("skills/"))) slugs.insert(p.section(QLatin1Char('/'), 1, 1));
    }
    return slugs;
}

// What a written copy's marker holds: this version and the skill's content, so an edited skill is written again
// within one version too.
QByteArray skillStamp(const QString& slug) {
    QCryptographicHash h(QCryptographicHash::Sha256);
    const QString prefix = QStringLiteral("skills/") + slug + QLatin1Char('/');
    for (const EmbeddedFile& f : embeddedFiles()) {
        const QString p = QString::fromUtf8(f.path.data(), qsizetype(f.path.size()));
        if (!p.startsWith(prefix)) continue;
        h.addData(p.toUtf8());
        h.addData(QByteArrayView(f.data.data(), qsizetype(f.data.size())));
    }
    return QByteArray(RIKUGAN_VERSION) + ':' + h.result().toHex().left(16);
}

// The built-in skills `wanted` into `root` (one folder each, marked as Rikugan's); a disabled one, and a marked
// folder of a skill this build no longer puts there, is removed. A folder without the marker is the user's: kept.
void syncSkillFolders(const QString& root, const QSet<QString>& wanted) {
    const QStringList disabled = RikuganConfig::instance().disabledSkills;
    for (const QString& slug : QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const QString dir = root + QLatin1Char('/') + slug;
        if (!wanted.contains(slug) && QFileInfo::exists(dir + QLatin1Char('/') + QLatin1String(kMarker)))
            QDir(dir).removeRecursively();  // renamed, dropped, or another host's
    }
    for (const QString& slug : wanted) {
        const QString dir = root + QLatin1Char('/') + slug;
        const QString marker = dir + QLatin1Char('/') + QLatin1String(kMarker);
        const bool exists = QFileInfo::exists(dir);
        if (exists && !QFileInfo::exists(marker)) continue;  // the user's own skill of that name
        if (disabled.contains(slug)) {
            if (exists) QDir(dir).removeRecursively();
            continue;
        }
        const QByteArray stamp = skillStamp(slug);
        if (exists && readFile(marker) == stamp) continue;
        QDir(dir).removeRecursively();
        const QString prefix = QStringLiteral("skills/") + slug + QLatin1Char('/');
        for (const EmbeddedFile& f : embeddedFiles()) {
            const QString p = QString::fromUtf8(f.path.data(), qsizetype(f.path.size()));
            if (!p.startsWith(prefix)) continue;
            writeFileAtomic(dir + QLatin1Char('/') + p.mid(prefix.size()), QByteArray(f.data.data(), qsizetype(f.data.size())));
        }
        writeFileAtomic(marker, stamp);
    }
}

}  // namespace

QString AgentHome::skillHost(const QString& slug) {
    const QString text = embeddedText(("skills/" + slug + "/SKILL.md").toStdString());
    if (!text.startsWith(QLatin1String("---"))) return {};
    const qsizetype end = text.indexOf(QLatin1String("\n---"), 3);
    for (const QString& line : text.mid(3, end < 0 ? -1 : end - 3).split(QLatin1Char('\n')))
        if (line.startsWith(QLatin1String("host:"))) return line.mid(5).trimmed();
    return {};
}

void AgentHome::syncSkills() {
    QSet<QString> shared;
    for (const QString& slug : embeddedSkillSlugs())
        if (skillHost(slug).isEmpty()) shared.insert(slug);
    syncSkillFolders(paths::omcAgentDir() + QStringLiteral("/skills"), shared);
}

QString AgentHome::hostSkillsDir(const QString& scratchDir) { return scratchDir + QStringLiteral("/.omc/skills"); }

void AgentHome::syncHostSkills(const QString& scratchDir, const QString& host) {
    QSet<QString> mine;
    for (const QString& slug : embeddedSkillSlugs())
        if (skillHost(slug) == host) mine.insert(slug);
    const QString root = hostSkillsDir(scratchDir);
    if (mine.isEmpty() && !QFileInfo::exists(root)) return;
    ensureDir(root);
    syncSkillFolders(root, mine);
}

}  // namespace rk
