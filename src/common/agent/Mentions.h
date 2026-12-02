#pragma once
// Composer @-mentions: tokens the user puts in a message that bring a piece of the database along with it.
//
//   @here:0x401000                where the user is: the function there
//   @function:decrypt_config      get_function_info
//   @pseudocode:decrypt_config    decompile_function (needs a decompiler)
//   @disassembly:0x401000         read_function_disassembly
//   @xrefs:decrypt_config         function_xrefs (callers and callees)
//   @selection:0x401000-0x401040  read_disassembly over the range
//   @finding:F-3                  the notebook's finding
//   @artifact:A-2                 a saved artifact (its text, or the first bytes as hex)
//
// A function's target is its name, or its address when the name would not read back as one token or another
// function has it too. The composer completes them: "@" lists what to bring, "@pseudocode:" the functions, and
// "@decr" the functions whose names match. The target is bound when the token is inserted, so the message means
// what the user saw (a name is looked up again when the message goes out). Before the prompt
// goes out (on the chat's worker, never the UI thread: IDA's tools wait on it) each distinct token runs its tool and
// the results go in front of the text as a <rikugan_mentions> block, passed through the same sanitizing as tool
// results. A tool the chat's profile denies is not run.
#include <memory>

#include <QList>
#include <QRegularExpression>
#include <QString>

namespace rk {

class CancelToken;
struct ChatContext;
struct DbContext;

struct MentionKind {
    QString key;    // "pseudocode"
    QString label;  // "Pseudocode"
    QString detail;
    bool needsDecompiler = false;
};
const QList<MentionKind>& mentionKinds();

struct Mention {
    QString kind;
    QString target;  // "0x401000", "0x401000-0x401040", "F-3", "A-2"
    qsizetype start = 0, length = 0;
    QString token() const { return QLatin1Char('@') + kind + (target.isEmpty() ? QString() : QLatin1Char(':') + target); }
};

// @kind or @kind:target at a word start, for the known kinds.
const QRegularExpression& mentionPattern();
QList<Mention> findMentions(const QString& text);
// Whether a function name can stand as a mention's target (otherwise the token uses its address).
bool isMentionName(const QString& name);
// The block for the mentions in `text` ("" without any). Runs host tools: call on a worker thread.
QString expandMentions(DbContext& db, ChatContext& chat, const QString& text, const std::shared_ptr<CancelToken>& token);

}  // namespace rk
