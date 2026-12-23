// Settings' "Test connection" for a custom connection against a local model server (HTTP and HTTPS with a
// self-signed certificate): the model list of each API kind with its key, and in plain words a refused key, a wrong
// base URL, nothing listening and an untrusted certificate, which the connection's own certificate or "Ignore
// certificate" fixes. Then the chat itself: prompts to the mock model through an HTTPS relay with that certificate
// follow the connection's certificate settings as soon as they are applied, without a restart.
#include <atomic>
#include <memory>

#include <QProcess>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QtTest>

#include "TestEnv.h"
#include "common/config/ConnectionTest.h"
#include "common/config/Paths.h"
#include "common/omc/AgentHome.h"
#include "common/omc/OmcSession.h"
#include "common/util/Files.h"

namespace {

// self-signed for IP 127.0.0.1, valid until 2126
const char kCert[] = R"(-----BEGIN CERTIFICATE-----
MIIBpDCCAUugAwIBAgIUOFEa8Acq9wecK/jr/auPWHGwBKYwCgYIKoZIzj0EAwIw
FDESMBAGA1UEAwwJMTI3LjAuMC4xMCAXDTI2MTEyNjE5MDUxNVoYDzIxMjYxMTAy
MTkwNTE1WjAUMRIwEAYDVQQDDAkxMjcuMC4wLjEwWTATBgcqhkjOPQIBBggqhkjO
PQMBBwNCAAQap4C4d26yrXmfFul451J3jGVvKpopYO3/1zX4xhQeaVgZ0JFORfrc
fa3Ztg8fxE6fjoZz/5CLKrDKhdZ3wLxlo3kwdzAdBgNVHQ4EFgQUCbwVKpief18m
m+P//Q+pXXP54dUwHwYDVR0jBBgwFoAUCbwVKpief18mm+P//Q+pXXP54dUwDwYD
VR0TAQH/BAUwAwEB/zAPBgNVHREECDAGhwR/AAABMBMGA1UdJQQMMAoGCCsGAQUF
BwMBMAoGCCqGSM49BAMCA0cAMEQCIEP7Qtioy6pzmSdB6WCmvB/AtfGA8IW2lFds
dfVn9IT1AiBlavE/75uAIIauV28uDat9Sjv55E3Zr5uriDhOGc+EqQ==
-----END CERTIFICATE-----
)";

const char kKey[] = R"(-----BEGIN PRIVATE KEY-----
MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQglWPWK4tI8iPSEsiX
A9mgi/rLVjYN7DK78TZSM3oqChGhRANCAAQap4C4d26yrXmfFul451J3jGVvKpop
YO3/1zX4xhQeaVgZ0JFORfrcfa3Ztg8fxE6fjoZz/5CLKrDKhdZ3wLxl
-----END PRIVATE KEY-----
)";

// The model lists of OpenAI-compatible servers (Bearer key), Anthropic (x-api-key plus anthropic-version) and
// Ollama (no key); everything else is 404. A third listener relays HTTPS to the mock model server (argv[3]). Prints
// its HTTP, HTTPS and relay ports.
const char kServer[] = R"PY(
import http.server, json, socket, ssl, sys, threading
cert, key, mock = sys.argv[1], sys.argv[2], int(sys.argv[3])
KEY = 'the-key'
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass
    def reply(self, status, obj):
        body = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)
    def do_GET(self):
        if self.path == '/ok/v1/models':
            if self.headers.get('Authorization') != 'Bearer ' + KEY:
                return self.reply(401, {'error': 'bad key'})
            return self.reply(200, {'data': [{'id': 'm1'}, {'id': 'm2'}]})
        if self.path == '/anthropic/v1/models':
            if self.headers.get('x-api-key') != KEY or not self.headers.get('anthropic-version'):
                return self.reply(401, {'error': 'bad key'})
            return self.reply(200, {'data': [{'id': 'claude-x'}]})
        if self.path == '/ollama/api/tags':
            return self.reply(200, {'models': [{'name': 'llama3'}]})
        self.reply(404, {'error': 'not found'})
class Quiet(http.server.ThreadingHTTPServer):
    def handle_error(self, *a):
        pass
plain = Quiet(('127.0.0.1', 0), H)
tls = Quiet(('127.0.0.1', 0), H)
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(cert, key)
tls.socket = ctx.wrap_socket(tls.socket, server_side=True)
threading.Thread(target=tls.serve_forever, daemon=True).start()
def pipe(a, b):
    try:
        while True:
            d = a.recv(65536)
            if not d:
                break
            b.sendall(d)
    except OSError:
        pass
    for s in (a, b):
        try:
            s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
def relay_one(c):
    try:
        c = ctx.wrap_socket(c, server_side=True)
        # Schannel may finish the handshake before checking trust. An untrusted connection closes either way
        # without sending HTTP; only a connection with application data may reach the mock.
        first = c.recv(65536)
    except OSError:
        first = b''
    if not first:
        c.close()
        print('closed before request', flush=True)
        return
    u = socket.create_connection(('127.0.0.1', mock))
    u.sendall(first)
    threading.Thread(target=pipe, args=(u, c), daemon=True).start()
    pipe(c, u)
relay = socket.socket()
relay.bind(('127.0.0.1', 0))
relay.listen(16)
def accept():
    while True:
        c, _ = relay.accept()
        threading.Thread(target=relay_one, args=(c,), daemon=True).start()
threading.Thread(target=accept, daemon=True).start()
print(plain.server_address[1], tls.server_address[1], relay.getsockname()[1], flush=True)
plain.serve_forever()
)PY";

class NoFrames : public rk::OmcListener {
public:
    void onFrame(std::string_view, const std::string&) override {}
    void onHostToolCall(const QJsonObject&) override {}
    void onHostToolCancel(const QString&) override {}
};

}  // namespace

class ConnectionTestTest : public QObject {
    Q_OBJECT

    QTemporaryDir dir_;
    QProcess server_;
    int http_ = 0, https_ = 0, relay_ = 0, closed_ = 0;

    // One prompt through the HTTPS relay, aborting as soon as the client closes without sending an HTTP request.
    QString chatThroughRelay() {
        server_.readAll();
        bool refused = false;
        rk::OmcOptions o;
        o.cwd = rk::paths::scratchDir("tls-test");
        o.model = QStringLiteral("tlsmock/mock-1");
        o.builtinTools = {"read"};
        o.noSession = true;
        auto s = rk::OmcSession::open(o, std::make_shared<NoFrames>());
        auto out = std::make_shared<rk::OmcSession::PromptOutcome>();
        auto done = std::make_shared<std::atomic<bool>>(false);
        s->post([out, done](rk::OmcSession& ss) {
            *out = ss.prompt(QStringLiteral("say:over tls"));
            *done = true;
        });
        rktest::waitFor([&] {
            while (server_.canReadLine())
                if (server_.readLine().trimmed() == "closed before request") refused = true;
            return done->load() || refused;
        }, 30000);
        const QString result = done->load() ? out->status + QStringLiteral(": ") + (out->lastText.isEmpty() ? out->error : out->lastText.trimmed())
                               : refused    ? QStringLiteral("TLS closed before request")
                                            : QStringLiteral("no answer");
        s->abort();
        rktest::waitFor([&] { return done->load(); }, 20000);
        s->closeAndWait(10000);
        return result;
    }

    // The config's provider settings in effect, as Settings' OK applies them
    static bool applyNow() {
        auto done = std::make_shared<std::atomic<bool>>(false);
        rk::AgentHome::applyProviderSettings([done] { *done = true; });
        return rktest::waitFor([&] { return done->load(); }, 30000);
    }

private Q_SLOTS:
    void initTestCase() {
        QVERIFY(dir_.isValid());
        QVERIFY(rk::writeFileAtomic(dir_.filePath("cert.pem"), kCert));
        QVERIFY(rk::writeFileAtomic(dir_.filePath("key.pem"), kKey));
        QVERIFY(rk::writeFileAtomic(dir_.filePath("server.py"), kServer));
        server_.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        server_.start(rktest::python(), {"-I", dir_.filePath("server.py"), dir_.filePath("cert.pem"), dir_.filePath("key.pem"),
                                         QString::number(rktest::env().port)});
        QVERIFY(server_.waitForStarted(10000));
        QVERIFY(server_.waitForReadyRead(60000));  // a Python start can take seconds on a busy CI runner
        const QList<QByteArray> ports = server_.readLine().trimmed().split(' ');
        QCOMPARE(ports.size(), 3);
        http_ = ports[0].toInt();
        https_ = ports[1].toInt();
        relay_ = ports[2].toInt();
        QTcpServer probe;  // a port nothing listens on
        QVERIFY(probe.listen(QHostAddress::LocalHost, 0));
        closed_ = probe.serverPort();
    }

    void cleanupTestCase() {
        server_.kill();
        server_.waitForFinished(5000);
    }

    void reportsWhatTheServerSays_data() {
        QTest::addColumn<QString>("api");
        QTest::addColumn<QString>("base");  // %1 HTTP port, %2 HTTPS port, %3 a port nothing listens on
        QTest::addColumn<QString>("key");
        QTest::addColumn<QString>("ca");    // "cert": the server's certificate, "ignore": none checked
        QTest::addColumn<bool>("ok");
        QTest::addColumn<QString>("says");
        QTest::addColumn<QStringList>("models");
        const QString oa = QStringLiteral("openai-completions");
        const QStringList none, m12{"m1", "m2"};
        QTest::newRow("models") << oa << "http://127.0.0.1:%1/ok/v1/" << "the-key" << "" << true << "lists 2 model(s): m1, m2." << m12;
        QTest::newRow("refused key") << oa << "http://127.0.0.1:%1/ok/v1" << "other" << "" << false << "refused the API key (HTTP 401)" << none;
        QTest::newRow("anthropic") << "anthropic-messages" << "http://127.0.0.1:%1/anthropic" << "the-key" << "" << true << "claude-x" << QStringList{"claude-x"};
        QTest::newRow("ollama") << "ollama-chat" << "http://127.0.0.1:%1/ollama" << "" << "" << true << "llama3" << QStringList{"llama3"};
        QTest::newRow("wrong base URL") << oa << "http://127.0.0.1:%1/v2" << "the-key" << "" << false << "/v2/models does not exist (HTTP 404)" << none;
        QTest::newRow("nothing listening") << oa << "http://127.0.0.1:%3/v1" << "" << "" << false << "Cannot connect to 127.0.0.1:%3" << none;
        QTest::newRow("untrusted certificate") << oa << "https://127.0.0.1:%2/ok/v1" << "the-key" << "" << false << "its certificate is not trusted" << none;
        QTest::newRow("trusted certificate") << oa << "https://127.0.0.1:%2/ok/v1" << "the-key" << "cert" << true << "m1, m2" << m12;
        QTest::newRow("ignored certificate") << oa << "https://127.0.0.1:%2/ok/v1" << "the-key" << "ignore" << true << "m1, m2" << m12;
        QTest::newRow("missing certificate") << oa << "https://127.0.0.1:%2/ok/v1" << "the-key" << "missing" << false << "does not exist" << none;
        QTest::newRow("not a URL") << oa << "127.0.0.1:%1/v1" << "" << "" << false << "Enter a base URL" << none;
    }

    void reportsWhatTheServerSays() {
        QFETCH(QString, api);
        QFETCH(QString, base);
        QFETCH(QString, key);
        QFETCH(QString, ca);
        QFETCH(bool, ok);
        QFETCH(QString, says);
        QFETCH(QStringList, models);
        auto ports = [&](QString s) { return s.replace("%1", QString::number(http_)).replace("%2", QString::number(https_)).replace("%3", QString::number(closed_)); };
        rk::CustomEndpoint e;
        e.id = QStringLiteral("private");
        e.api = api;
        e.baseUrl = ports(base);
        e.apiKey = key;
        if (ca == QLatin1String("cert")) e.caFile = dir_.filePath("cert.pem");
        else if (ca == QLatin1String("missing")) e.caFile = dir_.filePath("missing.pem");
        else if (ca == QLatin1String("ignore")) e.ignoreCertificate = true;
        const rk::ConnectionTestResult r = rk::testConnection(e);
        QVERIFY2(r.message.contains(ports(says)), qPrintable(r.message));
        QCOMPARE(r.ok, ok);
        QCOMPARE(r.models, models);
    }

    // The chat's own requests: refused while the relay's certificate is unknown, then accepted with the certificate,
    // then with "Ignore certificate", then refused again, each as soon as the settings are applied.
    void chatRequestsFollowTheCertificateSettings() {
        const rk::RikuganConfig original = rk::RikuganConfig::instance();
        rk::RikuganConfig& cfg = rk::RikuganConfig::instance();
        const auto restore = qScopeGuard([&] {
            cfg = original;
            applyNow();
        });
        cfg.customEndpoints << rk::CustomEndpoint{"tlsmock", QStringLiteral("https://127.0.0.1:%1/v1").arg(relay_),
                                                  "openai-completions", "MOCK_KEY", {"mock-1"}};
        rk::CustomEndpoint& e = cfg.customEndpoints.last();
        QVERIFY(applyNow());
        QCOMPARE(chatThroughRelay(), QStringLiteral("TLS closed before request"));

        e.caFile = dir_.filePath("cert.pem");
        QVERIFY(applyNow());
        QCOMPARE(chatThroughRelay(), QStringLiteral("completed: over tls"));

        e.caFile.clear();
        e.ignoreCertificate = true;
        QVERIFY(applyNow());
        QCOMPARE(chatThroughRelay(), QStringLiteral("completed: over tls"));

        e.ignoreCertificate = false;
        QVERIFY(applyNow());
        QCOMPARE(chatThroughRelay(), QStringLiteral("TLS closed before request"));
    }
};

RK_TEST(ConnectionTestTest)
#include "test_connection.moc"
