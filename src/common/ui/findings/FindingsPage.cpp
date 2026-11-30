#include "common/ui/findings/FindingsPage.h"

#include <QButtonGroup>
#include <QDateTime>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QResizeEvent>
#include <QSplitter>
#include <QStackedWidget>
#include <QTextBrowser>
#include <QToolButton>
#include <QVBoxLayout>

#include "common/agent/DbContext.h"
#include "common/agent/FindingVerifier.h"
#include "common/agent/Notebook.h"
#include "common/tools/Tool.h"
#include "common/ui/Theme.h"

namespace rk::ui {

namespace {

constexpr int kSideBySideWidth = 640;  // narrower (a sidebar): the detail goes under the list

struct StatusInfo {
    const char* key;
    const char* label;
};
constexpr StatusInfo kStatuses[] = {{"", "All"}, {"draft", "Draft"}, {"verifying", "Verifying"}, {"verified", "Verified"}, {"rejected", "Rejected"}};

QColor statusColor(const QString& status) {
    const Theme& t = theme();
    if (status == QLatin1String("verified")) return t.ok;
    if (status == QLatin1String("rejected")) return t.err;
    if (status == QLatin1String("verifying")) return t.accent;
    return t.fg3;
}

QString glyph(const QString& status) {
    if (status == QLatin1String("verified")) return QStringLiteral("\u2713");
    if (status == QLatin1String("rejected")) return QStringLiteral("\u2715");
    if (status == QLatin1String("verifying")) return QStringLiteral("\u25D0");
    return QStringLiteral("\u25CB");
}

QString when(qint64 ms) { return ms ? QDateTime::fromMSecsSinceEpoch(ms).toString(QStringLiteral("yyyy-MM-dd HH:mm")) : QString(); }

}  // namespace

FindingsPage::FindingsPage(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("rk_findings"));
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
    auto* title = new QLabel(tr("Findings"), bar);
    QFont f = theme().ui;
    f.setWeight(QFont::DemiBold);
    title->setFont(f);
    row->addWidget(title);
    row->addStretch(1);
    search_ = new QLineEdit(bar);
    search_->setObjectName(QStringLiteral("findingsSearch"));
    search_->setPlaceholderText(tr("Search findings"));
    search_->setClearButtonEnabled(true);
    search_->setMaximumWidth(260);
    row->addWidget(search_, 1);
    layout->addWidget(bar);

    auto* chips = new QWidget(this);
    auto* chipRow = new QHBoxLayout(chips);
    chipRow->setContentsMargins(6, 0, 6, 4);
    chipRow->setSpacing(4);
    filters_ = new QButtonGroup(this);
    filters_->setExclusive(true);
    for (const StatusInfo& s : kStatuses) {
        auto* b = new QToolButton(chips);
        b->setObjectName(QStringLiteral("findingsFilter_") + (s.key[0] ? QLatin1String(s.key) : QLatin1String("all")));
        b->setCheckable(true);
        b->setChecked(!s.key[0]);
        b->setCursor(Qt::PointingHandCursor);
        b->setProperty("status", QString::fromLatin1(s.key));
        filters_->addButton(b);
        filterButtons_ << b;
        chipRow->addWidget(b);
    }
    chipRow->addStretch(1);
    layout->addWidget(chips);

    body_ = new QStackedWidget(this);
    empty_ = new QLabel(tr("No findings yet. When the agent establishes something about this binary (what a function "
                           "does, a structure, a key, an IOC) it records it here, and a separate read-only agent checks "
                           "it against the binary."),
                        body_);
    empty_->setObjectName(QStringLiteral("findingsEmpty"));
    empty_->setWordWrap(true);
    empty_->setAlignment(Qt::AlignCenter);
    empty_->setMargin(24);
    body_->addWidget(empty_);

    split_ = new QSplitter(Qt::Horizontal, body_);
    split_->setChildrenCollapsible(false);
    list_ = new QListWidget(split_);
    list_->setObjectName(QStringLiteral("findingsList"));
    list_->setWordWrap(true);
    list_->setUniformItemSizes(false);
    list_->setSelectionMode(QAbstractItemView::SingleSelection);
    split_->addWidget(list_);
    auto* detailPane = new QWidget(split_);
    auto* detailCol = new QVBoxLayout(detailPane);
    detailCol->setContentsMargins(8, 4, 8, 6);
    detail_ = new QTextBrowser(detailPane);
    detail_->setObjectName(QStringLiteral("findingsDetail"));
    detail_->setOpenLinks(false);
    detail_->setFrameShape(QFrame::NoFrame);
    detailCol->addWidget(detail_, 1);
    auto* actions = new QHBoxLayout;
    jump_ = new QPushButton(tr("Jump to address"), detailPane);
    jump_->setObjectName(QStringLiteral("findingsJump"));
    recheck_ = new QPushButton(tr("Check again"), detailPane);
    recheck_->setObjectName(QStringLiteral("findingsRecheck"));
    recheck_->setToolTip(tr("A read-only agent re-reads the binary and confirms or rejects this finding."));
    delete_ = new QPushButton(tr("Delete"), detailPane);
    delete_->setObjectName(QStringLiteral("findingsDelete"));
    actions->addWidget(jump_);
    actions->addWidget(recheck_);
    actions->addStretch(1);
    actions->addWidget(delete_);
    detailCol->addLayout(actions);
    split_->addWidget(detailPane);
    split_->setStretchFactor(0, 2);
    split_->setStretchFactor(1, 3);
    body_->addWidget(split_);
    layout->addWidget(body_, 1);

    connect(back, &QToolButton::clicked, this, &FindingsPage::backRequested);
    connect(search_, &QLineEdit::textChanged, this, &FindingsPage::refresh);
    connect(filters_, &QButtonGroup::buttonClicked, this, [this](QAbstractButton* b) {
        status_ = b->property("status").toString();
        refresh();
    });
    connect(list_, &QListWidget::currentItemChanged, this, &FindingsPage::showDetail);
    connect(jump_, &QPushButton::clicked, this, [this] {
        const auto f = db_ ? db_->notebook->get(selectedId()) : std::nullopt;
        if (f && f->address) Q_EMIT navigateRequested(*f->address);
    });
    connect(recheck_, &QPushButton::clicked, this, [this] {
        if (db_ && !selectedId().isEmpty()) db_->verifier->enqueue(selectedId());
    });
    connect(delete_, &QPushButton::clicked, this, [this] {
        const QString id = selectedId();
        if (!db_ || id.isEmpty()) return;
        if (QMessageBox::question(this, tr("Delete finding"), tr("Delete %1 from this database's notebook?").arg(id)) != QMessageBox::Yes)
            return;
        db_->notebook->remove(id);
    });
    connect(&ThemeNotifier::instance(), &ThemeNotifier::changed, this, [this] {
        restyle();
        refresh();  // the status colours
    });
    restyle();
    refresh();
}

void FindingsPage::setDatabase(std::shared_ptr<DbContext> db) {
    if (db == db_) return;
    disconnect(notebookConn_);
    db_ = std::move(db);
    if (db_ && db_->notebook) notebookConn_ = connect(db_->notebook->notifier(), &NotebookNotifier::changed, this, &FindingsPage::refresh);
    refresh();
}

QString FindingsPage::selectedId() const {
    const QListWidgetItem* it = list_->currentItem();
    return it ? it->data(Qt::UserRole).toString() : QString();
}

void FindingsPage::selectFinding(const QString& id) {
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < list_->count(); ++i)
            if (list_->item(i)->data(Qt::UserRole).toString() == id) {
                list_->setCurrentRow(i);
                return;
            }
        // hidden by the filters: show everything once
        status_.clear();
        filterButtons_.first()->setChecked(true);
        search_->clear();
        refresh();
    }
}

void FindingsPage::refresh() {
    const QList<NotebookFinding> all = db_ && db_->notebook ? db_->notebook->list() : QList<NotebookFinding>{};
    QHash<QString, int> counts;
    for (const NotebookFinding& f : all) ++counts[f.status];
    for (QToolButton* b : std::as_const(filterButtons_)) {
        const QString s = b->property("status").toString();
        const int n = s.isEmpty() ? int(all.size()) : counts.value(s);
        QString label;
        for (const StatusInfo& info : kStatuses)
            if (s == QLatin1String(info.key)) label = tr(info.label);
        b->setText(QStringLiteral("%1 %2").arg(label).arg(n));
    }
    Q_EMIT countChanged(counts.value(QStringLiteral("draft")) + counts.value(QStringLiteral("verifying")));

    const QString keep = selectedId();
    const QList<NotebookFinding> shown = db_ && db_->notebook ? db_->notebook->list(status_, search_->text()) : QList<NotebookFinding>{};
    const QSignalBlocker block(list_);
    list_->clear();
    int keepRow = -1;
    for (const NotebookFinding& f : shown) {
        QString where = f.address ? hex(*f.address) : QString();
        if (!f.functionName.isEmpty()) where += (where.isEmpty() ? QString() : QStringLiteral("  ")) + f.functionName;
        auto* it = new QListWidgetItem(QStringLiteral("%1 %2  %3%4\n%5")
                                           .arg(glyph(f.status), f.id, f.category, where.isEmpty() ? QString() : QStringLiteral("  ") + where,
                                                f.summary.simplified()),
                                       list_);
        it->setData(Qt::UserRole, f.id);
        it->setForeground(f.status == QLatin1String("rejected") ? statusColor(f.status) : theme().fg);
        it->setToolTip(f.status);
        if (f.id == keep) keepRow = list_->count() - 1;
    }
    body_->setCurrentIndex(all.isEmpty() ? 0 : 1);
    if (list_->count()) list_->setCurrentRow(keepRow >= 0 ? keepRow : 0);
    showDetail();
}

void FindingsPage::showDetail() {
    const std::optional<NotebookFinding> f = db_ && db_->notebook ? db_->notebook->get(selectedId()) : std::nullopt;
    jump_->setEnabled(f && f->address);
    recheck_->setEnabled(f && f->status != QLatin1String("verifying"));
    delete_->setEnabled(bool(f));
    if (!f) {
        detail_->setHtml(QString());
        return;
    }
    const Theme& t = theme();
    auto esc = [](const QString& s) { return s.toHtmlEscaped(); };
    QString h;
    h += QStringLiteral("<p><span style='color:%1;font-weight:600'>%2 %3</span> &nbsp;<b>%4</b> &nbsp;<span style='color:%5'>%6</span></p>")
             .arg(statusColor(f->status).name(), glyph(f->status), esc(f->status), esc(f->id), t.fg3.name(), esc(f->category));
    h += QStringLiteral("<p style='font-size:larger'>%1</p>").arg(esc(f->summary));
    QStringList facts;
    if (f->address) facts << QStringLiteral("<span style='color:%1;font-family:monospace'>%2</span>").arg(t.addr.name(), hex(*f->address));
    if (!f->functionName.isEmpty()) facts << QStringLiteral("<span style='font-family:monospace'>%1</span>").arg(esc(f->functionName));
    facts << tr("agent's confidence %1").arg(QString::number(f->confidence, 'f', 2));
    if (f->createdAt) facts << tr("recorded %1").arg(when(f->createdAt));
    h += QStringLiteral("<p style='color:%1'>%2</p>").arg(t.fg2.name(), facts.join(QStringLiteral(" &middot; ")));
    if (!f->evidence.isEmpty())
        h += QStringLiteral("<p style='color:%1'>%2</p><pre style='background:%3'>%4</pre>")
                 .arg(t.fg3.name(), tr("Evidence"), t.codeBg.name(), esc(f->evidence));
    if (!f->verdictReason.isEmpty() || f->verifiedAt) {
        QStringList v;
        if (!f->verdictModel.isEmpty()) v << esc(f->verdictModel);
        if (f->verdictConfidence > 0) v << tr("confidence %1").arg(QString::number(f->verdictConfidence, 'f', 2));
        if (f->verifiedAt) v << when(f->verifiedAt);
        h += QStringLiteral("<p style='color:%1'>%2%3</p><p style='color:%4'>%5</p>")
                 .arg(t.fg3.name(), tr("Verifier"), v.isEmpty() ? QString() : QStringLiteral(" &middot; ") + v.join(QStringLiteral(" &middot; ")),
                      (f->status == QLatin1String("rejected") ? t.err : t.fg).name(), esc(f->verdictReason));
    }
    detail_->setHtml(h);
}

void FindingsPage::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    split_->setOrientation(event->size().width() < kSideBySideWidth ? Qt::Vertical : Qt::Horizontal);
}

void FindingsPage::restyle() {
    const Theme& t = theme();
    setStyleSheet(QStringLiteral("#rk_findings QToolButton { color: %1; border: none; border-radius: 9px; padding: 2px 9px; }"
                                 "#rk_findings QToolButton:hover { background: %2; }"
                                 "#rk_findings QToolButton:checked { background: %3; color: %4; }"
                                 "#findingsList { background: %5; border: none; }"
                                 "#findingsList::item { padding: 6px 4px; border-bottom: 1px solid %6; }"
                                 "#findingsList::item:selected { background: %3; color: %4; }"
                                 "#findingsEmpty { color: %7; }")
                      .arg(t.fg2.name(), t.bg3.name(), t.accentSoft.name(), t.fg.name(), t.bg.name(), t.line.name(), t.fg3.name()));
}

}  // namespace rk::ui
