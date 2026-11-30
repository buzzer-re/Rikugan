// Saved artifacts: what save_artifact stores (content, a file of the working directory, bytes of the database), what
// it refuses (a path out of the working directory, two sources, a short read, the size cap), the index across
// restarts, and read_artifact's pages.
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtTest>

#include "FakeHost.h"
#include "TestEnv.h"
#include "common/agent/ArtifactStore.h"
#include "common/agent/ChatContext.h"
#include "common/agent/ChatTools.h"
#include "common/agent/DbContext.h"
#include "common/tools/ToolDispatcher.h"
#include "common/ui/Syntax.h"
#include "common/util/Files.h"

namespace {

// Bytes i & 0xff at 0x1000 + i, up to 0x1000 + 256: a read past that comes back short, like a host's.
class BytesHost : public rktest::FakeHost {
public:
    QString databaseInstanceId() override { return QStringLiteral("artifacts-db"); }
    QByteArray readBytes(uint64_t ea, size_t n) override {
        QByteArray out;
        for (uint64_t a = ea; a < ea + n && a >= 0x1000 && a < 0x1100; ++a) out.append(char(a & 0xff));
        return out;
    }
};

QByteArray fileBytes(const QString& path) {
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

}  // namespace

class ArtifactsTest : public QObject {
    Q_OBJECT

    QTemporaryDir dir;
    std::shared_ptr<rk::DbContext> db;
    rk::ChatContext chat;

    QString run(const QString& tool, const QJsonObject& args) {
        return rk::ToolDispatcher::runDirect(*db->host, db->registry, &chat, tool, args);
    }

    rk::SavedArtifact newest() const { return db->artifactStore->list().first(); }

private Q_SLOTS:
    void initTestCase() {
        QVERIFY(dir.isValid());
        auto h = std::make_unique<BytesHost>();
        h->dbPath = dir.filePath(QStringLiteral("sample.bndb"));
        db = rk::DbContext::create(std::move(h));
        chat.chatId = QStringLiteral("chat-a");
        chat.dbId = db->dbId;
        chat.db = db;
        chat.host = db->host.get();
        chat.registry = &db->registry;
        chat.cache = &db->cache;
    }

    void contentIsStoredWithItsHash() {
        const QByteArray script = "import sys\nprint(sys.argv)\n";
        run(QStringLiteral("save_artifact"), {{"name", "decrypt.py"}, {"kind", "script"}, {"content", QString::fromUtf8(script)},
                                              {"finding_ids", QJsonArray{"F-1"}}, {"address", "0x401000"}});
        const rk::SavedArtifact a = newest();
        QCOMPARE(a.kind, QStringLiteral("script"));
        QCOMPARE(a.size, qint64(script.size()));
        QCOMPARE(a.sha256, QString::fromLatin1(QCryptographicHash::hash(script, QCryptographicHash::Sha256).toHex()));
        QCOMPARE(fileBytes(a.file), script);
        QCOMPARE(a.findingIds, QStringList{QStringLiteral("F-1")});
        QCOMPARE(*a.address, uint64_t(0x401000));
        QCOMPARE(a.chatId, chat.chatId);
        // the same name again: both kept
        run(QStringLiteral("save_artifact"), {{"name", "decrypt.py"}, {"content", "v2"}});
        QCOMPARE(newest().name, QStringLiteral("decrypt (2).py"));
        QVERIFY(newest().file != a.file);
        QCOMPARE(fileBytes(a.file), script);  // the first one is untouched
    }

    void fileMustBeInTheWorkingDirectory() {
        QVERIFY(rk::ensureDir(db->scratchDir()));
        QVERIFY(rk::writeFileAtomic(db->scratchDir() + QStringLiteral("/carved.bin"), QByteArray("\x00\x01\x02", 3)));
        run(QStringLiteral("save_artifact"), {{"name", "carved.bin"}, {"kind", "payload"}, {"from_file", "carved.bin"}});
        QCOMPARE(fileBytes(newest().file), QByteArray("\x00\x01\x02", 3));

        const QString outside = dir.filePath(QStringLiteral("secret.txt"));
        QVERIFY(rk::writeFileAtomic(outside, "secret"));
        const qsizetype before = db->artifactStore->list().size();
        // a relative escape, an absolute path, and a link inside that points out
        const QString escape = QDir(db->scratchDir()).relativeFilePath(outside);
        QVERIFY(escape.startsWith(QLatin1String("..")));
        QVERIFY_THROWS_EXCEPTION(rk::ToolError, run(QStringLiteral("save_artifact"), {{"name", "x"}, {"from_file", escape}}));
        QVERIFY_THROWS_EXCEPTION(rk::ToolError, run(QStringLiteral("save_artifact"), {{"name", "x"}, {"from_file", outside}}));
#ifndef _WIN32
        QVERIFY(QFile::link(outside, db->scratchDir() + QStringLiteral("/link.txt")));
        QVERIFY_THROWS_EXCEPTION(rk::ToolError, run(QStringLiteral("save_artifact"), {{"name", "x"}, {"from_file", "link.txt"}}));
#endif
        QCOMPARE(db->artifactStore->list().size(), before);
    }

    void bytesComeFromTheDatabase() {
        run(QStringLiteral("save_artifact"), {{"name", "blob.bin"}, {"kind", "payload"}, {"from_address", "0x1010"}, {"length", 4}});
        QCOMPARE(fileBytes(newest().file), QByteArray("\x10\x11\x12\x13", 4));
        QCOMPARE(*newest().address, uint64_t(0x1010));  // where it came from, when not given
        const qsizetype before = db->artifactStore->list().size();
        // past the end of what the database holds, no length, two sources, none
        QVERIFY_THROWS_EXCEPTION(rk::ToolError, run(QStringLiteral("save_artifact"), {{"name", "x"}, {"from_address", "0x10f0"}, {"length", 64}}));
        QVERIFY_THROWS_EXCEPTION(rk::ToolError, run(QStringLiteral("save_artifact"), {{"name", "x"}, {"from_address", "0x1000"}}));
        QVERIFY_THROWS_EXCEPTION(rk::ToolError, run(QStringLiteral("save_artifact"), {{"name", "x"}, {"content", "a"}, {"from_address", "0x1000"}, {"length", 1}}));
        QVERIFY_THROWS_EXCEPTION(rk::ToolError, run(QStringLiteral("save_artifact"), {{"name", "x"}}));
        QVERIFY_THROWS_EXCEPTION(rk::ToolError, run(QStringLiteral("save_artifact"), {{"name", "x"}, {"from_address", "0x1000"}, {"length", -1}}));
        QCOMPARE(db->artifactStore->list().size(), before);
    }

    void readPagesTextAndBytes() {
        QStringList lines;
        for (int i = 1; i <= 5; ++i) lines << QStringLiteral("line %1").arg(i);
        run(QStringLiteral("save_artifact"), {{"name", "notes.md"}, {"kind", "report"}, {"content", lines.join('\n')}});
        const QString text = run(QStringLiteral("read_artifact"), {{"id", newest().id}, {"offset", 1}, {"limit", 2}});
        QVERIFY2(text.contains(QLatin1String("2\tline 2")) && text.contains(QLatin1String("3\tline 3")), qPrintable(text));
        QVERIFY(!text.contains(QLatin1String("line 4")));
        QVERIFY(text.contains(QLatin1String("next: offset 3")));

        run(QStringLiteral("save_artifact"), {{"name", "page.bin"}, {"kind", "payload"}, {"from_address", "0x1000"}, {"length", 256}});
        const QString hex = run(QStringLiteral("read_artifact"), {{"id", newest().id}, {"offset", 16}});
        QVERIFY2(hex.contains(QLatin1String("00000010  10 11 12 13")), qPrintable(hex));
        QVERIFY(!hex.contains(QLatin1String("00000000  ")));
        QVERIFY_THROWS_EXCEPTION(rk::ToolError, run(QStringLiteral("read_artifact"), {{"id", "A-999"}}));
    }

    void indexSurvivesARestartAndStaysInside() {
        const QString d = dir.filePath(QStringLiteral("store"));
        QString error;
        QString firstFile;
        {
            rk::ArtifactStore s(d);
            rk::SavedArtifact a;
            a.name = QStringLiteral("one.txt");
            firstFile = s.save(a, "1", &error)->file;
            a.name = QStringLiteral("two.txt");
            const QString two = s.save(a, "2", &error)->id;
            QVERIFY(s.remove(two));
            QVERIFY(!QFileInfo::exists(d + QStringLiteral("/items/A-2-two.txt")));
            // the size cap
            QVERIFY(!s.save(a, QByteArray(rk::ArtifactStore::kMaxArtifact + 1, 'x'), &error));
            QVERIFY(!error.isEmpty());
        }
        {
            rk::ArtifactStore s(d);
            QCOMPARE(s.list().size(), 1);
            QCOMPARE(s.get(QStringLiteral("A-1"))->file, firstFile);
            rk::SavedArtifact a;
            a.name = QStringLiteral("three.txt");
            QCOMPARE(s.save(a, "3", &error)->id, QStringLiteral("A-3"));  // a deleted id is not reused
        }
        // an index naming a file outside items/ still points inside it
        bool ok = false;
        QJsonObject index = rk::readJsonObject(d + QStringLiteral("/index.json"), &ok);
        QVERIFY(ok);
        QJsonArray items = index.value(QStringLiteral("artifacts")).toArray();
        QJsonObject first = items.at(0).toObject();
        first.insert(QStringLiteral("file"), QStringLiteral("../../../etc/passwd"));
        items[0] = first;
        index.insert(QStringLiteral("artifacts"), items);
        QVERIFY(rk::writeFileAtomic(d + QStringLiteral("/index.json"), QJsonDocument(index).toJson()));
        rk::ArtifactStore s(d);
        QCOMPARE(QFileInfo(s.get(QStringLiteral("A-1"))->file).absolutePath(), QFileInfo(d + QStringLiteral("/items")).absoluteFilePath());
    }

    // YARA rules are coloured: keywords, $identifiers, hex strings, and a block comment across lines.
    void yaraRulesAreColoured() {
        using namespace rk::ui;
        QCOMPARE(languageForPath(QStringLiteral("loader.YAR")), kLanguageYara);
        auto kindAt = [](const QList<CodeSpan>& spans, int pos) {
            for (const CodeSpan& s : spans)
                if (pos >= s.start && pos < s.start + s.length) return s.kind;
            return QString();
        };
        int state = -1;
        const QString line = QStringLiteral("rule evil { strings: $a = { 6A 40 ?? } condition: $a and filesize < 10 }");
        const QList<CodeSpan> spans = scanLine(kLanguageYara, line, -1, &state);
        QCOMPARE(kindAt(spans, 0), QStringLiteral("keyword"));                            // rule
        QCOMPARE(kindAt(spans, int(line.indexOf("$a"))), QStringLiteral("meta"));         // $a
        QCOMPARE(kindAt(spans, int(line.indexOf("6A"))), QStringLiteral("string"));       // the hex string
        QCOMPARE(kindAt(spans, int(line.indexOf("condition"))), QStringLiteral("keyword"));
        QCOMPARE(kindAt(spans, int(line.indexOf("filesize"))), QStringLiteral("builtin"));
        QCOMPARE(state, -1);
        scanLine(kLanguageYara, QStringLiteral("/* a comment"), -1, &state);
        QVERIFY(state >= 0);
        const QList<CodeSpan> end = scanLine(kLanguageYara, QStringLiteral("still */ rule"), state, &state);
        QCOMPARE(kindAt(end, 0), QStringLiteral("comment"));
        QCOMPARE(kindAt(end, 9), QStringLiteral("keyword"));
        QCOMPARE(state, -1);
    }

    void verifierCannotSave() {
        rk::ChatContext verifier;
        verifier.verifyingFinding = QStringLiteral("F-1");
        QVERIFY(!rk::chatToolVisible(verifier, QStringLiteral("save_artifact")));
        QVERIFY(rk::chatToolVisible(verifier, QStringLiteral("read_artifact")));
        QVERIFY(rk::chatToolVisible(chat, QStringLiteral("save_artifact")));
    }
};
RK_TEST(ArtifactsTest)

#include "test_artifacts.moc"
