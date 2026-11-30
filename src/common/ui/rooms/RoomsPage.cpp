#include "common/ui/rooms/RoomsPage.h"

#include <algorithm>

#include <QDateTime>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QResizeEvent>
#include <QSplitter>
#include <QStackedWidget>
#include <QTextBrowser>
#include <QToolButton>
#include <QVBoxLayout>

#include "common/agent/IrcBridge.h"
#include "common/agent/Rooms.h"
#include "common/ui/Theme.h"

namespace rk::ui {

namespace {

constexpr int kSideBySideWidth = 640;
constexpr int kShown = 300;

QString esc(const QString& s) { return s.toHtmlEscaped().replace(QLatin1Char('\n'), QStringLiteral("<br>")); }

}  // namespace

RoomsPage::RoomsPage(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("rk_rooms"));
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
    auto* title = new QLabel(tr("Rooms"), bar);
    QFont f = theme().ui;
    f.setWeight(QFont::DemiBold);
    title->setFont(f);
    row->addWidget(title);
    row->addStretch(1);
    auto* add = new QToolButton(bar);
    add->setObjectName(QStringLiteral("roomsNew"));
    add->setText(tr("New room\u2026"));
    add->setCursor(Qt::PointingHandCursor);
    row->addWidget(add);
    layout->addWidget(bar);

    body_ = new QStackedWidget(this);
    empty_ = new QLabel(tr("No rooms yet. A chat creates one when its agent posts to agent://#name, or start one with New "
                           "room. The other databases open in Binary Ninja read each post and answer when their binary can "
                           "tell."),
                        body_);
    empty_->setObjectName(QStringLiteral("roomsEmpty"));
    empty_->setWordWrap(true);
    empty_->setAlignment(Qt::AlignCenter);
    empty_->setMargin(24);
    body_->addWidget(empty_);

    split_ = new QSplitter(Qt::Horizontal, body_);
    split_->setChildrenCollapsible(false);
    list_ = new QListWidget(split_);
    list_->setObjectName(QStringLiteral("roomsList"));
    split_->addWidget(list_);
    auto* pane = new QWidget(split_);
    auto* col = new QVBoxLayout(pane);
    col->setContentsMargins(8, 4, 8, 6);
    header_ = new QLabel(pane);
    header_->setObjectName(QStringLiteral("roomsHeader"));
    header_->setWordWrap(true);
    header_->setTextFormat(Qt::RichText);
    col->addWidget(header_);
    stream_ = new QTextBrowser(pane);
    stream_->setObjectName(QStringLiteral("roomsStream"));
    stream_->setOpenLinks(false);
    stream_->setOpenExternalLinks(false);
    col->addWidget(stream_, 1);
    input_ = new QPlainTextEdit(pane);
    input_->setObjectName(QStringLiteral("roomsInput"));
    input_->setPlaceholderText(tr("Post in this room as you"));
    input_->setMaximumHeight(72);
    col->addWidget(input_);
    auto* actions = new QHBoxLayout;
    note_ = new QLabel(pane);
    note_->setObjectName(QStringLiteral("roomsNote"));
    note_->setWordWrap(true);
    actions->addWidget(note_, 1);
    post_ = new QPushButton(tr("Post"), pane);
    post_->setObjectName(QStringLiteral("roomsPost"));
    actions->addWidget(post_);
    col->addLayout(actions);
    split_->addWidget(pane);
    split_->setStretchFactor(0, 1);
    split_->setStretchFactor(1, 3);
    body_->addWidget(split_);
    layout->addWidget(body_, 1);

    connect(back, &QToolButton::clicked, this, &RoomsPage::backRequested);
    connect(add, &QToolButton::clicked, this, &RoomsPage::newRoom);
    // queued: the list is rebuilt, never inside its own signal
    connect(list_, &QListWidget::currentItemChanged, this, [this] { refresh(); }, Qt::QueuedConnection);
    connect(post_, &QPushButton::clicked, this, &RoomsPage::post);
    if (ChangeNotifier* n = RoomStore::instance().notifier()) connect(n, &ChangeNotifier::changed, this, &RoomsPage::refresh);
    connect(&ThemeNotifier::instance(), &ThemeNotifier::changed, this, [this] {
        restyle();
        refresh();
    });
    restyle();
    refresh();
}

QString RoomsPage::selectedRoom() const {
    const QListWidgetItem* it = list_->currentItem();
    return it ? it->data(Qt::UserRole).toString() : QString();
}

QString RoomsPage::streamText() const { return stream_->toPlainText(); }

void RoomsPage::selectRoom(const QString& id) {
    for (int i = 0; i < list_->count(); ++i)
        if (list_->item(i)->data(Qt::UserRole).toString() == id) {
            list_->setCurrentRow(i);
            return;
        }
}

void RoomsPage::setShown(bool shown) {
    shown_ = shown;
    refresh();
}

void RoomsPage::refresh(const QString& changed) {
    Q_UNUSED(changed);
    const QList<RoomInfo> rooms = RoomStore::instance().rooms();
    if (!baselined_) {
        // what was posted before this host started is not news
        for (const RoomInfo& r : rooms) seen_[r.id] = r.messages;
        baselined_ = true;
    }
    QString selected = selectedRoom();
    const auto listed = [&](const QString& id) {
        return std::any_of(rooms.begin(), rooms.end(), [&](const RoomInfo& r) { return r.id == id; });
    };
    if (listed(pendingRoom_)) pendingRoom_.clear();
    if (selected.isEmpty() || (!listed(selected) && selected != pendingRoom_))
        selected = !rooms.isEmpty() ? rooms.first().id : pendingRoom_;
    // the room that shows while the page does is read
    const RoomInfo* current = nullptr;
    for (const RoomInfo& r : rooms)
        if (r.id == selected) current = &r;
    if (shown_ && current) seen_[current->id] = current->messages;
    int unread = 0;
    {
        const QSignalBlocker block(list_);
        list_->clear();
        for (const RoomInfo& r : rooms) {
            const int fresh = std::max(0, r.messages - seen_.value(r.id, 0));
            unread += fresh;
            auto* it = new QListWidgetItem(QStringLiteral("# %1%2\n%3")
                                               .arg(r.id, fresh ? QStringLiteral("  (%1 new)").arg(fresh) : QString(),
                                                    r.members.isEmpty() ? tr("only you so far") : r.members.join(QStringLiteral(", "))),
                                           list_);
            it->setData(Qt::UserRole, r.id);
        }
        if (!pendingRoom_.isEmpty()) {
            auto* it = new QListWidgetItem(QStringLiteral("# %1\n%2").arg(pendingRoom_, tr("new: post to start it")), list_);
            it->setData(Qt::UserRole, pendingRoom_);
        }
        for (int i = 0; i < list_->count(); ++i)
            if (list_->item(i)->data(Qt::UserRole).toString() == selected) list_->setCurrentRow(i);
        body_->setCurrentIndex(list_->count() ? 1 : 0);
    }
    if (unread != unread_) {
        unread_ = unread;
        Q_EMIT unreadChanged(unread);
    }
    showRoom(current ? current->members : QStringList());
}

void RoomsPage::showRoom(const QStringList& members) {
    const QString id = selectedRoom();
    post_->setEnabled(!id.isEmpty());
    input_->setEnabled(!id.isEmpty());
    if (id.isEmpty()) {
        header_->clear();
        stream_->clear();
        return;
    }
    const Theme& t = theme();
    const QList<RoomMessage> msgs = RoomStore::instance().messages(id, kShown);
    header_->setText(QStringLiteral("<b># %1</b> <span style='color:%2'>%3</span>")
                         .arg(esc(id), t.fg3.name(), members.isEmpty() ? tr("only you so far") : esc(members.join(QStringLiteral(", ")))));
    QString h;
    for (const RoomMessage& m : msgs) {
        const bool answer = !m.replyTo.isEmpty();
        const QString when = QDateTime::fromMSecsSinceEpoch(m.ts).toString(QStringLiteral("MM-dd HH:mm"));
        const QColor who = m.from == QLatin1String("you") ? t.accent : t.fg;
        h += QStringLiteral("<div style='margin:%1 0 6px %2px'><span style='color:%3;font-weight:600'>%4%5</span> "
                            "<span style='color:%6'>%7</span><br>%8</div>")
                 .arg(answer ? QStringLiteral("0") : QStringLiteral("6px"))
                 .arg(answer ? 18 : 0)
                 .arg(who.name(), answer ? QStringLiteral("\u21B3 ") : QString(), esc(m.from), t.fg3.name(), when, esc(m.body));
    }
    if (msgs.isEmpty()) h = QStringLiteral("<p style='color:%1'>%2</p>").arg(t.fg3.name(), tr("Nothing posted here yet."));
    stream_->setHtml(h);
    stream_->moveCursor(QTextCursor::End);
}

void RoomsPage::post() {
    const QString id = selectedRoom();
    const QString body = input_->toPlainText().trimmed();
    if (id.isEmpty() || body.isEmpty()) return;
    QString error;
    if (!irc::userPost(id, body, &error)) {
        note_->setText(tr("Not posted: %1").arg(error));
        return;
    }
    input_->clear();
    note_->setText(tr("Posted. The other open databases answer here when they can."));
}

void RoomsPage::newRoom() {
    // the dialog runs its own event loop: this page may be gone when it returns
    const QPointer<RoomsPage> self(this);
    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("New room"), tr("Room name (letters, digits and dashes):"), QLineEdit::Normal,
                                               QString(), &ok);
    if (!self || !ok) return;
    const QString id = RoomStore::slug(name);
    if (id.isEmpty()) {
        note_->setText(tr("A room name needs letters or digits."));
        return;
    }
    pendingRoom_ = id;
    refresh();
    selectRoom(id);
    input_->setFocus();
}

void RoomsPage::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    split_->setOrientation(event->size().width() < kSideBySideWidth ? Qt::Vertical : Qt::Horizontal);
}

void RoomsPage::restyle() {
    const Theme& t = theme();
    setStyleSheet(QStringLiteral("#roomsList { background: %1; border: none; }"
                                 "#roomsList::item { padding: 6px 4px; border-bottom: 1px solid %2; }"
                                 "#roomsList::item:selected { background: %3; color: %4; }"
                                 "#roomsEmpty, #roomsNote { color: %5; }")
                      .arg(t.bg.name(), t.line.name(), t.accentSoft.name(), t.fg.name(), t.fg3.name()));
}

}  // namespace rk::ui
