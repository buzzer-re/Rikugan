#pragma once
// Checks a database's new findings one at a time: a read-only agent with only the host's tools (no files, shell or
// web) re-derives the claim from the binary and calls submit_verdict, which marks the finding verified or rejected
// with its reason (or leaves it a draft when it can't tell). Runs on its own thread; the model is the "Verifier
// model" setting, else the chat's.
#include <deque>
#include <memory>
#include <mutex>

#include <QString>

namespace rk {

class CancelToken;
struct DbContext;

class FindingVerifier {
public:
    explicit FindingVerifier(std::weak_ptr<DbContext> db);
    ~FindingVerifier();
    FindingVerifier(const FindingVerifier&) = delete;
    FindingVerifier& operator=(const FindingVerifier&) = delete;

    // Queues the finding (once) and starts the worker when it is idle.
    void enqueue(const QString& id);
    // The database is closing: the running check ends now and nothing queued runs.
    void stop();

private:
    struct State {
        std::mutex mu;
        std::deque<QString> queue;
        bool running = false;
        bool stopped = false;
        std::shared_ptr<CancelToken> token;
    };
    static void run(std::shared_ptr<State> st, std::weak_ptr<DbContext> weak);

    std::shared_ptr<State> st_;
    std::weak_ptr<DbContext> db_;
};

}  // namespace rk
