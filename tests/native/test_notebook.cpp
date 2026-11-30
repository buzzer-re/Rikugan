// The findings notebook: what record_finding keeps (ids, repeats merged, the file across restarts) and the verifier
// that checks each new finding with a read-only agent of its own.
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

#include "FakeHost.h"
#include "ScriptedMock.h"
#include "TestEnv.h"
#include "common/agent/ChatContext.h"
#include "common/agent/ChatTools.h"
#include "common/agent/ChatSession.h"
#include "common/agent/DbContext.h"
#include "common/agent/Notebook.h"
#include "common/config/RikuganConfig.h"
#include "common/tools/ToolDispatcher.h"
#include "common/ui/transcript/TranscriptModel.h"

namespace {

class NotebookHost : public rktest::FakeHost {
public:
    QString databaseInstanceId() override { return QStringLiteral("notebook-db"); }
};

rk::NotebookFinding finding(const QString& summary, std::optional<uint64_t> address, const QString& category = QStringLiteral("general")) {
    rk::NotebookFinding f;
    f.summary = summary;
    f.address = address;
    f.category = category;
    return f;
}

}  // namespace

class NotebookTest : public QObject {
    Q_OBJECT

    QTemporaryDir dir;
    rktest::ScriptedMock mock;
    std::shared_ptr<rk::DbContext> db;
    NotebookHost* host = nullptr;
    rk::ChatContext chat;
    QString savedVerifierModel;
    bool savedVerify = true;

    QString run(const QString& tool, const QJsonObject& args) {
        return rk::ToolDispatcher::runDirect(*db->host, db->registry, &chat, tool, args);
    }

    // Records a finding through the tool and returns its id.
    QString record(const QJsonObject& args) {
        const QString reply = run(QStringLiteral("record_finding"), args);
        const QList<rk::NotebookFinding> all = db->notebook->list();
        if (all.isEmpty()) qFatal("record_finding recorded nothing: %s", qPrintable(reply));
        return all.first().id;
    }

    bool settles(const QString& id) {
        return rktest::waitFor([&] {
            const auto f = db->notebook->get(id);
            return f && f->status != QLatin1String("verifying") && (f->verifiedAt || !f->verdictReason.isEmpty());
        }, 60000);
    }

private Q_SLOTS:
    void initTestCase() {
        QVERIFY(dir.isValid());
        QVERIFY(mock.start(dir.path()));
        rk::RikuganConfig& cfg = rk::RikuganConfig::instance();
        savedVerifierModel = cfg.verifierModel;
        savedVerify = cfg.verifyFindings;
        // the chat's model stays omc's mock: the verifier runs on its own model
        cfg.verifierModel = QString::fromLatin1(rktest::ScriptedMock::kModel);
        auto h = std::make_unique<NotebookHost>();
        h->dbPath = dir.filePath(QStringLiteral("sample.bndb"));
        host = h.get();
        db = rk::DbContext::create(std::move(h));
        chat.chatId = QStringLiteral("chat-1");
        chat.dbId = db->dbId;
        chat.db = db;
        chat.host = db->host.get();
        chat.registry = &db->registry;
        chat.cache = &db->cache;
    }

    void cleanupTestCase() {
        db->stopBackgroundWork();
        rk::RikuganConfig::instance().verifierModel = savedVerifierModel;
        rk::RikuganConfig::instance().verifyFindings = savedVerify;
        mock.stop();
    }

    void repeatsMergeAndIdsSurviveARestart() {
        const QString path = dir.filePath(QStringLiteral("restart.json"));
        {
            rk::Notebook nb(path);
            bool merged = true;
            const rk::NotebookFinding a = nb.record(finding(QStringLiteral("Decrypts the config with RC4"), 0x401000), &merged);
            QCOMPARE(a.id, QStringLiteral("F-1"));
            QVERIFY(!merged);
            nb.update(a.id, [](rk::NotebookFinding& f) {
                f.status = QStringLiteral("verified");
                f.verdictReason = QStringLiteral("seen");
            });
            // the same claim again, differently spaced and cased: the same finding, a draft again
            const rk::NotebookFinding again = nb.record(finding(QStringLiteral("decrypts  the config with rc4 "), 0x401000), &merged);
            QVERIFY(merged);
            QCOMPARE(again.id, a.id);
            QCOMPARE(again.status, QStringLiteral("draft"));
            QVERIFY(again.verdictReason.isEmpty());
            // another address, another category, or another claim: new findings
            QCOMPARE(nb.record(finding(QStringLiteral("Decrypts the config with RC4"), 0x402000), &merged).id, QStringLiteral("F-2"));
            QCOMPARE(nb.record(finding(QStringLiteral("Decrypts the config with RC4"), 0x401000, QStringLiteral("behavior"))).id,
                     QStringLiteral("F-3"));
            QCOMPARE(nb.record(finding(QStringLiteral("Builds the beacon URL"), 0x401000)).id, QStringLiteral("F-4"));
            QVERIFY(nb.remove(QStringLiteral("F-4")));
            nb.update(QStringLiteral("F-2"), [](rk::NotebookFinding& f) { f.status = QStringLiteral("verifying"); });
            QCOMPARE(nb.list().size(), 3);
        }
        rk::Notebook reopened(path);
        const QList<rk::NotebookFinding> all = reopened.list();
        QCOMPARE(all.size(), 3);
        QCOMPARE(all.first().id, QStringLiteral("F-3"));  // newest first
        QCOMPARE(*reopened.get(QStringLiteral("F-1"))->address, uint64_t(0x401000));
        // a check that was running when the host closed did not finish
        QCOMPARE(reopened.get(QStringLiteral("F-2"))->status, QStringLiteral("draft"));
        QCOMPARE(reopened.list(QStringLiteral("draft"), QStringLiteral("0x402000")).size(), 1);
        // a deleted id is never handed out again, so a finding cited in a chat keeps pointing at itself
        QCOMPARE(reopened.record(finding(QStringLiteral("Builds the beacon URL"), 0x401000)).id, QStringLiteral("F-5"));
    }

    void unreadableFileIsKeptAside() {
        const QString path = dir.filePath(QStringLiteral("bad.json"));
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("{\"findings\": [");
        f.close();
        rk::Notebook nb(path);
        QVERIFY(nb.list().isEmpty());
        QCOMPARE(QDir(dir.path()).entryList({QStringLiteral("bad.json.bad-*")}).size(), 1);
        nb.record(finding(QStringLiteral("fresh"), 0x10));
        QCOMPARE(rk::Notebook(path).list().size(), 1);
    }

    void toolsRecordListAndRetract() {
        rk::RikuganConfig::instance().verifyFindings = false;
        QVERIFY_THROWS_EXCEPTION(rk::ToolError, run(QStringLiteral("record_finding"), {{"summary", "  "}}));
        QVERIFY(db->notebook->list().isEmpty());
        const QString id = record({{"summary", "Checks the license key"}, {"address", "0x401000"}, {"category", "function_purpose"},
                                   {"function_name", "check_key"}, {"evidence", "cmp eax, 0x1337"}, {"confidence", 3}});
        const rk::NotebookFinding f = *db->notebook->get(id);
        QCOMPARE(*f.address, uint64_t(0x401000));
        QCOMPARE(f.functionName, QStringLiteral("check_key"));
        QCOMPARE(f.chatId, chat.chatId);
        QCOMPARE(f.confidence, 1.0);  // clamped
        QCOMPARE(f.status, QStringLiteral("draft"));
        QVERIFY(run(QStringLiteral("list_findings"), {{"query", "check_key"}}).contains(id));
        QVERIFY(!run(QStringLiteral("list_findings"), {{"status", "verified"}}).contains(id));

        QVERIFY_THROWS_EXCEPTION(rk::ToolError, run(QStringLiteral("update_finding"), {{"id", "F-999"}, {"retract", true}}));
        run(QStringLiteral("update_finding"), {{"id", id}, {"retract", true}, {"reason", "it checks the date"}});
        QCOMPARE(db->notebook->get(id)->status, QStringLiteral("rejected"));
        QVERIFY(run(QStringLiteral("list_findings"), {}).contains(QLatin1String("it checks the date")));
        // only the verifier gives verdicts
        QVERIFY_THROWS_EXCEPTION(rk::ToolError, run(QStringLiteral("submit_verdict"), {{"verdict", "verified"}, {"reason", "x"}}));
        QCOMPARE(db->notebook->get(id)->status, QStringLiteral("rejected"));
        QVERIFY(!rk::chatToolVisible(chat, QStringLiteral("submit_verdict")));
        QVERIFY(rk::chatToolVisible(chat, QStringLiteral("record_finding")));
    }

    // The verifier's agent may read the database, not change it or add findings; its verdict lands on the finding.
    void verifierRejectsWithoutChangingAnything() {
        rk::RikuganConfig::instance().verifyFindings = true;
        const qsizetype before = db->notebook->list().size();
        const QString id = record(
            {{"address", "0x401000"},
             {"summary", R"(calls:[["rename_function",{"address":"0x401000","new_name":"evil"}],)"
                         R"(["record_finding",{"summary":"planted"}],)"
                         R"(["submit_verdict",{"verdict":"rejected","reason":"0x401000 compares a date","confidence":0.9}]])"}});
        QVERIFY(settles(id));
        const rk::NotebookFinding f = *db->notebook->get(id);
        QCOMPARE(f.status, QStringLiteral("rejected"));
        QCOMPARE(f.verdictReason, QStringLiteral("0x401000 compares a date"));
        QCOMPARE(f.verdictModel, QString::fromLatin1(rktest::ScriptedMock::kModel));
        QCOMPARE(f.verdictConfidence, 0.9);
        QVERIFY(f.verifiedAt > 0);
        {
            std::lock_guard<std::mutex> g(host->mu);
            QCOMPARE(host->names.value(0x401000), QStringLiteral("sub_401000"));
        }
        QCOMPARE(db->notebook->list().size(), before + 1);
    }

    void verifierWithoutVerdictLeavesADraft() {
        rk::RikuganConfig::instance().verifyFindings = true;
        const QString id = record({{"address", "0x402000"}, {"summary", "say:I could not tell."}});
        QVERIFY(settles(id));
        const rk::NotebookFinding f = *db->notebook->get(id);
        QCOMPARE(f.status, QStringLiteral("draft"));
        QCOMPARE(f.verifiedAt, qint64(0));
        QVERIFY2(f.verdictReason.contains(QLatin1String("without a verdict")), qPrintable(f.verdictReason));
    }

    // With the setting off nothing is queued: a later finding that is checked finds the earlier one untouched.
    void verifyOffChecksNothing() {
        rk::RikuganConfig::instance().verifyFindings = false;
        const QString skipped = record({{"address", "0x403000"}, {"summary", "say:skipped"}});
        rk::RikuganConfig::instance().verifyFindings = true;
        const QString checked = record({{"address", "0x404000"}, {"summary", "say:checked"}});
        QVERIFY(settles(checked));
        const rk::NotebookFinding f = *db->notebook->get(skipped);
        QCOMPARE(f.status, QStringLiteral("draft"));
        QVERIFY(f.verdictReason.isEmpty());
    }

    // A chat's card shows the finding as the notebook has it now: the verdict arrives after the tool returned.
    void chatCardFollowsTheNotebook() {
        rk::RikuganConfig::instance().verifyFindings = false;
        rk::ChatSession session(db, db->chats->create());
        rk::ui::TranscriptModel model;
        model.bind(&session);
        bool merged = false;
        const rk::NotebookFinding f = db->notebook->record(finding(QStringLiteral("Parses the C2 reply"), 0x405000), &merged);
        QJsonObject event = f.toJson();
        event.insert(QStringLiteral("type"), QStringLiteral("rikugan_finding"));
        model.applyFrame(event);
        QCOMPARE(model.rowCount(), 1);
        db->notebook->update(f.id, [](rk::NotebookFinding& x) {
            x.status = QStringLiteral("verified");
            x.verdictReason = QStringLiteral("0x405010 parses it");
        });
        QVERIFY(rktest::waitFor([&] { return model.at(0).payload.value(QStringLiteral("status")).toString() == QLatin1String("verified"); }, 5000));
        QCOMPARE(model.at(0).payload.value(QStringLiteral("verdictReason")).toString(), QStringLiteral("0x405010 parses it"));
        QCOMPARE(model.rowCount(), 1);
    }
};
RK_TEST(NotebookTest)

#include "test_notebook.moc"
