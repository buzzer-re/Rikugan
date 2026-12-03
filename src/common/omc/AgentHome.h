#pragma once
// Rikugan's own omc configuration (~/.rikugan/omc), prepared once per process before any omc call.
#include <functional>

#include <QString>

namespace rk {

class AgentHome {
public:
    // Host main thread, at plugin init, before the first omc_session_new: environment, managed config.yml,
    // models.yml, the trimmed project prompt, built-in skills.
    static void prepare();
    // Rewrites omc/agent/models.yml: the service session's placeholder provider and the config's custom endpoints.
    static void writeModelsYaml();
    // The config's provider settings, in effect from the next request without a restart: models.yml (re-read by
    // omc, removed models retire), the connections' certificates and the hosts whose certificate is ignored, and
    // local model discovery (probed now when on, its models retired when off). UI thread; the reload runs on a
    // thread of its own (the probes take a moment) and `done` follows on the UI thread.
    static void applyProviderSettings(std::function<void()> done = {});
    // The model the service session opens with. Settings must work before any login or key exists, and omc refuses
    // to open a session without a model; this one is never prompted and never offered as a choice.
    static QString serviceProvider();
    static QString serviceModel();
    // Re-syncs the built-in skills every host shares (omc/agent/skills) with config.disabledSkills.
    static void syncSkills();
    // A built-in skill made for one host ("host: ida" or "host: binja" in its frontmatter): empty for a shared one.
    static QString skillHost(const QString& slug);
    // `host`'s own built-in skills, in a database's scratch directory (where omc finds .omc/skills from its session
    // cwd): only that host's chats see them. Also re-syncs them with config.disabledSkills.
    static void syncHostSkills(const QString& scratchDir, const QString& host);
    static QString hostSkillsDir(const QString& scratchDir);
    // Standalone omc's agent dir as it was before prepare() redirected omc (for AuthSync).
    static QString standaloneAgentDir();
};

}  // namespace rk
