#include "common/ui/artifacts/ArtifactsPage.h"

#include <QClipboard>
#include <QDateTime>
#include <QDesktopServices>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QResizeEvent>
#include <QSplitter>
#include <QStackedWidget>
#include <QTextBrowser>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

#include "common/agent/ArtifactStore.h"
#include "common/agent/Databases.h"
#include "common/agent/DbContext.h"
#include "common/tools/Tool.h"
#include "common/ui/Syntax.h"
#include "common/ui/Theme.h"
#include "common/util/ModuleLifetime.h"

namespace rk::ui {

namespace {

constexpr int kSideBySideWidth = 640;
constexpr qint64 kShownText = 2 * 1024 * 1024;  // the viewer reads at most this much of a text artifact
constexpr qint64 kShownBytes = 1024 * 1024;     // and of a binary one
constexpr qint64 kCopyLimit = 8 * 1024 * 1024;

// The first `limit` bytes; *whole says whether that is all of it.
QByteArray head(const QString& file, qint64 limit, bool* whole) {
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly)) {
        *whole = true;
        return {};
    }
    const QByteArray data = f.read(limit);
    *whole = f.size() <= limit;
    return data;
}

bool isMarkdown(const SavedArtifact& a) {
    const QString suffix = QFileInfo(a.name).suffix().toLower();
    return suffix == QLatin1String("md") || suffix == QLatin1String("markdown") || (a.kind == QLatin1String("report") && suffix.isEmpty());
}

QString languageOf(const SavedArtifact& a) {
    const QString byName = languageForPath(a.name);
    if (!byName.isEmpty()) return byName;
    return a.kind == QLatin1String("yara") ? kLanguageYara : kLanguagePlain;
}

}  // namespace

ArtifactsPage::ArtifactsPage(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("rk_artifacts"));
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    auto* bar = new QWidget(this);
    auto* row = new QHBoxLayout(bar);
    row->setContentsMargins(6, 3, 6, 3);
    auto* back = new QToolButton(bar);
    back->setText(QStringLiteral("\u2039 ") + tr("Chat"));
    back->setCursor(Qt::PointingHandCursor);
    row->addWidget(back);
    auto* title = new QLabel(tr("Artifacts"), bar);
    QFont f = theme().ui;
    f.setWeight(QFont::DemiBold);
    title->setFont(f);
    row->addWidget(title);
    row->addStretch(1);
    search_ = new QLineEdit(bar);
    search_->setObjectName(QStringLiteral("artifactsSearch"));
    search_->setPlaceholderText(tr("Search artifacts"));
    search_->setClearButtonEnabled(true);
    search_->setMaximumWidth(260);
    row->addWidget(search_, 1);
    layout->addWidget(bar);

    body_ = new QStackedWidget(this);
    empty_ = new QLabel(tr("No artifacts yet. Reports, YARA rules, scripts, configurations and payloads the agent saves "
                           "for this database show here, ready to copy or export."),
                        body_);
    empty_->setObjectName(QStringLiteral("artifactsEmpty"));
    empty_->setWordWrap(true);
    empty_->setAlignment(Qt::AlignCenter);
    empty_->setMargin(24);
    body_->addWidget(empty_);

    split_ = new QSplitter(Qt::Horizontal, body_);
    split_->setChildrenCollapsible(false);
    list_ = new QListWidget(split_);
    list_->setObjectName(QStringLiteral("artifactsList"));
    list_->setSelectionMode(QAbstractItemView::SingleSelection);
    split_->addWidget(list_);

    auto* pane = new QWidget(split_);
    auto* col = new QVBoxLayout(pane);
    col->setContentsMargins(8, 4, 8, 6);
    meta_ = new QLabel(pane);
    meta_->setObjectName(QStringLiteral("artifactsMeta"));
    meta_->setWordWrap(true);
    meta_->setTextFormat(Qt::RichText);
    meta_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    col->addWidget(meta_);
    viewer_ = new QStackedWidget(pane);
    markdown_ = new QTextBrowser(viewer_);
    markdown_->setObjectName(QStringLiteral("artifactsMarkdown"));
    // a report's links and images stay inert: it may quote what the sample contains
    markdown_->setOpenLinks(false);
    markdown_->setOpenExternalLinks(false);
    viewer_->addWidget(markdown_);
    code_ = new QPlainTextEdit(viewer_);
    code_->setObjectName(QStringLiteral("artifactsCode"));
    code_->setReadOnly(true);
    code_->setLineWrapMode(QPlainTextEdit::NoWrap);
    highlighter_ = new CodeHighlighter(code_->document(), kLanguagePlain);
    viewer_->addWidget(code_);
    hex_ = new QPlainTextEdit(viewer_);
    hex_->setObjectName(QStringLiteral("artifactsHex"));
    hex_->setReadOnly(true);
    hex_->setLineWrapMode(QPlainTextEdit::NoWrap);
    viewer_->addWidget(hex_);
    col->addWidget(viewer_, 1);

    auto* actions = new QHBoxLayout;
    copy_ = new QPushButton(tr("Copy"), pane);
    copy_->setObjectName(QStringLiteral("artifactsCopy"));
    export_ = new QPushButton(tr("Export\u2026"), pane);
    export_->setObjectName(QStringLiteral("artifactsExport"));
    reveal_ = new QPushButton(tr("Show in folder"), pane);
    reveal_->setObjectName(QStringLiteral("artifactsReveal"));
    open_ = new QPushButton(tr("Open in a new tab"), pane);
    open_->setObjectName(QStringLiteral("artifactsOpen"));
    open_->setToolTip(tr("Open these bytes as a file of their own in a new tab, to analyze them"));
    delete_ = new QPushButton(tr("Delete"), pane);
    delete_->setObjectName(QStringLiteral("artifactsDelete"));
    for (QPushButton* b : {copy_, export_, reveal_, open_}) actions->addWidget(b);
    actions->addStretch(1);
    actions->addWidget(delete_);
    col->addLayout(actions);
    split_->addWidget(pane);
    split_->setStretchFactor(0, 2);
    split_->setStretchFactor(1, 3);
    body_->addWidget(split_);
    layout->addWidget(body_, 1);

    connect(back, &QToolButton::clicked, this, &ArtifactsPage::backRequested);
    connect(search_, &QLineEdit::textChanged, this, &ArtifactsPage::refresh);
    connect(list_, &QListWidget::currentItemChanged, this, &ArtifactsPage::showSelected);
    connect(copy_, &QPushButton::clicked, this, [this] {
        const auto a = db_ ? db_->artifactStore->get(selectedId()) : std::nullopt;
        if (!a || a->size > kCopyLimit) return;
        bool whole = false;
        const QByteArray data = head(a->file, kCopyLimit, &whole);
        if (!SavedArtifact::looksBinary(data)) QGuiApplication::clipboard()->setText(QString::fromUtf8(data));
    });
    connect(export_, &QPushButton::clicked, this, &ArtifactsPage::exportSelected);
    connect(reveal_, &QPushButton::clicked, this, [this] {
        const auto a = db_ ? db_->artifactStore->get(selectedId()) : std::nullopt;
        if (a) QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(a->file).absolutePath()));
    });
    connect(open_, &QPushButton::clicked, this, &ArtifactsPage::openInHost);
    connect(delete_, &QPushButton::clicked, this, &ArtifactsPage::deleteSelected);
    connect(&ThemeNotifier::instance(), &ThemeNotifier::changed, this, [this] {
        restyle();
        highlighter_->rehighlight();
    });
    restyle();
    refresh();
}

ArtifactsPage::~ArtifactsPage() {
    if (openToken_) openToken_->cancel();
}

void ArtifactsPage::setDatabase(std::shared_ptr<DbContext> db) {
    if (db == db_) return;
    disconnect(storeConn_);
    if (openToken_) openToken_->cancel();
    openToken_.reset();
    db_ = std::move(db);
    if (db_ && db_->artifactStore)
        if (ChangeNotifier* n = db_->artifactStore->notifier()) storeConn_ = connect(n, &ChangeNotifier::changed, this, &ArtifactsPage::refresh);
    refresh();
}

QString ArtifactsPage::selectedId() const {
    const QListWidgetItem* it = list_->currentItem();
    return it ? it->data(Qt::UserRole).toString() : QString();
}

QString ArtifactsPage::viewerKind() const {
    if (viewer_->currentWidget() == markdown_) return QStringLiteral("text");
    if (viewer_->currentWidget() == code_) return QStringLiteral("code");
    return QStringLiteral("hex");
}

void ArtifactsPage::selectArtifact(const QString& id) {
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < list_->count(); ++i)
            if (list_->item(i)->data(Qt::UserRole).toString() == id) {
                list_->setCurrentRow(i);
                return;
            }
        search_->clear();  // hidden by the search
    }
}

void ArtifactsPage::refresh() {
    const QList<SavedArtifact> all = db_ && db_->artifactStore ? db_->artifactStore->list() : QList<SavedArtifact>{};
    Q_EMIT countChanged(int(all.size()));
    const QString keep = selectedId();
    const QString q = search_->text().trimmed().toLower();
    const QSignalBlocker block(list_);
    list_->clear();
    int keepRow = -1;
    for (const SavedArtifact& a : all) {
        if (!q.isEmpty() && !(a.id + QLatin1Char(' ') + a.name + QLatin1Char(' ') + a.kind + QLatin1Char(' ') + a.description).toLower().contains(q))
            continue;
        auto* it = new QListWidgetItem(QStringLiteral("\u25A4 %1  %2  %3\n%4").arg(a.id, a.kind, humanSize(a.size), a.name), list_);
        it->setData(Qt::UserRole, a.id);
        it->setToolTip(a.description);
        if (a.id == keep) keepRow = list_->count() - 1;
    }
    body_->setCurrentIndex(all.isEmpty() ? 0 : 1);
    if (list_->count()) list_->setCurrentRow(keepRow >= 0 ? keepRow : 0);
    showSelected();
}

void ArtifactsPage::showSelected() {
    const std::optional<SavedArtifact> a = db_ && db_->artifactStore ? db_->artifactStore->get(selectedId()) : std::nullopt;
    for (QPushButton* b : {copy_, export_, reveal_, open_, delete_}) b->setEnabled(bool(a));
    if (!a) {
        meta_->clear();
        code_->clear();
        hex_->clear();
        markdown_->clear();
        return;
    }
    const Theme& t = theme();
    auto esc = [](const QString& s) { return s.toHtmlEscaped(); };
    QStringList facts{esc(a->kind), humanSize(a->size)};
    if (a->address) facts << QStringLiteral("<span style='color:%1;font-family:monospace'>%2</span>").arg(t.addr.name(), hex(*a->address));
    if (!a->findingIds.isEmpty()) facts << tr("supports %1").arg(esc(a->findingIds.join(QStringLiteral(", "))));
    if (a->createdAt) facts << QDateTime::fromMSecsSinceEpoch(a->createdAt).toString(QStringLiteral("yyyy-MM-dd HH:mm"));
    meta_->setText(QStringLiteral("<b>%1</b> &nbsp;<span style='font-family:monospace'>%2</span><br><span style='color:%3'>%4</span>"
                                  "<br><span style='color:%3;font-family:monospace'>sha256 %5</span>%6")
                       .arg(esc(a->id), esc(a->name), t.fg2.name(), facts.join(QStringLiteral(" &middot; ")), esc(a->sha256),
                            a->description.isEmpty() ? QString() : QStringLiteral("<br>") + esc(a->description)));

    bool whole = false;
    QByteArray data = head(a->file, kShownText, &whole);
    const bool binary = SavedArtifact::looksBinary(data);
    copy_->setEnabled(!binary && a->size <= kCopyLimit);
    open_->setVisible(binary && databases::canOpenTab());
    if (binary) {
        data.truncate(kShownBytes);
        QString dump = hexDump(data, 0);
        if (a->size > data.size())
            dump += tr("\n(the first %1 of %2: export it to see the rest)").arg(humanSize(data.size()), humanSize(a->size));
        hex_->setPlainText(dump);
        viewer_->setCurrentWidget(hex_);
        return;
    }
    QString text = QString::fromUtf8(data);
    if (!whole) text += tr("\n\n(the first %1 of %2: export it to see the rest)").arg(humanSize(data.size()), humanSize(a->size));
    if (isMarkdown(*a)) {
        markdown_->setMarkdown(text);
        viewer_->setCurrentWidget(markdown_);
        return;
    }
    highlighter_->setLanguage(languageOf(*a));
    code_->setPlainText(text);
    viewer_->setCurrentWidget(code_);
}

void ArtifactsPage::exportSelected() {
    const auto a = db_ ? db_->artifactStore->get(selectedId()) : std::nullopt;
    if (!a) return;
    // the dialog runs its own event loop: this page may be gone when it returns
    const QPointer<ArtifactsPage> self(this);
    const QString to = QFileDialog::getSaveFileName(this, tr("Export %1").arg(a->name), QDir::home().filePath(a->name));
    if (!self || to.isEmpty()) return;
    if (QFileInfo::exists(to) && !QFile::remove(to)) {
        QMessageBox::warning(this, tr("Export"), tr("Cannot replace %1.").arg(to));
        return;
    }
    if (!QFile::copy(a->file, to)) QMessageBox::warning(this, tr("Export"), tr("Cannot write %1.").arg(to));
}

void ArtifactsPage::deleteSelected() {
    const QString id = selectedId();
    if (!db_ || id.isEmpty()) return;
    const std::weak_ptr<DbContext> asked = db_;
    const QPointer<ArtifactsPage> self(this);
    const auto answer = QMessageBox::question(this, tr("Delete artifact"), tr("Delete %1 and its file?").arg(id));
    const std::shared_ptr<DbContext> db = asked.lock();
    if (!self || answer != QMessageBox::Yes || !db || db != db_ || !db->artifactStore) return;
    db->artifactStore->remove(id);
}

// The host opens the file and waits until its tab shows: a worker does it, and the answer comes back here if this
// page is still around and on the same database.
void ArtifactsPage::openInHost() {
    const auto a = db_ ? db_->artifactStore->get(selectedId()) : std::nullopt;
    if (!a || !databases::canOpenTab() || openToken_) return;
    auto token = std::make_shared<CancelToken>();
    openToken_ = token;
    open_->setEnabled(false);
    const QPointer<ArtifactsPage> self(this);
    const QString file = a->file;
    spawnThread([self, token, file] {
        QString error;
        const std::shared_ptr<DbContext> opened = databases::openTab(file, token, &error);
        const bool ok = bool(opened);
        QMetaObject::invokeMethod(uiAnchor(), [self, token, ok, error] {
            if (!self || self->openToken_ != token) return;
            self->openToken_.reset();
            self->open_->setEnabled(true);
            if (!ok && !token->cancelled())
                QMessageBox::warning(self, tr("Open in a new tab"), tr("It could not be opened: %1").arg(error));
        }, Qt::QueuedConnection);
    });
}

void ArtifactsPage::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    split_->setOrientation(event->size().width() < kSideBySideWidth ? Qt::Vertical : Qt::Horizontal);
}

void ArtifactsPage::restyle() {
    const Theme& t = theme();
    QFont mono = t.mono;
    code_->setFont(mono);
    hex_->setFont(mono);
    setStyleSheet(QStringLiteral("#artifactsList { background: %1; border: none; }"
                                 "#artifactsList::item { padding: 6px 4px; border-bottom: 1px solid %2; }"
                                 "#artifactsList::item:selected { background: %3; color: %4; }"
                                 "#artifactsCode, #artifactsHex { background: %5; border: 1px solid %2; }"
                                 "#artifactsEmpty { color: %6; }")
                      .arg(t.bg.name(), t.line.name(), t.accentSoft.name(), t.fg.name(), t.codeBg.name(), t.fg3.name()));
}

}  // namespace rk::ui
