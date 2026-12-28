#pragma once
// The message box: a growing editor (Enter sends, Shift+Enter breaks the line, typing while the chat works
// queues), the queued prompts above it, images pasted or dropped into it (shown as thumbnails, sent with the next
// message), files attached with the paperclip or dropped (chips, sent with the next message), and a bottom row with
// the model pill, the running mode, key hints and Send / Stop. "/" at the start opens the slash palette over the
// transcript; "@" at a word start opens the mentions (Mentions.h), inserted as tokens painted as pills. UI thread only.
#include <functional>
#include <optional>

#include <QFrame>
#include <QHash>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QStringList>

#include "common/agent/Attachments.h"
#include "common/agent/CommandRouter.h"
#include "common/host/Host.h"

QT_FORWARD_DECLARE_CLASS(QHBoxLayout)
QT_FORWARD_DECLARE_CLASS(QLabel)
QT_FORWARD_DECLARE_CLASS(QMimeData)
QT_FORWARD_DECLARE_CLASS(QToolButton)
QT_FORWARD_DECLARE_CLASS(QVBoxLayout)

namespace rk::ui {

class PalettePopup;
struct PaletteEntry;

// What the "@" list offers, read when it opens (PanelCore fills it from the database).
struct MentionContext {
    bool database = false;
    std::optional<uint64_t> address;  // the cursor
    QString functionName;
    std::optional<std::pair<uint64_t, uint64_t>> selection;
    bool decompiler = false;
    QList<QPair<QString, QString>> findings;   // id, summary (newest first)
    QList<QPair<QString, QString>> artifacts;  // id, name
    QList<FunctionRef> functions;              // every function, for "@pseudocode:<name>" and "@<name>"
};

// What the user typed and attached and has not sent yet: each chat keeps its own.
struct ComposerDraft {
    QString text;
    QList<QJsonObject> images;
    QList<QPixmap> thumbs;
    QList<Attachment> attachments;
    bool isEmpty() const { return text.trimmed().isEmpty() && images.isEmpty() && attachments.isEmpty(); }
};

class ComposerEdit : public QPlainTextEdit {
    Q_OBJECT
public:
    explicit ComposerEdit(QWidget* parent = nullptr);
    void syncHeight();

Q_SIGNALS:
    void submit();
    // Keys the slash palette may take (Up / Down / Enter / Tab / Esc): handled = true stops the editor.
    void paletteKey(int key, bool* handled);
    void historyKey(int delta, bool* handled);
    // Ctrl+K / Ctrl+M / Ctrl+J / Ctrl+N typed here: the panel's own keys win over the host's shortcuts
    void panelKey(int key);
    // an image pasted or dropped (clipboard image, or image files)
    void imagePasted(const QImage& image);
    // other files dropped or pasted as file URLs
    void filesPasted(const QStringList& paths);

protected:
    bool canInsertFromMimeData(const QMimeData* source) const override;
    void insertFromMimeData(const QMimeData* source) override;
    bool event(QEvent* e) override;
    void keyPressEvent(QKeyEvent* e) override;
    void resizeEvent(QResizeEvent* e) override;
    void focusInEvent(QFocusEvent* e) override;
    void focusOutEvent(QFocusEvent* e) override;
};

class Composer : public QFrame {
    Q_OBJECT
public:
    explicit Composer(QWidget* parent = nullptr);

    // Where popups float (the panel); the slash palette is built there once.
    void setPopupArea(QWidget* area);
    void setCommands(const QList<CommandInfo>& commands);
    void setRunning(bool running);
    // Off while only a card's buttons can answer or no database is open.
    void setInputEnabled(bool enabled);
    void setPlaceholder(const QString& text);
    // A next message shown in place of the placeholder while the box is empty: Tab puts it in the box, nothing sends it.
    void setSuggestion(const QString& text);
    void setModelLabel(const QString& label, const QString& tooltip);
    void setMode(const QString& mode);  // the running mode chip; empty hides it
    void setQueue(const QStringList& queued);

    QString text() const;
    void setText(const QString& text);
    // Attaches an image to the next message (scaled to at most 2048 px, PNG or JPEG for large ones).
    void addImage(const QImage& image);
    int imageCount() const { return int(images_.size()); }
    // Attaches files to the next message; one over the limits is not added and the reason shows under the chips.
    void addFiles(const QStringList& paths);
    void addAttachments(const QList<Attachment>& files);
    const QList<Attachment>& attachments() const { return attachments_; }
    // Where "@" reads what it offers.
    void setMentionSource(std::function<MentionContext()> source);
    // The unsent text and images, leaving the composer empty; restoreDraft puts a chat's draft back.
    ComposerDraft takeDraft();
    void restoreDraft(ComposerDraft draft);
    void focusInput();
    QWidget* modelButton() const;
    bool slashOpen() const;
    bool mentionOpen() const;

Q_SIGNALS:
    // `images`: omc image blocks ({type: image, data: base64, mimeType}) attached to a message (never to a command);
    // `attachments`: the files that go with it
    void submitted(const QString& text, const QJsonArray& images, const QList<rk::Attachment>& attachments);
    void stopRequested();
    void modelPickerRequested();
    void removeQueued(int index);
    void sendQueuedNow(int index);
    void panelKey(int key);

private:
    void send();
    void updateSlash();
    void updateMention();
    void acceptMention(const QString& key);
    QList<PaletteEntry> mentionEntries(const QString& kind, const QString& query) const;
    void acceptCommand(const QString& key);
    void syncButton();
    bool suggesting() const { return enabled_ && !running_ && !suggestion_.isEmpty(); }
    void syncPlaceholder();
    void restyle();
    void rebuildImages();
    void rebuildAttachments();
    void pickFiles();

    QVBoxLayout* queueBox_ = nullptr;
    QHBoxLayout* imageRow_ = nullptr;
    QHBoxLayout* attachRow_ = nullptr;
    QLabel* attachNote_ = nullptr;  // why a file was not attached
    QList<QJsonObject> images_;
    QList<QPixmap> thumbs_;
    QList<Attachment> attachments_;
    QFrame* box_ = nullptr;
    ComposerEdit* edit_ = nullptr;
    QToolButton* model_ = nullptr;
    QToolButton* clip_ = nullptr;
    QToolButton* mode_ = nullptr;
    QLabel* hint_ = nullptr;
    QToolButton* send_ = nullptr;
    PalettePopup* slash_ = nullptr;
    PalettePopup* mention_ = nullptr;
    std::function<MentionContext()> mentionSource_;
    int mentionAt_ = -1;  // where the "@" being completed is
    MentionContext mentionCtx_;               // read when the list opened
    QHash<QString, int> mentionNameCount_;    // function name -> how many functions have it
    QList<CommandInfo> commands_;
    QStringList history_;
    int historyPos_ = -1;
    QString placeholder_;
    QString suggestion_;
    bool running_ = false;
    bool enabled_ = true;
};

}  // namespace rk::ui
