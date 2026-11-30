#pragma once
// Files the user attaches to a message (the composer's paperclip, or dropped / pasted files). When the message goes
// out, on the chat's worker, each is copied into <scratch>/attachments/ (the session's working directory, where the
// agent's read finds it) and listed in a <rikugan_attachments> block in front of the text, with its size and sha256.
// A small text file is also inlined there. The agent reading a larger one asks the usual "read" permission.
#include <QList>
#include <QString>

namespace rk {

struct AnalysisProfile;

struct Attachment {
    QString name;  // as shown
    QString path;  // the user's file
    qint64 size = 0;
    bool operator==(const Attachment&) const = default;
};

constexpr qint64 kMaxAttachment = 50LL * 1024 * 1024;
constexpr int kMaxAttachments = 20;
constexpr qint64 kMaxAttachmentsTotal = 200LL * 1024 * 1024;
constexpr qint64 kInlineAttachment = 32 * 1024;

// Why `files` plus `adding` would break the limits ("" when they fit), for the composer.
QString attachmentProblem(const QList<Attachment>& files, const Attachment& adding);

// Copies `files` into <scratchDir>/attachments and returns the block ("" for none). Worker thread.
QString stageAttachments(const QString& scratchDir, const QList<Attachment>& files, const AnalysisProfile& profile);

}  // namespace rk
