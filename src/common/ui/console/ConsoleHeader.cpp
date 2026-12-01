#include "common/ui/console/ConsoleHeader.h"

#include <QAction>
#include <QHBoxLayout>
#include <QKeySequence>
#include <QMenu>
#include <QResizeEvent>
#include <QToolButton>

#include "common/ui/Theme.h"

namespace rk::ui {

ConsoleHeader::ConsoleHeader(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("rk_header"));
    setAttribute(Qt::WA_StyledBackground);
    auto* row = new QHBoxLayout(this);
    row->setContentsMargins(6, 3, 6, 3);
    row->setSpacing(2);

    title_ = new QToolButton(this);
    title_->setObjectName(QStringLiteral("rk_title"));
    title_->setCursor(Qt::PointingHandCursor);
    title_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    title_->setIconSize(QSize(14, 14));
    title_->setToolTip(tr("Switch chat"));
    title_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    row->addWidget(title_, 0);
    row->addStretch(1);

    for (int i = 0; i < kHeaderPages; ++i) {
        auto* b = new QToolButton(this);
        b->setObjectName(QStringLiteral("rk_page_%1").arg(i));
        b->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        b->setIconSize(QSize(12, 12));
        b->setCursor(Qt::PointingHandCursor);
        b->setToolTip(pageTip(HeaderPage(i)));
        b->hide();  // until a database shows
        row->addWidget(b);
        connect(b, &QToolButton::clicked, this, [this, i] { Q_EMIT pageRequested(HeaderPage(i)); });
        pages_[size_t(i)].button = b;
    }
    mcp_ = new QToolButton(this);
    mcp_->setObjectName(QStringLiteral("rk_mcp"));
    mcp_->setCursor(Qt::PointingHandCursor);
    mcp_->hide();
    row->addWidget(mcp_);
    full_ = new QToolButton(this);
    full_->setIconSize(QSize(12, 12));
    full_->setCursor(Qt::PointingHandCursor);
    full_->hide();
    row->addWidget(full_);
    palette_ = new QToolButton(this);
    palette_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    palette_->setIconSize(QSize(12, 12));
    palette_->setToolTip(tr("Commands (Ctrl+K)"));
    palette_->setCursor(Qt::PointingHandCursor);
    row->addWidget(palette_);
    add_ = new QToolButton(this);
    add_->setText(QStringLiteral("+"));
    add_->setToolTip(tr("New chat"));
    add_->setCursor(Qt::PointingHandCursor);
    row->addWidget(add_);
    more_ = new QToolButton(this);
    more_->setText(QStringLiteral("\u22EF"));
    more_->setToolTip(tr("More"));
    more_->setCursor(Qt::PointingHandCursor);
    more_->setPopupMode(QToolButton::InstantPopup);
    row->addWidget(more_);

    menu_ = new QMenu(this);
    chatActions_ << menu_->addAction(tr("Fork chat"), this, &ConsoleHeader::forkRequested);
    chatActions_ << menu_->addAction(tr("Rename chat\u2026"), this, &ConsoleHeader::renameRequested);
    chatActions_ << menu_->addAction(tr("Export as Markdown\u2026"), this, &ConsoleHeader::exportRequested);
    chatActions_ << menu_->addAction(tr("Export as HTML"), this, &ConsoleHeader::exportHtmlRequested);
    chatActions_ << menu_->addAction(tr("Delete chat\u2026"), this, &ConsoleHeader::deleteRequested);
    menu_->addSeparator();
    undo_ = menu_->addAction(tr("Undo last database change"), this, &ConsoleHeader::undoRequested);
    menu_->addAction(tr("Agents\tCtrl+J"), this, &ConsoleHeader::agentsRequested);
    menu_->addAction(tr("Bulk renamer"), this, &ConsoleHeader::renamerRequested);
    menu_->addSeparator();
    menu_->addAction(tr("Settings\u2026"), this, &ConsoleHeader::settingsRequested);
    more_->setMenu(menu_);

    connect(title_, &QToolButton::clicked, this, &ConsoleHeader::switcherRequested);
    connect(palette_, &QToolButton::clicked, this, &ConsoleHeader::paletteRequested);
    connect(add_, &QToolButton::clicked, this, &ConsoleHeader::newChatRequested);
    connect(mcp_, &QToolButton::clicked, this, &ConsoleHeader::hostMcpClicked);
    connect(full_, &QToolButton::clicked, this, &ConsoleHeader::windowToggleRequested);
    connect(&ThemeNotifier::instance(), &ThemeNotifier::changed, this, &ConsoleHeader::restyle);
    restyle();
    setTitle(tr("New chat"));
}

void ConsoleHeader::setTitle(const QString& title, const QString& icon) {
    titleIcon_ = icon;
    title_->setIcon(kindIcon(icon, theme().fg));
    title_->setText(QStringLiteral(" ") + title + QStringLiteral("  \u25BE"));
    fit();
}

void ConsoleHeader::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    fit();
}

void ConsoleHeader::fit() {
    const QString dot = mcpBusy_ ? QStringLiteral("\u25CC") : mcpOn_ ? QStringLiteral("\u25CF") : QStringLiteral("\u25CB");
    // the platform's own spelling of the shortcut: Ctrl+K, or ⌘K on macOS
    palette_->setText(QKeySequence(QStringLiteral("Ctrl+K")).toString(QKeySequence::NativeText));
    mcp_->setText(dot + QStringLiteral(" MCP"));
    // a label with its count, or only the count when there is no room
    auto label = [this](int i, bool words) {
        const PageButton& p = pages_[size_t(i)];
        const QString count = p.count ? QString::number(p.count) : QString();
        if (!words) return count;
        const QString name = pageName(HeaderPage(i));
        return count.isEmpty() ? name : name + QLatin1Char(' ') + count;
    };
    for (int i = 0; i < kHeaderPages; ++i) pages_[size_t(i)].button->setText(label(i, true));
    auto needed = [this] {
        const QMargins m = layout()->contentsMargins();
        int w = m.left() + m.right() + title_->sizeHint().width();
        for (QToolButton* b : {mcp_, full_, palette_, add_, more_})
            if (!b->isHidden()) w += b->sizeHint().width() + layout()->spacing();
        for (const PageButton& p : pages_)
            if (!p.button->isHidden()) w += p.button->sizeHint().width() + layout()->spacing();
        return w;
    };
    for (int i = kHeaderPages - 1; i >= 0 && needed() > width(); --i) pages_[size_t(i)].button->setText(label(i, false));
    if (needed() > width()) palette_->setText(QString());
    if (needed() > width()) mcp_->setText(dot);
}

void ConsoleHeader::setChatActionsEnabled(bool enabled) {
    for (QAction* a : std::as_const(chatActions_)) a->setEnabled(enabled);
}

void ConsoleHeader::setUndoAvailable(bool available) { undo_->setEnabled(available); }

void ConsoleHeader::setHostMcp(bool shown, bool on, bool busy, const QString& tooltip) {
    mcp_->setVisible(shown);
    mcp_->setEnabled(!busy);
    mcp_->setToolTip(tooltip);
    mcpBusy_ = busy;
    if (on != mcpOn_) {
        mcpOn_ = on;
        restyle();
    }
    fit();
}

void ConsoleHeader::setWindowToggle(bool shown, bool full) {
    fullWindow_ = full;
    full_->setToolTip(full ? tr("Back to the sidebar") : tr("Open in full window"));
    full_->setVisible(shown);
    restyle();
}

void ConsoleHeader::setPageButton(HeaderPage page, int count, bool open) {
    PageButton& p = pages_[size_t(page)];
    if (count == p.count && open == p.open) return;
    p.count = count;
    p.open = open;
    restyle();
}

void ConsoleHeader::setPageButtonsShown(bool shown, bool rooms) {
    for (int i = 0; i < kHeaderPages; ++i) pages_[size_t(i)].button->setVisible(shown && (rooms || i != int(HeaderPage::Rooms)));
    fit();
}

QString ConsoleHeader::pageName(HeaderPage p) {
    switch (p) {
    case HeaderPage::Findings: return tr("Findings");
    case HeaderPage::Artifacts: return tr("Artifacts");
    case HeaderPage::Rooms: return tr("Rooms");
    }
    return {};
}

QString ConsoleHeader::pageTip(HeaderPage p) {
    switch (p) {
    case HeaderPage::Findings: return tr("Findings: what the agent established about this binary, each checked against it");
    case HeaderPage::Artifacts: return tr("Artifacts: reports, rules, scripts and payloads the agent saved for this database");
    case HeaderPage::Rooms: return tr("Rooms: where the databases open here share findings and answer each other");
    }
    return {};
}

QWidget* ConsoleHeader::titleButton() const { return title_; }

void ConsoleHeader::restyle() {
    const Theme& t = theme();
    QFont bold = t.ui;
    bold.setWeight(QFont::DemiBold);
    title_->setFont(bold);
    title_->setIcon(kindIcon(titleIcon_, t.fg));
    palette_->setFont(t.uiSmall);
    palette_->setIcon(kindIcon(QStringLiteral("search"), t.fg2));
    full_->setIcon(kindIcon(fullWindow_ ? QStringLiteral("collapse") : QStringLiteral("expand"), t.fg2));
    QString pageColours;
    for (int i = 0; i < kHeaderPages; ++i) {
        const PageButton& p = pages_[size_t(i)];
        // new room messages stand out until the Rooms page shows them
        const bool alert = i == int(HeaderPage::Rooms) && p.count > 0 && !p.open;
        const QColor c = p.open ? t.accent : alert ? t.agent : t.fg2;
        QFont f = t.uiSmall;
        if (alert) f.setWeight(QFont::DemiBold);
        p.button->setFont(f);
        static const char* const kIcons[kHeaderPages] = {"finding", "workspace", "room"};
        p.button->setIcon(kindIcon(QString::fromLatin1(kIcons[i]), c));
        pageColours += QStringLiteral("#rk_header #rk_page_%1 { color: %2; %3}")
                           .arg(i)
                           .arg(c.name(), alert ? QStringLiteral("background: %1; ").arg(blend(t.agent, t.bg, t.dark ? 0.8 : 0.86).name())
                                                : QString());
        if (i == int(HeaderPage::Rooms))
            p.button->setToolTip(alert ? tr("Rooms: %n new message(s) from the databases open here", nullptr, p.count)
                                       : pageTip(HeaderPage::Rooms));
    }
    mcp_->setFont(t.uiSmall);
    setStyleSheet(QStringLiteral("#rk_header { background: %1; border-bottom: 1px solid %2; }"
                                 "#rk_header QToolButton { color: %3; border: none; border-radius: 5px; padding: 3px 7px; }"
                                 "#rk_header QToolButton:hover { background: %4; }"
                                 "#rk_header QToolButton::menu-indicator { image: none; width: 0; }"
                                 "#rk_title { color: %5; }"
                                 "#rk_header #rk_mcp { color: %6; }")
                      .arg(t.bg.name(), t.line.name(), t.fg2.name(), t.bg3.name(), t.fg.name(), (mcpOn_ ? t.accent : t.fg2).name()) +
                  pageColours);
    fit();
}

}  // namespace rk::ui
