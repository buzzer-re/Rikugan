#pragma once
// A small OpenAI-compatible server on rktest::env().modePort (registered as provider "modemock", model "m1") that
// reads scripts anywhere in the latest user message, not only at its start as omc's mock does: mode prompts and
// service agents (the finding verifier) wrap the text a test controls in a prompt of their own.
//
// `plan:<text>` and `say:<text>`: <text> up to the first blank line (`plan:` wins over `calls:`, so a script can plant
// a plan in its findings, written `pl\u0061n:` inside the script's JSON). `calls:[[tool, args], ...]`: one call per
// request until the script is done, then "script done". `knows:<word>`: "yes" when the request's system prompt or tools
// carry the word, else "no". Anything else: "ok". Every answer reports a prompt cache hit, as the real providers do.
#include <QFile>
#include <QHostAddress>
#include <QProcess>
#include <QTcpSocket>

#include "TestEnv.h"

namespace rktest {

class ScriptedMock {
public:
    ScriptedMock() = default;
    ScriptedMock(const ScriptedMock&) = delete;
    ScriptedMock& operator=(const ScriptedMock&) = delete;
    ~ScriptedMock() { stop(); }

    // Writes the server to `dir` and waits until it listens.
    bool start(const QString& dir) {
        const QString script = dir + QStringLiteral("/scripted_mock.py");
        QFile f(script);
        if (!f.open(QIODevice::WriteOnly)) return false;
        f.write(kScript);
        f.close();
        const int port = env().modePort;
        proc_.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        proc_.start(python(), {QStringLiteral("-I"), script, QString::number(port)});
        if (!proc_.waitForStarted()) return false;
        return waitFor([port] {
            QTcpSocket s;
            s.connectToHost(QHostAddress::LocalHost, quint16(port));
            return s.waitForConnected(100);
        }, 60000);  // a Python start can take seconds on a busy CI runner
    }

    void stop() {
        if (proc_.state() == QProcess::NotRunning) return;
        proc_.kill();
        proc_.waitForFinished();
    }

    static constexpr const char* kModel = "modemock/m1";

private:
    static constexpr char kScript[] = R"PY(
import json, sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

def text_of(m):
    c = m.get("content")
    if isinstance(c, str): return c
    if isinstance(c, list):
        return "".join(p.get("text", "") for p in c if isinstance(p, dict) and not p.get("text", "").startswith("<system-reminder>"))
    return ""

class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0))))
        msgs = body.get("messages", [])
        ui = next((i for i in range(len(msgs) - 1, -1, -1) if msgs[i].get("role") == "user"
                   and text_of(msgs[i]).strip() and not text_of(msgs[i]).startswith("<system")), -1)
        u = text_of(msgs[ui]) if ui >= 0 else ""
        call, text, done = None, "ok", 0
        if "plan:" in u:
            text = u[u.index("plan:") + 5:].split("\n\n")[0]
        elif "calls:" in u:
            script = json.JSONDecoder().raw_decode(u[u.index("calls:") + 6:])[0]
            done = sum(1 for m in msgs[ui + 1:] if m.get("role") == "tool")
            if done < len(script): call = script[done]
            else: text = "script done"
        elif "knows:" in u:
            head = json.dumps([[text_of(m) for m in msgs if m.get("role") in ("system", "developer")], body.get("tools")])
            text = "yes" if u[u.index("knows:") + 6:].split()[0] in head else "no"
        elif "say:" in u:
            text = u[u.index("say:") + 4:].split("\n\n")[0]
        base = {"id": "c1", "object": "chat.completion.chunk", "model": body.get("model")}
        if call:
            fn = {"name": call[0], "arguments": json.dumps(call[1])}
            chunks = [{**base, "choices": [{"index": 0, "delta": {"tool_calls": [{"index": 0, "id": "call_%d" % (done + 1), "type": "function", "function": fn}]}}]},
                      {**base, "choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]}]
        else:
            chunks = [{**base, "choices": [{"index": 0, "delta": {"content": text}}]},
                      {**base, "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]}]
        chunks.append({**base, "choices": [], "usage": {"prompt_tokens": 10, "completion_tokens": 5, "total_tokens": 15,
                                                           "prompt_tokens_details": {"cached_tokens": 8}}})
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()
        def w(b): self.wfile.write(b"%x\r\n" % len(b) + b + b"\r\n")
        for c in chunks: w(b"data: " + json.dumps(c).encode() + b"\n\n")
        w(b"data: [DONE]\n\n")
        self.wfile.write(b"0\r\n\r\n")
        self.wfile.flush()

class S(ThreadingHTTPServer):
    daemon_threads = True
    def handle_error(self, request, client_address): pass

S(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
)PY";

    QProcess proc_;
};

}  // namespace rktest
