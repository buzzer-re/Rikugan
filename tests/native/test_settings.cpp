// Settings dialog against the mock environment: provider → model choice, API keys in auth.json, custom
// connections (their one Model list filled from the server, their context window in models.yml), local model
// discovery applied without a restart, mcp.json and the host MCP server's address, and Settings on a fresh install
// with no credentials at all.
#ifndef _WIN32
#include <sys/stat.h>
#endif

#include <atomic>
#include <memory>

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QProcess>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtTest>

#include "TestEnv.h"
#include "common/config/Paths.h"
#include "common/config/RikuganConfig.h"
#include "common/omc/AgentHome.h"
#include "common/omc/ServiceSession.h"
#include "common/ui/settings/SettingsDialog.h"
#include "common/util/Env.h"
#include "common/util/Files.h"

namespace {

// A model server on this machine: GET <anything>/models lists `models` as OpenAI does; any other path answers {}.
class FakeModelServer : public QTcpServer {
public:
    explicit FakeModelServer(const QStringList& models) {
        QJsonArray data;
        for (const QString& m : models) data.append(QJsonObject{{"id", m}});
        list_ = QJsonDocument(QJsonObject{{"data", data}}).toJson(QJsonDocument::Compact);
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket* s = nextPendingConnection()) {
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
                connect(s, &QTcpSocket::readyRead, s, [this, s] {
                    const QByteArray got = s->property("got").toByteArray() + s->readAll();
                    s->setProperty("got", got);
                    if (!got.contains("\r\n\r\n")) return;
                    const QByteArray path = got.split(' ').value(1).split('?').first();
                    const QByteArray body = path.endsWith("/models") ? list_ : QByteArray("{}");
                    if (path.endsWith("/models")) ++listed;
                    s->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " +
                             QByteArray::number(body.size()) + "\r\n\r\n" + body);
                    s->disconnectFromHost();
                });
            }
        });
        listen(QHostAddress::LocalHost, 0);
    }
    QString base() const { return QStringLiteral("http://127.0.0.1:%1/v1").arg(serverPort()); }
    int listed = 0;  // model list requests answered

private:
    QByteArray list_;
};

}  // namespace

class SettingsTest : public QObject {
    Q_OBJECT

    static QString agentFile(const char* name) { return rk::paths::omcAgentDir() + QLatin1Char('/') + QLatin1String(name); }

    static void clickOk(rk::SettingsDialog& dlg) {
        auto* box = dlg.findChild<QDialogButtonBox*>();
        QVERIFY(box);
        box->button(QDialogButtonBox::Ok)->click();
    }

    // Selects provider `id` the way a click does (activated, not just currentIndex).
    static bool pickProvider(QComboBox* providers, const QString& id) {
        if (!rktest::waitFor([&] { return providers->findData(id) >= 0; }, 30000)) return false;
        const int idx = providers->findData(id);
        providers->setCurrentIndex(idx);
        Q_EMIT providers->activated(idx);
        return true;
    }

    // The provider settings in effect, as Settings' OK applies them, waiting for omc's reload
    static bool applyNow() {
        auto done = std::make_shared<std::atomic<bool>>(false);
        rk::AgentHome::applyProviderSettings([done] { *done = true; });
        return rktest::waitFor([&] { return done->load(); }, 30000);
    }

private Q_SLOTS:
    // The bug a fresh install hit: Settings could not list models or providers, so there was no way to log in.
    // The child inherits this process's environment, which main.cpp already stripped of provider keys.
    void freshInstallListsProviders() {
        QProcess child;
        child.setProcessChannelMode(QProcess::MergedChannels);
        child.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--fresh-settings-probe")});
        QVERIFY(child.waitForFinished(60000));
        const QByteArray out = child.readAll();
        QVERIFY2(child.exitStatus() == QProcess::NormalExit && child.exitCode() == 0, out.constData());
    }

    void providerPicksItsModel() {
        const rk::RikuganConfig original = rk::RikuganConfig::instance();
        {
            rk::SettingsDialog dlg;
            auto* providers = dlg.findChild<QComboBox*>(QStringLiteral("providerCombo"));
            auto* model = dlg.findChild<QComboBox*>(QStringLiteral("modelCombo"));
            QVERIFY(providers && model);
            // the configured model's provider and model are selected, once the models came (get_available_models)
            QVERIFY(rktest::waitFor([&] { return model->count() > 0; }, 30000));
            QCOMPARE(providers->currentData().toString(), QStringLiteral("mock"));
            QCOMPARE(model->currentText(), QStringLiteral("mock-1"));
            // another provider offers its own models, and its first one becomes the choice
            QVERIFY(pickProvider(providers, QStringLiteral("modemock")));
            QCOMPARE(model->count(), 1);
            QCOMPARE(model->currentText(), QStringLiteral("m1"));
            clickOk(dlg);
        }
        QCOMPARE(rk::RikuganConfig::instance().model, QStringLiteral("modemock/m1"));
        rk::RikuganConfig::instance() = original;
        QVERIFY(original.save());
    }

    // The verifier may run on any provider's model, not only the chat's provider; empty means the chat's model.
    void verifierModelAndSwitch() {
        const rk::RikuganConfig original = rk::RikuganConfig::instance();
        {
            rk::SettingsDialog dlg;
            auto* verifier = dlg.findChild<QComboBox*>(QStringLiteral("verifierModelCombo"));
            auto* verify = dlg.findChild<QCheckBox*>(QStringLiteral("verifyFindings"));
            QVERIFY(verifier && verify);
            QVERIFY(verify->isChecked());
            auto* suggest = dlg.findChild<QCheckBox*>(QStringLiteral("suggestNext"));
            QVERIFY(suggest && suggest->isChecked());
            suggest->setChecked(false);
            QVERIFY(rktest::waitFor([&] { return verifier->findData(QStringLiteral("modemock/m1")) >= 0; }, 30000));
            QVERIFY(verifier->findData(QStringLiteral("mock/mock-1")) >= 0);
            QCOMPARE(verifier->currentData().toString(), QString());  // same as the chat
            verifier->setCurrentIndex(verifier->findData(QStringLiteral("modemock/m1")));
            verify->setChecked(false);
            clickOk(dlg);
        }
        QCOMPARE(rk::RikuganConfig::instance().verifierModel, QStringLiteral("modemock/m1"));
        QCOMPARE(rk::RikuganConfig::load().verifierModel, QStringLiteral("modemock/m1"));
        QVERIFY(!rk::RikuganConfig::load().verifyFindings);
        QVERIFY(!rk::RikuganConfig::load().suggestNextMessage);
        {
            // the choice survives the model list arriving (the combo is refilled then)
            rk::SettingsDialog dlg;
            auto* verifier = dlg.findChild<QComboBox*>(QStringLiteral("verifierModelCombo"));
            QVERIFY(rktest::waitFor([&] { return verifier->count() > 2; }, 30000));
            QCOMPARE(verifier->currentData().toString(), QStringLiteral("modemock/m1"));
            verifier->setCurrentIndex(0);
            clickOk(dlg);
        }
        QCOMPARE(rk::RikuganConfig::instance().verifierModel, QString());
        rk::RikuganConfig::instance() = original;
        QVERIFY(original.save());
    }

    void apiKeyWritesAuthJson() {
        const QString path = agentFile("auth.json");
        QVERIFY(rk::writeFileAtomic(path, R"({"other":{"type":"api_key","key":"K1"}})", 0644));
        {
            rk::SettingsDialog dlg;
            auto* providers = dlg.findChild<QComboBox*>(QStringLiteral("providerCombo"));
            auto* key = dlg.findChild<QLineEdit*>(QStringLiteral("apiKeyEdit"));
            auto* save = dlg.findChild<QPushButton*>(QStringLiteral("saveApiKeyButton"));
            auto* account = dlg.findChild<QLabel*>(QStringLiteral("accountStatus"));
            QVERIFY(providers && key && save && account);
            QVERIFY(pickProvider(providers, QStringLiteral("anthropic")));
            QCOMPARE(account->text(), QStringLiteral("Not set up"));
            key->setText(QStringLiteral("sk-test"));
            save->click();
            QVERIFY(key->text().isEmpty());
            QCOMPARE(account->text(), QStringLiteral("API key saved"));
            // the provider's models are offered once omc has the key
            auto* model = dlg.findChild<QComboBox*>(QStringLiteral("modelCombo"));
            QVERIFY(rktest::waitFor([&] { return model->count() > 0; }, 15000));
        }
        bool ok = false;
        const QJsonObject auth = rk::readJsonObject(path, &ok);
        QVERIFY(ok);
        QCOMPARE(auth.value("anthropic").toObject(), (QJsonObject{{"type", "api_key"}, {"key", "sk-test"}}));
        QCOMPARE(auth.value("other").toObject().value("key").toString(), QStringLiteral("K1"));
#ifndef _WIN32  // Windows: the profile directory's ACL, not a mode, keeps auth.json private
        struct stat st {};
        QCOMPARE(::stat(QFile::encodeName(path).constData(), &st), 0);
        QCOMPARE(int(st.st_mode & 0777), 0600);
#endif

        QFile::remove(path);
        rk::ServiceSession::reloadCredentials();
    }

    // One Model list per connection: a new connection asks its server for its models, which fill the list, and a
    // name typed there is saved with them.
    void customConnectionRoundTrip() {
        const rk::RikuganConfig original = rk::RikuganConfig::instance();
        const auto restore = qScopeGuard([&] {
            rk::RikuganConfig::instance() = original;
            QVERIFY(original.save());
            QVERIFY(applyNow());
        });
        const int n = int(original.customEndpoints.size());  // the endpoints tests/native/main.cpp registered
        FakeModelServer server({"small", "big"});
        QVERIFY(server.isListening());
        {
            rk::SettingsDialog dlg;
            auto* providers = dlg.findChild<QComboBox*>(QStringLiteral("providerCombo"));
            auto* add = dlg.findChild<QPushButton*>(QStringLiteral("addConnectionButton"));
            QVERIFY(providers && add);
            QVERIFY(!dlg.findChild<QLineEdit*>(QStringLiteral("connectionModelsEdit")));  // the Model list is the only one
            add->click();
            auto* conn = dlg.findChild<QDialog*>(QStringLiteral("addConnectionDialog"));
            QVERIFY(conn);
            conn->findChild<QLineEdit*>(QStringLiteral("connectionNameEdit"))->setText(QStringLiteral("mylocal"));
            conn->findChild<QLineEdit*>(QStringLiteral("connectionUrlEdit"))->setText(server.base());
            conn->findChild<QComboBox*>(QStringLiteral("connectionApiCombo"))->setCurrentText(QStringLiteral("anthropic-messages"));
            conn->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
            QCOMPARE(providers->currentData().toString(), QStringLiteral("mylocal"));
            auto* model = dlg.findChild<QComboBox*>(QStringLiteral("modelCombo"));
            QVERIFY(model && model->isEditable());
            QVERIFY2(rktest::waitFor([&] { return model->count() == 2; }, 20000),
                     qPrintable(dlg.findChild<QLabel*>(QStringLiteral("testConnectionResult"))->text()));
            QCOMPARE(server.listed, 1);
            QCOMPARE(model->itemText(0), QStringLiteral("small"));
            QTest::keyClicks(dlg.findChild<QLineEdit*>(QStringLiteral("apiKeyEdit")), QStringLiteral("LOCAL_KEY"));
            auto* context = dlg.findChild<QComboBox*>(QStringLiteral("connectionContextCombo"));
            auto* maxTokens = dlg.findChild<QSpinBox*>(QStringLiteral("connectionMaxTokensSpin"));
            QVERIFY(context && context->isEditable() && maxTokens);
            QCOMPARE(context->currentData().toInt(), 0);  // omc's default until set
            QVERIFY(context->findText(QStringLiteral("1M")) > 0);
            // a size typed with a suffix, shown in tokens once the field is left
            context->lineEdit()->clear();
            QTest::keyClicks(context->lineEdit(), QStringLiteral("250k"));
            QTest::keyClick(context->lineEdit(), Qt::Key_Return);
            QCOMPARE(context->currentText(), QStringLiteral("250000"));
            maxTokens->setValue(16000);
            QTest::keyClicks(dlg.findChild<QLineEdit*>(QStringLiteral("connectionCaEdit")), QStringLiteral("~/certs/inference.pem"));
            // a model the server does not list, typed by hand
            model->lineEdit()->clear();
            QTest::keyClicks(model->lineEdit(), QStringLiteral("typed-one"));
            QSignalSpy changed(&dlg, &rk::SettingsDialog::settingsChanged);
            clickOk(dlg);
            QCOMPARE(changed.count(), 1);
            QCOMPARE(dlg.result(), int(QDialog::Accepted));
        }

        const rk::RikuganConfig loaded = rk::RikuganConfig::load();
        QCOMPARE(int(loaded.customEndpoints.size()), n + 1);
        const rk::CustomEndpoint& e = loaded.customEndpoints[n];
        QCOMPARE(e.id, QStringLiteral("mylocal"));
        QCOMPARE(e.baseUrl, server.base());
        QCOMPARE(e.api, QStringLiteral("anthropic-messages"));
        QCOMPARE(e.apiKey, QStringLiteral("LOCAL_KEY"));
        QCOMPARE(e.models, (QStringList{"typed-one", "small", "big"}));
        QCOMPARE(e.contextWindow, 250000);
        QCOMPARE(e.maxTokens, 16000);
        QCOMPARE(e.caFile, QStringLiteral("~/certs/inference.pem"));
        QVERIFY(!e.ignoreCertificate);
        QCOMPARE(loaded.customEndpoints[0].id, QStringLiteral("mock"));
        QCOMPARE(loaded.model, QStringLiteral("mylocal/typed-one"));

        const QString yml = QString::fromUtf8(rk::readFile(agentFile("models.yml")));
        QVERIFY2(yml.contains("mylocal:") && yml.contains(server.base()) && yml.contains("anthropic-messages") &&
                     yml.contains("LOCAL_KEY") && yml.contains("typed-one") && yml.contains("small") && yml.contains("big") &&
                     yml.contains("mock:"),
                 qPrintable(yml));
        // on each of the connection's models, and only there
        QCOMPARE(yml.count(QStringLiteral("contextWindow: 250000")), 3);
        QCOMPARE(yml.count(QStringLiteral("maxTokens: 16000")), 3);
        QCOMPARE(yml.count(QStringLiteral("contextWindow:")), 3);

        // reopening shows what was saved, without asking the server again; Ignore certificate is saved too
        {
            rk::SettingsDialog dlg;
            auto* providers = dlg.findChild<QComboBox*>(QStringLiteral("providerCombo"));
            QCOMPARE(providers->currentData().toString(), QStringLiteral("mylocal"));
            auto* model = dlg.findChild<QComboBox*>(QStringLiteral("modelCombo"));
            QCOMPARE(model->count(), 3);
            QCOMPARE(model->currentText(), QStringLiteral("typed-one"));
            auto* context = dlg.findChild<QComboBox*>(QStringLiteral("connectionContextCombo"));
            QCOMPARE(context->currentText(), QStringLiteral("250000"));
            // text that names no size goes back to the saved one; then a preset
            context->lineEdit()->clear();
            QTest::keyClicks(context->lineEdit(), QStringLiteral("lots"));
            QTest::keyClick(context->lineEdit(), Qt::Key_Return);
            QCOMPARE(context->currentText(), QStringLiteral("250000"));
            context->setCurrentIndex(context->findText(QStringLiteral("1M")));
            QCOMPARE(dlg.findChild<QSpinBox*>(QStringLiteral("connectionMaxTokensSpin"))->value(), 16000);
            auto* ca = dlg.findChild<QLineEdit*>(QStringLiteral("connectionCaEdit"));
            QCOMPARE(ca->text(), QStringLiteral("~/certs/inference.pem"));
            auto* ignore = dlg.findChild<QCheckBox*>(QStringLiteral("connectionIgnoreCertificate"));
            QVERIFY(ignore && !ignore->isChecked() && ca->isEnabled());
            ignore->click();
            QVERIFY(!ca->isEnabled());
            clickOk(dlg);
            QCOMPARE(dlg.result(), int(QDialog::Accepted));
        }
        QCOMPARE(server.listed, 1);
        QVERIFY(rk::RikuganConfig::load().customEndpoints[n].ignoreCertificate);
        QCOMPARE(rk::RikuganConfig::load().customEndpoints[n].contextWindow, 1000000);
    }

    // Discovery of local model servers takes effect when Settings is saved: an LM Studio server's model is offered at
    // once, and leaves the list when discovery is turned off.
    void localDiscoveryAppliesWithoutRestart() {
        const rk::RikuganConfig original = rk::RikuganConfig::instance();
        FakeModelServer lmStudio({"local-coder"});
        QVERIFY(lmStudio.isListening());
        rk::setEnv("LM_STUDIO_BASE_URL", lmStudio.base());
        rk::setEnv("OLLAMA_BASE_URL", QStringLiteral("http://127.0.0.1:9"));  // nothing listens: no real server is probed
        rk::setEnv("LLAMA_CPP_BASE_URL", QStringLiteral("http://127.0.0.1:9"));
        const auto restore = qScopeGuard([&] {
            rk::RikuganConfig::instance() = original;
            QVERIFY(original.save());
            QVERIFY(applyNow());
            for (const char* v : {"LM_STUDIO_BASE_URL", "OLLAMA_BASE_URL", "LLAMA_CPP_BASE_URL"}) rk::unsetEnv(v);
        });
        QVERIFY(!original.discoverLocalModels);
        // once the dialog has the model list (the verifier list fills from it): lm-studio's models, or why there are none
        auto offered = [](rk::SettingsDialog& dlg) -> QString {
            auto* verifier = dlg.findChild<QComboBox*>(QStringLiteral("verifierModelCombo"));
            if (!rktest::waitFor([&] { return verifier->findData(QStringLiteral("mock/mock-1")) >= 0; }, 30000))
                return QStringLiteral("no model list");
            auto* providers = dlg.findChild<QComboBox*>(QStringLiteral("providerCombo"));
            if (providers->findData(QStringLiteral("lm-studio")) < 0) return QStringLiteral("no lm-studio provider");
            if (!pickProvider(providers, QStringLiteral("lm-studio"))) return QStringLiteral("cannot pick lm-studio");
            auto* model = dlg.findChild<QComboBox*>(QStringLiteral("modelCombo"));
            QStringList ids;
            for (int i = 0; i < model->count(); ++i) ids << model->itemText(i);
            return QStringLiteral("lm-studio: ") + ids.join(QLatin1Char(','));
        };
        auto setDiscovery = [](bool on) {
            rk::SettingsDialog dlg;
            auto* discover = dlg.findChild<QCheckBox*>(QStringLiteral("discoverLocalModels"));
            if (!discover) return false;
            discover->setChecked(on);
            clickOk(dlg);
            return dlg.result() == int(QDialog::Accepted);
        };
        {
            rk::SettingsDialog dlg;
            const QString o = offered(dlg);  // lm-studio may be listed (it takes a key), without models
            QVERIFY2(!o.contains(QLatin1String("local-coder")) && o != QLatin1String("no model list"), qPrintable(o));
        }
        QVERIFY(setDiscovery(true));
        QVERIFY(rktest::waitFor([&] { return lmStudio.listed > 0; }, 20000));  // probed now, not at the next start
        QVERIFY(applyNow());  // the reload Settings started has finished
        {
            rk::SettingsDialog dlg;
            QCOMPARE(offered(dlg), QStringLiteral("lm-studio: local-coder"));
        }
        QVERIFY(setDiscovery(false));
        QVERIFY(applyNow());
        {
            rk::SettingsDialog dlg;
            const QString o = offered(dlg);
            QVERIFY2(!o.contains(QLatin1String("local-coder")) && o != QLatin1String("no model list"), qPrintable(o));
        }
    }

    // Extended context is on by default: omc's config.yml says so from the start, so a model with a long-context tier
    // gets its largest window; Settings turns it off and on without a restart. claude-haiku-5-5 has 100K standard and
    // 1M extended; a placeholder key makes it listed (nothing is sent to the provider).
    void extendedContextAppliesWithoutRestart() {
        const rk::RikuganConfig original = rk::RikuganConfig::instance();
        QVERIFY(original.extendedContext);
        QVERIFY2(rk::readFile(agentFile("config.yml")).contains("extendedContext: true"), rk::readFile(agentFile("config.yml")).constData());
        rk::setEnv("ANTHROPIC_API_KEY", QStringLiteral("rk-test-placeholder"));
        const auto restore = qScopeGuard([&] {
            rk::RikuganConfig::instance() = original;
            QVERIFY(original.save());
            QVERIFY(applyNow());
            rk::unsetEnv("ANTHROPIC_API_KEY");
        });
        // the window omc gives the model now (0 when it is not listed)
        auto window = [] {
            auto out = std::make_shared<std::atomic<qint64>>(-1);
            rk::ServiceSession::get()->post([out](rk::OmcSession& s) {
                const QJsonObject r = s.request(QJsonObject{{"type", "get_available_models"}});
                qint64 w = 0;
                for (const QJsonValue& v : r.value(QStringLiteral("data")).toObject().value(QStringLiteral("models")).toArray()) {
                    const QJsonObject m = v.toObject();
                    if (m.value(QStringLiteral("provider")).toString() == QLatin1String("anthropic") &&
                        m.value(QStringLiteral("id")).toString() == QLatin1String("claude-haiku-5-5"))
                        w = qint64(m.value(QStringLiteral("contextWindow")).toDouble());
                }
                *out = w;
            });
            rktest::waitFor([&] { return out->load() >= 0; }, 30000);
            return out->load();
        };
        auto setExtended = [](bool on) {
            rk::SettingsDialog dlg;
            auto* box = dlg.findChild<QCheckBox*>(QStringLiteral("extendedContext"));
            if (!box) return false;
            box->setChecked(on);
            clickOk(dlg);
            return dlg.result() == int(QDialog::Accepted);
        };
        QCOMPARE(window(), qint64(1000000));
        QVERIFY(setExtended(false));
        QVERIFY(applyNow());
        QVERIFY2(rktest::waitFor([&] { return window() == 100000; }, 20000), qPrintable(QString::number(window())));
        QVERIFY(setExtended(true));
        QVERIFY(applyNow());
        QVERIFY2(rktest::waitFor([&] { return window() == 1000000; }, 20000), qPrintable(QString::number(window())));
    }

    // Binary Ninja's MCP server address ("binja_mcp_url"): empty means Binary Ninja's own settings decide.
    void hostMcpUrlRoundTrip() {
        const rk::RikuganConfig original = rk::RikuganConfig::instance();
        QVERIFY(original.hostMcpUrl.isEmpty());
        {
            rk::SettingsDialog dlg;
            auto* url = dlg.findChild<QLineEdit*>(QStringLiteral("hostMcpUrlEdit"));
            QVERIFY(url);
            QVERIFY(url->text().isEmpty());
            url->setText(QStringLiteral(" http://127.0.0.1:5555/mcp "));
            clickOk(dlg);
            QCOMPARE(dlg.result(), int(QDialog::Accepted));
        }
        QCOMPARE(rk::RikuganConfig::load().hostMcpUrl, QStringLiteral("http://127.0.0.1:5555/mcp"));
        QVERIFY(QString::fromUtf8(rk::readFile(rk::paths::configFile())).contains(QStringLiteral("\"binja_mcp_url\"")));
        {
            rk::SettingsDialog dlg;
            QCOMPARE(dlg.findChild<QLineEdit*>(QStringLiteral("hostMcpUrlEdit"))->text(), QStringLiteral("http://127.0.0.1:5555/mcp"));
        }
        rk::RikuganConfig::instance() = original;
        QVERIFY(original.save());
        QCOMPARE(rk::RikuganConfig::load().hostMcpUrl, QString());
    }

    void mcpUnknownKeysSurvive() {
        const QString path = agentFile("mcp.json");
        const QJsonObject fixture{
            {"$schema", "custom-schema"},
            {"futureTopLevel", QJsonObject{{"a", 1}}},
            {"mcpServers",
             QJsonObject{{"srv", QJsonObject{{"command", "echo"},
                                             {"args", QJsonArray{"hi"}},
                                             {"customField", 42},
                                             {"env", QJsonObject{{"X", "1"}}}}},
                         {"web", QJsonObject{{"type", "http"},
                                             {"url", "https://example.com/mcp"},
                                             {"headers", QJsonObject{{"H", "v"}}},
                                             {"auth", QJsonObject{{"k", "v"}}}}}}}};
        QVERIFY(rk::writeFileAtomic(path, QJsonDocument(fixture).toJson()));
        {
            rk::SettingsDialog dlg;
            auto* list = dlg.findChild<QListWidget*>(QStringLiteral("mcpServers"));
            QVERIFY(list);
            QCOMPARE(list->count(), 2);
            QListWidgetItem* srv = list->item(0);
            QVERIFY(srv->text().startsWith("srv"));
            QCOMPARE(srv->checkState(), Qt::Checked);
            srv->setCheckState(Qt::Unchecked);
            clickOk(dlg);
        }
        bool ok = false;
        const QJsonObject o = rk::readJsonObject(path, &ok);
        QVERIFY(ok);
        QCOMPARE(o.value("$schema").toString(), QStringLiteral("custom-schema"));
        QCOMPARE(o.value("futureTopLevel").toObject().value("a").toInt(), 1);
        const QJsonObject servers = o.value("mcpServers").toObject();
        const QJsonObject srv = servers.value("srv").toObject();
        QCOMPARE(srv.value("customField").toInt(), 42);
        QCOMPARE(srv.value("enabled").toBool(true), false);
        QCOMPARE(srv.value("command").toString(), QStringLiteral("echo"));
        QCOMPARE(srv.value("env").toObject().value("X").toString(), QStringLiteral("1"));
        const QJsonObject web = servers.value("web").toObject();
        QCOMPARE(web.value("auth").toObject().value("k").toString(), QStringLiteral("v"));
        QVERIFY(!web.contains("enabled"));
        QFile::remove(path);
    }
};

RK_TEST(SettingsTest)
#include "test_settings.moc"
