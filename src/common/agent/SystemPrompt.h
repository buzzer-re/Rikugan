#pragma once
// The system prompt of a chat (fixed for the life of its omc session) and the per-prompt context block.
#include <initializer_list>
#include <utility>

#include <QString>
#include <QStringList>

namespace rk {

struct AnalysisProfile;
struct ChatContext;
struct DbContext;

// The omc built-in tools a session gets: all but the ones the profile denies. The user approves each disk and shell
// kind (read, write, edit, bash) once per chat (Permissions.h). Subagents get the same minus todo.
QStringList builtinTools(const AnalysisProfile& profile, bool subagent = false);

// Base prompt + host intro/tool usage/capabilities + workspace + filesystem/shell sections + profile sections +
// RIKUGAN.md + current binary. Reads the host (binary info) on the calling thread through onMain when needed.
QString buildSystemPrompt(DbContext& db, const ChatContext& chat, const QStringList& builtinTools);

// "<rikugan_context>\nCurrent address: ...\nCurrent function: ...\n</rikugan_context>\n\n" or empty when
// auto_context is off or the profile hides metadata.
QString contextPrefix(DbContext& db, const ChatContext& chat);
// The user text without a leading context block (transcript replay).
QString stripContextPrefix(const QString& text);
// The files a message carried (its <rikugan_attachments> block), for the transcript.
QStringList attachedFileNames(const QString& text);

// An embedded prompt file (prompts/...) without its trailing newline, and {{name}} substitution (prompts/MANIFEST.md).
QString promptPiece(const char* path);
QString renderPrompt(const QString& text, std::initializer_list<std::pair<const char*, QString>> vars);

}  // namespace rk
