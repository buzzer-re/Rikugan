#include "common/ui/console/Composer.h"

#include <utility>

#include <QBuffer>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMimeData>
#include <QUrl>
#include <QPointer>
#include <QRegularExpression>
#include <QSyntaxHighlighter>
#include <QTextBlock>
#include <QToolButton>
#include <QVBoxLayout>

#include "common/agent/ArtifactStore.h"
#include "common/agent/Mentions.h"
#include "common/tools/Tool.h"
#include "common/ui/Theme.h"
#include "common/ui/console/Palette.h"

namespace rk::ui {

namespace {

constexpr int kMinLines = 1;
constexpr int kMaxLines = 8;
constexpr int kHistory = 50;

QString groupTitle(const QString& g) {
    if (g == QLatin1String("rikugan")) return QStringLiteral("Reverse engineering");
    if (g == QLatin1String("agent")) return QStringLiteral("Agent");
    if (g == QLatin1String("session")) return QStringLiteral("Session");
    if (g == QLatin1String("skill")) return QStringLiteral("Skills");
    return g;
}

}  // namespace

// ---- editor ----

ComposerEdit::ComposerEdit(QWidget* parent) : QPlainTextEdit(parent) {
    setObjectName(QStringLiteral("rk_input"));
    setFrameShape(QFrame::NoFrame);
    setTabChangesFocus(false);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    document()->setDocumentMargin(4);
    connect(document(), &QTextDocument::contentsChanged, this, &ComposerEdit::syncHeight);
    syncHeight();
}

void ComposerEdit::syncHeight() {
    // QPlainTextDocumentLayout's height is in lines
    int docLines = int(document()->size().height());
    // the placeholder (a suggested message can be long) wraps in the empty editor, as Qt paints it
    if (document()->isEmpty() && !placeholderText().isEmpty()) {
        const QRect room(0, 0, viewport()->width() - int(document()->documentMargin()), 1 << 20);
        const int h = fontMetrics().boundingRect(room, Qt::AlignTop | Qt::TextWordWrap, placeholderText()).height();
        docLines = std::clamp((h + fontMetrics().lineSpacing() - 1) / fontMetrics().lineSpacing(), docLines, kMaxLines);
    }
    const int lines = std::clamp(docLines, kMinLines, kMaxLines);
    const int h = lines * fontMetrics().lineSpacing() + int(document()->documentMargin() * 2) + 2 * frameWidth() + 6;
    setVerticalScrollBarPolicy(docLines > kMaxLines ? Qt::ScrollBarAsNeeded : Qt::ScrollBarAlwaysOff);
    if (h != height()) setFixedHeight(h);
}

void ComposerEdit::resizeEvent(QResizeEvent* e) {
    QPlainTextEdit::resizeEvent(e);
    syncHeight();
}

void ComposerEdit::focusInEvent(QFocusEvent* e) {
    QPlainTextEdit::focusInEvent(e);
    if (parentWidget()) {
        parentWidget()->setProperty("rkFocus", true);
        parentWidget()->style()->unpolish(parentWidget());
        parentWidget()->style()->polish(parentWidget());
    }
}

void ComposerEdit::focusOutEvent(QFocusEvent* e) {
    QPlainTextEdit::focusOutEvent(e);
    if (parentWidget()) {
        parentWidget()->setProperty("rkFocus", false);
        parentWidget()->style()->unpolish(parentWidget());
        parentWidget()->style()->polish(parentWidget());
    }
}

namespace {
// image files dropped or pasted as file URLs
QList<QImage> imagesFromUrls(const QMimeData* m) {
    QList<QImage> out;
    if (!m->hasUrls()) return out;
    for (const QUrl& u : m->urls()) {
        if (!u.isLocalFile()) continue;
        QImage img(u.toLocalFile());
        if (!img.isNull()) out << img;
    }
    return out;
}

// the other local files of a drop or paste: attachments
QStringList filesFromUrls(const QMimeData* m) {
    QStringList out;
    if (!m->hasUrls()) return out;
    for (const QUrl& u : m->urls()) {
        if (!u.isLocalFile()) continue;
        const QString path = u.toLocalFile();
        if (QFileInfo(path).isFile() && QImage(path).isNull()) out << path;
    }
    return out;
}

// @-mention tokens as pills
class MentionHighlighter : public QSyntaxHighlighter {
public:
    using QSyntaxHighlighter::QSyntaxHighlighter;

protected:
    void highlightBlock(const QString& text) override {
        const Theme& t = theme();
        QTextCharFormat f;
        f.setBackground(t.accentSoft2);
        f.setForeground(t.accent);
        auto it = rk::mentionPattern().globalMatch(text);
        while (it.hasNext()) {
            const QRegularExpressionMatch m = it.next();
            setFormat(int(m.capturedStart(0)), int(m.capturedLength(0)), f);
        }
    }
};

bool isPanelKey(const QKeyEvent* k) {
    if ((k->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier)) != Qt::ControlModifier) return false;
    return k->key() == Qt::Key_K || k->key() == Qt::Key_M || k->key() == Qt::Key_J || k->key() == Qt::Key_N;
}
}  // namespace

bool ComposerEdit::canInsertFromMimeData(const QMimeData* source) const {
    return source->hasImage() || !imagesFromUrls(source).isEmpty() || !filesFromUrls(source).isEmpty() ||
           QPlainTextEdit::canInsertFromMimeData(source);
}

void ComposerEdit::insertFromMimeData(const QMimeData* source) {
    if (source->hasImage()) {
        const QImage img = qvariant_cast<QImage>(source->imageData());
        if (!img.isNull()) {
            Q_EMIT imagePasted(img);
            return;
        }
    }
    const QList<QImage> images = imagesFromUrls(source);
    const QStringList files = filesFromUrls(source);
    if (!images.isEmpty() || !files.isEmpty()) {
        for (const QImage& img : images) Q_EMIT imagePasted(img);
        if (!files.isEmpty()) Q_EMIT filesPasted(files);
        return;
    }
    QPlainTextEdit::insertFromMimeData(source);
}

bool ComposerEdit::event(QEvent* e) {
    // claim the panel's keys before the host's application shortcuts see them
    if (e->type() == QEvent::ShortcutOverride && isPanelKey(static_cast<QKeyEvent*>(e))) {
        e->accept();
        return true;
    }
    return QPlainTextEdit::event(e);
}

void ComposerEdit::keyPressEvent(QKeyEvent* e) {
    if (isPanelKey(e)) {
        Q_EMIT panelKey(e->key());
        return;
    }
    const int key = e->key();
    if (key == Qt::Key_Up || key == Qt::Key_Down || key == Qt::Key_Return || key == Qt::Key_Enter || key == Qt::Key_Tab ||
        key == Qt::Key_Escape) {
        bool handled = false;
        Q_EMIT paletteKey(key, &handled);
        if (handled) return;
    }
    if ((key == Qt::Key_Return || key == Qt::Key_Enter) && !(e->modifiers() & Qt::ShiftModifier)) {
        Q_EMIT submit();
        return;
    }
    // history on the first / last line, like a shell
    if (key == Qt::Key_Up && textCursor().blockNumber() == 0) {
        bool handled = false;
        Q_EMIT historyKey(-1, &handled);
        if (handled) return;
    }
    if (key == Qt::Key_Down && textCursor().blockNumber() == document()->blockCount() - 1) {
        bool handled = false;
        Q_EMIT historyKey(1, &handled);
        if (handled) return;
    }
    QPlainTextEdit::keyPressEvent(e);
}

// ---- composer ----

Composer::Composer(QWidget* parent) : QFrame(parent) {
    setObjectName(QStringLiteral("rk_composer"));
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(8, 6, 8, 6);
    outer->setSpacing(4);

    queueBox_ = new QVBoxLayout;
    queueBox_->setSpacing(2);
    outer->addLayout(queueBox_);

    box_ = new QFrame(this);
    box_->setObjectName(QStringLiteral("rk_composer_box"));
    box_->setAttribute(Qt::WA_StyledBackground);
    auto* boxLayout = new QVBoxLayout(box_);
    boxLayout->setContentsMargins(6, 4, 6, 4);
    boxLayout->setSpacing(2);
    imageRow_ = new QHBoxLayout;
    imageRow_->setSpacing(6);
    boxLayout->addLayout(imageRow_);
    attachRow_ = new QHBoxLayout;
    attachRow_->setSpacing(4);
    boxLayout->addLayout(attachRow_);
    attachNote_ = new QLabel(box_);
    attachNote_->setObjectName(QStringLiteral("rk_attach_note"));
    attachNote_->setWordWrap(true);
    attachNote_->hide();
    boxLayout->addWidget(attachNote_);
    edit_ = new ComposerEdit(box_);
    boxLayout->addWidget(edit_);
    new MentionHighlighter(edit_->document());

    auto* row = new QHBoxLayout;
    row->setSpacing(6);
    model_ = new QToolButton(box_);
    model_->setObjectName(QStringLiteral("rk_model_pill"));
    model_->setCursor(Qt::PointingHandCursor);
    model_->setToolButtonStyle(Qt::ToolButtonTextOnly);
    model_->setToolTip(tr("Model and thinking (Ctrl+M)"));
    row->addWidget(model_);
    clip_ = new QToolButton(box_);
    clip_->setObjectName(QStringLiteral("rk_attach"));
    clip_->setCursor(Qt::PointingHandCursor);
    clip_->setAutoRaise(true);
    clip_->setText(QStringLiteral("\U0001F4CE"));
    clip_->setToolTip(tr("Attach files to the next message (or drop them here)"));
    row->addWidget(clip_);
    mode_ = new QToolButton(box_);
    mode_->hide();
    row->addWidget(mode_);
    row->addStretch(1);
    hint_ = new QLabel(box_);
    hint_->setObjectName(QStringLiteral("rk_hint"));
    row->addWidget(hint_);
    send_ = new QToolButton(box_);
    send_->setObjectName(QStringLiteral("rk_send"));
    send_->setCursor(Qt::PointingHandCursor);
    send_->setFixedSize(26, 26);
    row->addWidget(send_);
    boxLayout->addLayout(row);
    outer->addWidget(box_);

    connect(edit_, &ComposerEdit::submit, this, &Composer::send);
    connect(edit_, &QPlainTextEdit::textChanged, this, [this] {
        updateSlash();
        updateMention();
        syncButton();
    });
    connect(edit_, &QPlainTextEdit::cursorPositionChanged, this, &Composer::updateMention);
    // the "/" list takes its keys first (one handler: a second would move it twice); Esc stops a running turn
    connect(edit_, &ComposerEdit::paletteKey, this, [this](int key, bool* handled) {
        if (slash_ && slash_->isVisible()) {
            *handled = slash_->handleKey(key);
        } else if (mention_ && mention_->isVisible()) {
            *handled = mention_->handleKey(key);
            // Enter on a greyed mention takes nothing, and must not send the message either
            if (key == Qt::Key_Return || key == Qt::Key_Enter || key == Qt::Key_Tab) *handled = true;
        }
        if (!*handled && key == Qt::Key_Tab && suggesting() && edit_->document()->isEmpty()) {
            *handled = true;
            edit_->insertPlainText(suggestion_);
        }
        if (!*handled && key == Qt::Key_Escape && running_) {
            *handled = true;
            Q_EMIT stopRequested();
        }
    });
    connect(edit_, &ComposerEdit::panelKey, this, &Composer::panelKey);
    connect(edit_, &ComposerEdit::imagePasted, this, &Composer::addImage);
    connect(edit_, &ComposerEdit::filesPasted, this, &Composer::addFiles);
    connect(clip_, &QToolButton::clicked, this, &Composer::pickFiles);
    connect(edit_, &ComposerEdit::historyKey, this, [this](int delta, bool* handled) {
        if (history_.isEmpty()) return;
        if (delta < 0 && historyPos_ < 0 && !edit_->toPlainText().isEmpty()) return;  // never lose a draft
        int pos = historyPos_ < 0 ? int(history_.size()) : historyPos_;
        pos += delta;
        if (pos < 0 || pos > history_.size()) return;
        *handled = true;
        historyPos_ = pos == history_.size() ? -1 : pos;
        edit_->setPlainText(historyPos_ < 0 ? QString() : history_.at(pos));
        edit_->moveCursor(QTextCursor::End);
    });
    connect(send_, &QToolButton::clicked, this, [this] {
        if (running_ && edit_->toPlainText().trimmed().isEmpty() && images_.isEmpty() && attachments_.isEmpty()) Q_EMIT stopRequested();
        else send();
    });
    connect(model_, &QToolButton::clicked, this, &Composer::modelPickerRequested);
    connect(mode_, &QToolButton::clicked, this, &Composer::stopRequested);
    connect(&ThemeNotifier::instance(), &ThemeNotifier::changed, this, &Composer::restyle);
    restyle();
    syncButton();
}

void Composer::setPopupArea(QWidget* area) {
    slash_ = new PalettePopup(area, false);
    slash_->list()->setMaxRows(9);
    connect(slash_->list(), &PaletteList::activated, this, &Composer::acceptCommand);
    mention_ = new PalettePopup(area, false);
    mention_->list()->setMaxRows(9);
    connect(mention_->list(), &PaletteList::activated, this, &Composer::acceptMention);
    connect(mention_, &PalettePopup::dismissed, this, [this] { mentionAt_ = -1; });
}

void Composer::setCommands(const QList<CommandInfo>& commands) {
    commands_ = commands;
    if (!slash_) return;
    QList<PaletteEntry> entries;
    for (const CommandInfo& c : commands) {
        PaletteEntry e;
        e.key = c.name;
        e.section = groupTitle(c.group);
        e.glyph = c.icon;
        e.title = QStringLiteral("/") + c.name;
        e.detail = c.description;
        e.hint = c.argHint;
        e.mono = true;
        entries << e;
    }
    slash_->list()->setEntries(entries);
}

void Composer::setMentionSource(std::function<MentionContext()> source) { mentionSource_ = std::move(source); }

bool Composer::mentionOpen() const { return mention_ && mention_->isVisible(); }

namespace {

constexpr int kFunctionsListed = 40;

bool isFunctionKind(const QString& kind) {
    return kind == QLatin1String("function") || kind == QLatin1String("pseudocode") || kind == QLatin1String("disassembly") ||
           kind == QLatin1String("xrefs");
}

// "0x401a30" (or plain hex digits with at least one a-f) as an address
std::optional<uint64_t> typedAddress(const QString& s) {
    bool ok = false;
    if (s.startsWith(QLatin1String("0x"), Qt::CaseInsensitive) && s.size() > 2) {
        const qulonglong v = s.mid(2).toULongLong(&ok, 16);
        if (ok) return v;
    }
    return std::nullopt;
}

}  // namespace

// "@" at a word start opens the list of what a message can bring; "@pseudocode:" (and the other function kinds) the
// functions, filtered by what follows the colon; "@decr" adds the functions whose names match. The database is read
// when the list opens (the cursor, the selection, the functions) and only filtered while the user types on.
void Composer::updateMention() {
    if (!mention_) return;
    const QTextCursor c = edit_->textCursor();
    const QString before = c.block().text().left(c.positionInBlock());
    static const QRegularExpression targetRe(
        QStringLiteral(R"((?:^|[\s(\[{,;])@(function|pseudocode|disassembly|xrefs|finding|artifact):(\S*)$)"));
    static const QRegularExpression openRe(QStringLiteral(R"((?:^|[\s(\[{,;])@([\w.$~-]*)$)"));
    const bool off = !enabled_ || !mentionSource_ || c.hasSelection() || edit_->toPlainText().startsWith(QLatin1Char('/'));
    QRegularExpressionMatch m = off ? QRegularExpressionMatch() : targetRe.match(before);
    QString kind, query;
    int at = -1;
    if (m.hasMatch()) {
        kind = m.captured(1);
        query = m.captured(2);
        at = c.block().position() + int(m.capturedStart(1)) - 1;
    } else if (!off && (m = openRe.match(before)).hasMatch()) {
        query = m.captured(1);
        at = c.block().position() + int(m.capturedStart(1)) - 1;
    }
    if (at < 0) {
        if (mention_->isVisible()) mention_->dismiss();
        mentionAt_ = -1;
        return;
    }
    if (at != mentionAt_ || !mention_->isVisible()) {
        MentionContext ctx = mentionSource_();
        if (!ctx.database) return;
        mentionNameCount_.clear();
        for (const FunctionRef& f : std::as_const(ctx.functions)) ++mentionNameCount_[f.name];
        mentionCtx_ = std::move(ctx);
        mentionAt_ = at;
    }
    mention_->list()->setEntries(mentionEntries(kind, query));
    // the "@" list ranks by fuzzy match; after "kind:" the entries are already the matches, best first
    mention_->list()->setQuery(kind.isEmpty() ? query : QString());
    mention_->list()->selectFirst();
    if (mention_->list()->visibleCount() == 0) {
        mention_->dismiss();
        return;
    }
    mention_->popupAt(this, true);
    edit_->setFocus();
}

// The entries for "@<query>" (kind empty) or "@<kind>:<query>". A disabled entry has no key.
QList<PaletteEntry> Composer::mentionEntries(const QString& kind, const QString& query) const {
    const MentionContext& ctx = mentionCtx_;
    QList<PaletteEntry> out;
    const QString here = ctx.address ? hex(*ctx.address) : QString();
    // a function's target: its name when it reads back as one token and is the only one, else its address
    auto targetOf = [this](const QString& name, uint64_t ea) {
        return rk::isMentionName(name) && mentionNameCount_.value(name) == 1 ? name : hex(ea);
    };
    const QString hereTarget = ctx.address ? (ctx.functionName.isEmpty() ? here : targetOf(ctx.functionName, *ctx.address)) : QString();
    // the functions whose names hold the query, those that start with it first
    auto functionsMatching = [&](const QString& q, const QString& useKind, const QString& section, bool enabled) {
        QList<const FunctionRef*> starts, holds;
        for (const FunctionRef& f : ctx.functions) {
            if (starts.size() >= kFunctionsListed) break;
            if (q.isEmpty() || f.name.startsWith(q, Qt::CaseInsensitive)) starts << &f;
            else if (holds.size() < kFunctionsListed && f.name.contains(q, Qt::CaseInsensitive)) holds << &f;
        }
        starts += holds;
        const rk::MentionKind* k = nullptr;
        for (const rk::MentionKind& mk : rk::mentionKinds())
            if (mk.key == useKind) k = &mk;
        for (const FunctionRef* f : starts.mid(0, kFunctionsListed)) {
            PaletteEntry e;
            e.section = section;
            e.glyph = QStringLiteral("\u0192");
            e.title = f->name;
            e.search = f->name;
            e.detail = hex(f->start);
            e.hint = kind.isEmpty() && k ? k->label.toLower() : QString();
            e.mono = true;
            e.enabled = enabled;
            e.key = enabled ? useKind + QLatin1Char(':') + targetOf(f->name, f->start) : QString();
            out << e;
        }
    };

    if (isFunctionKind(kind)) {
        const bool enabled = kind != QLatin1String("pseudocode") || ctx.decompiler;
        const QString section = enabled ? tr("Functions") : tr("Functions (no decompiler)");
        if (query.isEmpty() && !hereTarget.isEmpty()) {
            PaletteEntry e;
            e.section = section;
            e.glyph = QStringLiteral("@");
            e.title = tr("Here");
            e.detail = ctx.functionName.isEmpty() ? here : ctx.functionName + QStringLiteral("  ") + here;
            e.enabled = enabled;
            e.key = enabled ? kind + QLatin1Char(':') + hereTarget : QString();
            out << e;
        }
        if (const std::optional<uint64_t> ea = typedAddress(query)) {
            PaletteEntry e;
            e.section = section;
            e.glyph = QStringLiteral("@");
            e.title = hex(*ea);
            e.detail = tr("the function at this address");
            e.mono = true;
            e.enabled = enabled;
            e.key = enabled ? kind + QLatin1Char(':') + hex(*ea) : QString();
            out << e;
        }
        functionsMatching(query, kind, section, enabled);
        return out;
    }
    if (kind == QLatin1String("finding") || kind == QLatin1String("artifact")) {
        const bool findings = kind == QLatin1String("finding");
        for (const auto& [id, text] : findings ? ctx.findings : ctx.artifacts) {
            if (!query.isEmpty() && !id.contains(query, Qt::CaseInsensitive) && !text.contains(query, Qt::CaseInsensitive)) continue;
            PaletteEntry e;
            e.section = findings ? tr("Findings") : tr("Artifacts");
            e.glyph = findings ? QStringLiteral("\u25C6") : QStringLiteral("\u25A4");
            e.key = kind + QLatin1Char(':') + id;
            e.title = id;
            e.detail = text.simplified().left(90);
            out << e;
        }
        return out;
    }

    // "@": what a message can bring. The function kinds go on to their functions; Here and Selection bind at once.
    for (const rk::MentionKind& k : rk::mentionKinds()) {
        if (k.key == QLatin1String("finding") || k.key == QLatin1String("artifact")) continue;
        PaletteEntry e;
        e.section = tr("Context");
        e.glyph = QStringLiteral("@");
        e.title = k.label;
        e.search = k.key;
        if (k.key == QLatin1String("selection")) {
            e.enabled = bool(ctx.selection);
            e.key = ctx.selection ? QStringLiteral("selection:%1-%2").arg(hex(ctx.selection->first), hex(ctx.selection->second)) : QString();
            e.detail = ctx.selection ? e.key.mid(10) : tr("nothing is selected");
        } else if (k.key == QLatin1String("here")) {
            e.enabled = !hereTarget.isEmpty();
            e.key = e.enabled ? QStringLiteral("here:") + hereTarget : QString();
            e.detail = here.isEmpty() ? tr("no cursor in this database")
                                      : (ctx.functionName.isEmpty() ? here : ctx.functionName + QStringLiteral("  ") + here);
        } else {
            e.enabled = (!ctx.functions.isEmpty() || !here.isEmpty()) && (!k.needsDecompiler || ctx.decompiler);
            e.key = e.enabled ? QStringLiteral("open:") + k.key : QString();
            e.detail = !e.enabled && k.needsDecompiler && !ctx.decompiler ? tr("no decompiler") : k.detail + QStringLiteral(" \u2026");
            e.hint = QStringLiteral("@%1:").arg(k.key);
        }
        out << e;
    }
    // "@decr": the functions by name (and "@0x401a30" by address), brought as pseudocode, or disassembly without a
    // decompiler
    if (!query.isEmpty()) {
        const QString useKind = ctx.decompiler ? QStringLiteral("pseudocode") : QStringLiteral("disassembly");
        if (const std::optional<uint64_t> ea = typedAddress(query)) {
            PaletteEntry e;
            e.section = tr("Functions");
            e.glyph = QStringLiteral("@");
            e.title = hex(*ea);
            e.search = query;
            e.detail = tr("the function at this address");
            e.mono = true;
            e.key = useKind + QLatin1Char(':') + hex(*ea);
            out << e;
        }
        functionsMatching(query, useKind, tr("Functions"), true);
    }
    for (const auto& [id, summary] : ctx.findings) {
        PaletteEntry e;
        e.section = tr("Findings");
        e.glyph = QStringLiteral("\u25C6");
        e.key = QStringLiteral("finding:") + id;
        e.title = id;
        e.detail = summary.simplified().left(90);
        e.search = QStringLiteral("finding ") + summary;
        out << e;
    }
    for (const auto& [id, name] : ctx.artifacts) {
        PaletteEntry e;
        e.section = tr("Artifacts");
        e.glyph = QStringLiteral("\u25A4");
        e.key = QStringLiteral("artifact:") + id;
        e.title = id;
        e.detail = name;
        e.search = QStringLiteral("artifact ") + name;
        out << e;
    }
    return out;
}

// "open:<kind>" turns "@query" into "@kind:" and the list into that kind's functions; any other key replaces
// "@query" with the token "@kind:target " (bound now: the message means what the user saw).
void Composer::acceptMention(const QString& key) {
    const int at = mentionAt_;
    if (key.isEmpty()) return;  // a greyed entry: the list stays
    QTextCursor c = edit_->textCursor();
    const QTextDocument* doc = edit_->document();
    // the "@" must still be where it was, before the cursor, in the same block
    if (at < 0 || at >= c.position() || doc->characterAt(at) != QLatin1Char('@') || doc->findBlock(at) != c.block()) {
        mention_->dismiss();
        return;
    }
    const bool open = key.startsWith(QLatin1String("open:"));
    if (!open) mention_->dismiss();
    c.setPosition(at);
    c.setPosition(edit_->textCursor().position(), QTextCursor::KeepAnchor);
    // the edit's textChanged shows the kind's functions (the list stays open: the "@" is the same)
    c.insertText(open ? QLatin1Char('@') + key.mid(5) + QLatin1Char(':') : QLatin1Char('@') + key + QLatin1Char(' '));
    edit_->setTextCursor(c);
    edit_->setFocus();
}

void Composer::updateSlash() {
    if (!slash_) return;
    const QString text = edit_->toPlainText();
    // the palette follows the first word while it is a command being typed
    const bool typing = text.startsWith(QLatin1Char('/')) && !text.contains(QLatin1Char(' ')) && !text.contains(QLatin1Char('\n'));
    if (!typing || !enabled_) {
        slash_->dismiss();
        return;
    }
    slash_->list()->setQuery(text.mid(1));
    if (slash_->list()->visibleCount() == 0) {
        slash_->dismiss();
        return;
    }
    // re-placed on every keystroke: the list's height follows the matches
    slash_->popupAt(this, true);
    edit_->setFocus();
}

void Composer::acceptCommand(const QString& key) {
    const auto it = std::find_if(commands_.cbegin(), commands_.cend(), [&](const CommandInfo& c) { return c.name == key; });
    slash_->dismiss();
    // a required argument: the user types it; otherwise the command runs now
    if (it != commands_.cend() && it->argHint.startsWith(QLatin1Char('<'))) {
        edit_->setPlainText(QStringLiteral("/%1 ").arg(key));
        edit_->moveCursor(QTextCursor::End);
        edit_->setFocus();
        return;
    }
    edit_->clear();
    Q_EMIT submitted(QStringLiteral("/") + key, {}, {});
}

bool Composer::slashOpen() const { return slash_ && slash_->isVisible(); }

void Composer::send() {
    if (!enabled_) return;
    const QString text = edit_->toPlainText().trimmed();
    // images and files go with a message; a command leaves them for the next one
    const bool command = text.startsWith(QLatin1Char('/'));
    if (text.isEmpty() && ((images_.isEmpty() && attachments_.isEmpty()) || command)) return;
    QJsonArray images;
    QList<Attachment> files;
    if (!command) {
        for (const QJsonObject& i : std::as_const(images_)) images.append(i);
        images_.clear();
        thumbs_.clear();
        rebuildImages();
        files = std::exchange(attachments_, {});
        attachNote_->hide();
        rebuildAttachments();
    }
    if (!text.isEmpty() && (history_.isEmpty() || history_.last() != text)) history_ << text;
    while (history_.size() > kHistory) history_.removeFirst();
    historyPos_ = -1;
    edit_->clear();
    if (slash_) slash_->dismiss();
    if (mention_) mention_->dismiss();
    Q_EMIT submitted(text, images, files);
}

void Composer::addFiles(const QStringList& paths) {
    if (!enabled_) return;
    QStringList refused;
    for (const QString& p : paths) {
        const QFileInfo fi(p);
        if (!fi.isFile()) continue;
        const Attachment a{fi.fileName(), fi.absoluteFilePath(), fi.size()};
        if (attachments_.contains(a)) continue;
        const QString problem = attachmentProblem(attachments_, a);
        if (!problem.isEmpty()) {
            refused << problem;
            continue;
        }
        attachments_ << a;
    }
    attachNote_->setText(refused.isEmpty() ? QString() : tr("Not attached: %1").arg(refused.join(QStringLiteral("; "))));
    attachNote_->setVisible(!refused.isEmpty());
    rebuildAttachments();
    syncButton();
    edit_->setFocus();
}

void Composer::addAttachments(const QList<Attachment>& files) {
    for (const Attachment& a : files)
        if (!attachments_.contains(a)) attachments_ << a;
    rebuildAttachments();
    syncButton();
}

void Composer::pickFiles() {
    // the dialog runs its own event loop: the composer may be gone when it returns
    const QPointer<Composer> self(this);
    const QStringList paths = QFileDialog::getOpenFileNames(this, tr("Attach files"));
    if (self && !paths.isEmpty()) addFiles(paths);
}

// A chip per attached file: its name and size, and a button that removes it.
void Composer::rebuildAttachments() {
    while (QLayoutItem* item = attachRow_->takeAt(0)) {
        if (QWidget* w = item->widget()) {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }
    const Theme& t = theme();
    for (int i = 0; i < attachments_.size(); ++i) {
        const Attachment& a = attachments_[i];
        auto* chip = new QFrame(box_);
        chip->setObjectName(QStringLiteral("rk_attach_chip"));
        chip->setAttribute(Qt::WA_StyledBackground);
        chip->setStyleSheet(QStringLiteral("#rk_attach_chip { border: 1px solid %1; border-radius: 9px; background: %2; }")
                                .arg(t.line2.name(), t.bg2.name()));
        chip->setToolTip(a.path);
        auto* l = new QHBoxLayout(chip);
        l->setContentsMargins(8, 1, 2, 1);
        l->setSpacing(2);
        auto* label = new QLabel(QStringLiteral("\U0001F4CE %1  %2").arg(a.name, humanSize(a.size)), chip);
        label->setFont(t.uiSmall);
        l->addWidget(label);
        auto* remove = new QToolButton(chip);
        remove->setAutoRaise(true);
        remove->setText(QStringLiteral("\u00d7"));
        remove->setToolTip(tr("Remove this file"));
        remove->setCursor(Qt::PointingHandCursor);
        l->addWidget(remove);
        const Attachment which = a;
        connect(remove, &QToolButton::clicked, this, [this, which] {
            attachments_.removeAll(which);
            attachNote_->hide();
            // after the click returns: this button is one of the chips being rebuilt
            QMetaObject::invokeMethod(this, [this] {
                rebuildAttachments();
                syncButton();
            }, Qt::QueuedConnection);
        });
        attachRow_->addWidget(chip);
    }
    if (!attachments_.isEmpty()) attachRow_->addStretch(1);
}

void Composer::addImage(const QImage& source) {
    if (source.isNull() || !enabled_) return;
    constexpr int kMaxSide = 2048;
    QImage img = source;
    if (img.width() > kMaxSide || img.height() > kMaxSide)
        img = img.scaled(kMaxSide, kMaxSide, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    QByteArray bytes;
    QBuffer buf(&bytes);
    buf.open(QIODevice::WriteOnly);
    QString mime = QStringLiteral("image/png");
    if (!img.save(&buf, "PNG")) return;
    // a large screenshot: JPEG when the host's Qt can write it (an image plugin), else the PNG
    if (bytes.size() > 3 * 1024 * 1024) {
        QByteArray jpeg;
        QBuffer jb(&jpeg);
        jb.open(QIODevice::WriteOnly);
        if (img.convertToFormat(QImage::Format_RGB888).save(&jb, "JPEG", 85)) {
            bytes = jpeg;
            mime = QStringLiteral("image/jpeg");
        }
    }
    images_ << QJsonObject{{"type", "image"}, {"data", QString::fromLatin1(bytes.toBase64())}, {"mimeType", mime}};
    thumbs_ << QPixmap::fromImage(img.scaled(96, 96, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    rebuildImages();
    syncButton();
    edit_->setFocus();
}

// The thumbnails above the editor, each with a button that removes it.
void Composer::rebuildImages() {
    while (QLayoutItem* item = imageRow_->takeAt(0)) {
        if (QWidget* w = item->widget()) {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }
    const Theme& t = theme();
    for (int i = 0; i < thumbs_.size(); ++i) {
        auto* chip = new QFrame(box_);
        chip->setObjectName(QStringLiteral("rk_image_chip"));
        chip->setAttribute(Qt::WA_StyledBackground);
        chip->setStyleSheet(QStringLiteral("#rk_image_chip { border: 1px solid %1; border-radius: 4px; }").arg(t.line2.name()));
        auto* l = new QHBoxLayout(chip);
        l->setContentsMargins(2, 2, 2, 2);
        l->setSpacing(2);
        auto* thumb = new QLabel(chip);
        thumb->setPixmap(thumbs_[i].scaled(48, 48, Qt::KeepAspectRatio, Qt::SmoothTransformation));
        thumb->setToolTip(tr("Sent with your next message"));
        l->addWidget(thumb);
        auto* remove = new QToolButton(chip);
        remove->setAutoRaise(true);
        remove->setText(QStringLiteral("×"));
        remove->setToolTip(tr("Remove this image"));
        remove->setCursor(Qt::PointingHandCursor);
        l->addWidget(remove, 0, Qt::AlignTop);
        connect(remove, &QToolButton::clicked, this, [this, i] {
            if (i >= images_.size()) return;
            images_.removeAt(i);
            thumbs_.removeAt(i);
            // after the click returns: this button is one of the chips being rebuilt
            QMetaObject::invokeMethod(this, [this] {
                rebuildImages();
                syncButton();
            }, Qt::QueuedConnection);
        });
        imageRow_->addWidget(chip);
    }
    if (!thumbs_.isEmpty()) imageRow_->addStretch(1);
}

void Composer::setRunning(bool running) {
    if (running_ == running) return;
    running_ = running;
    syncPlaceholder();
    syncButton();
}

void Composer::setInputEnabled(bool enabled) {
    enabled_ = enabled;
    edit_->setReadOnly(!enabled);
    syncPlaceholder();
    syncButton();
}

void Composer::setPlaceholder(const QString& text) {
    placeholder_ = text;
    syncPlaceholder();
}

void Composer::setSuggestion(const QString& text) {
    if (suggestion_ == text) return;
    suggestion_ = text;
    syncPlaceholder();
    syncButton();
}

void Composer::syncPlaceholder() {
    const QString& text = suggesting() ? suggestion_ : placeholder_;
    if (edit_->placeholderText() == text) return;
    edit_->setPlaceholderText(text);
    edit_->syncHeight();
    edit_->viewport()->update();  // QPlainTextEdit does not repaint a changed placeholder while it has focus
}

void Composer::setModelLabel(const QString& label, const QString& tooltip) {
    model_->setText(QStringLiteral("\u2699 ") + label + QStringLiteral("  \u25BE"));
    model_->setToolTip(tooltip);
}

void Composer::setMode(const QString& mode) {
    mode_->setVisible(!mode.isEmpty());
    if (!mode.isEmpty()) mode_->setText(mode + QStringLiteral("  \u00d7"));
    mode_->setToolTip(tr("Leave %1 mode (stops the run)").arg(mode));
}

void Composer::setQueue(const QStringList& queued) {
    while (QLayoutItem* item = queueBox_->takeAt(0)) {
        if (QWidget* w = item->widget()) {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }
    const Theme& t = theme();
    for (int i = 0; i < queued.size(); ++i) {
        auto* row = new QFrame(this);
        row->setObjectName(QStringLiteral("rk_queued"));
        row->setAttribute(Qt::WA_StyledBackground);
        row->setToolTip(tr("The agent reads this at its next step. A long tool or a running subagent delays it: "
                           "Send now stops the current step and sends it at once."));
        auto* l = new QHBoxLayout(row);
        l->setContentsMargins(8, 2, 4, 2);
        auto* tag = new QLabel(i == 0 ? QStringLiteral("QUEUED %1").arg(queued.size()) : QString(), row);
        tag->setObjectName(QStringLiteral("rk_queued_tag"));
        tag->setMinimumWidth(QFontMetrics(t.uiSmall).horizontalAdvance(QStringLiteral("QUEUED 99")));
        tag->setFont(t.uiSmall);
        l->addWidget(tag);
        auto* text = new QLabel(row);
        text->setText(QFontMetrics(t.ui).elidedText(queued[i].simplified(), Qt::ElideRight, 600));
        l->addWidget(text, 1);
        auto* now = new QToolButton(row);
        now->setText(tr("Send now"));
        now->setToolTip(tr("Stop what the agent is doing and send this message now"));
        now->setCursor(Qt::PointingHandCursor);
        connect(now, &QToolButton::clicked, this, [this, i] { Q_EMIT sendQueuedNow(i); });
        l->addWidget(now);
        auto* x = new QToolButton(row);
        x->setText(QStringLiteral("\u00d7"));
        x->setToolTip(tr("Remove from the queue"));
        x->setCursor(Qt::PointingHandCursor);
        connect(x, &QToolButton::clicked, this, [this, i] { Q_EMIT removeQueued(i); });
        l->addWidget(x);
        queueBox_->addWidget(row);
    }
}

QString Composer::text() const { return edit_->toPlainText().trimmed(); }

void Composer::setText(const QString& text) {
    // read-only while a card waits for its buttons: text put there could not be edited or sent
    if (!enabled_) return;
    edit_->setPlainText(text);
    edit_->moveCursor(QTextCursor::End);
    edit_->setFocus();
}

ComposerDraft Composer::takeDraft() {
    ComposerDraft d{edit_->toPlainText(), std::exchange(images_, {}), std::exchange(thumbs_, {}), std::exchange(attachments_, {})};
    edit_->clear();
    historyPos_ = -1;
    if (slash_) slash_->dismiss();
    if (mention_) mention_->dismiss();
    attachNote_->hide();
    rebuildImages();
    rebuildAttachments();
    syncButton();
    return d;
}

void Composer::restoreDraft(ComposerDraft draft) {
    edit_->setPlainText(draft.text);
    edit_->moveCursor(QTextCursor::End);
    images_ = std::move(draft.images);
    thumbs_ = std::move(draft.thumbs);
    attachments_ = std::move(draft.attachments);
    rebuildImages();
    rebuildAttachments();
    syncButton();
}

void Composer::focusInput() { edit_->setFocus(); }

QWidget* Composer::modelButton() const { return model_; }

void Composer::syncButton() {
    const bool empty = edit_->toPlainText().trimmed().isEmpty() && images_.isEmpty() && attachments_.isEmpty();
    const bool stop = running_ && empty;
    send_->setText(stop ? QStringLiteral("\u25A0") : QStringLiteral("\u2191"));
    send_->setToolTip(stop ? tr("Stop (Esc)") : running_ ? tr("Queue this message") : tr("Send (Enter)"));
    send_->setProperty("rkStop", stop);
    send_->setEnabled(stop || (enabled_ && !empty));
    send_->style()->unpolish(send_);
    send_->style()->polish(send_);
    hint_->setText(!enabled_ ? QString()  // the placeholder says why
                   : running_ ? tr("typing queues a message")
                   : suggesting() && edit_->document()->isEmpty() ? tr("Tab to use")
                              : tr("\u21B5 send \u00b7 \u21E7\u21B5 newline \u00b7 / commands \u00b7 paste images"));
}

void Composer::restyle() {
    const Theme& t = theme();
    auto c = [](const QColor& col) { return col.name(QColor::HexArgb); };
    setStyleSheet(
        QStringLiteral(
            "#rk_composer { background: %1; border-top: 1px solid %2; }"
            "#rk_composer_box { background: %3; border: 1px solid %4; border-radius: 8px; }"
            "#rk_composer_box[rkFocus=\"true\"] { border-color: %5; }"
            "#rk_input { background: transparent; border: none; color: %6; selection-background-color: %7; }"
            "#rk_model_pill { border: 1px solid %4; border-radius: 10px; padding: 1px 8px; color: %6; background: %1; }"
            "#rk_model_pill:hover { background: %8; }"
            "#rk_mode_chip { border: 1px solid %9; border-radius: 10px; padding: 1px 8px; color: %5; background: %10; }"
            "#rk_hint { color: %11; }"
            "#rk_attach_note { color: %13; }"
            "#rk_send { border: none; border-radius: 13px; background: %5; color: %12; font-weight: bold; }"
            "#rk_send:disabled { background: %8; color: %11; }"
            "#rk_send[rkStop=\"true\"] { background: %13; color: white; }"
            "#rk_queued { background: %3; border: 1px dashed %4; border-radius: 6px; }"
            "#rk_queued_tag { color: %5; font-weight: bold; }")
            .arg(c(t.bg), c(t.line), c(t.bg), c(t.line2), c(t.accent), c(t.fg), c(t.selection), c(t.bg3), c(t.userLine))
            .arg(c(t.accentSoft), c(t.fg3), c(t.accentFg), c(t.err)));
    hint_->setFont(t.uiSmall);
    model_->setFont(t.uiSmall);
    mode_->setFont(t.uiSmall);
}

}  // namespace rk::ui
