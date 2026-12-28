#include "common/ui/rooms/RoomsPage.h"

#include <algorithm>
#include <cmath>

#include <QDateTime>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QLocale>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QSplitter>
#include <QStackedWidget>
#include <QTextBlock>
#include <QTextDocument>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include "common/agent/IrcBridge.h"
#include "common/ui/ChatHub.h"
#include "common/ui/Theme.h"
#include "common/ui/console/Palette.h"
#include "common/ui/rooms/RoomInviteDialog.h"
#include "common/ui/rooms/RoomLook.h"
#include "common/ui/rooms/RoomMembersPanel.h"

namespace rk::ui {

namespace {

constexpr int kSideBySideWidth = 640;
constexpr int kMembersWidth = 860;      // below this the members panel waits for the Members button
constexpr int kNarrowListHeight = 140;  // the room list over the conversation: about three rooms
constexpr int kShown = 300;          // messages a room shows
constexpr int kAvatar = 30;          // avatar diameter
constexpr qint64 kGroupMs = 5 * 60 * 1000;  // a sender's messages this close share one header
constexpr int kQuote = 110;          // characters of the post an answer quotes

QString dayLabel(const QDate& d) {
    const QDate today = QDate::currentDate();
    if (d == today) return QObject::tr("Today");
    if (d == today.addDays(-1)) return QObject::tr("Yesterday");
    return QLocale().toString(d, QLocale::LongFormat);
}

// "amber-fox", "You", "amber-fox → calm-heron" for a direct message
QString senderOf(const RoomMessage& m) {
    const QString who = roomDisplayName(m.from);
    return m.type == QLatin1String("direct") ? who + QStringLiteral(" \u2192 ") + m.to : who;
}

QString preview(const RoomMessage& m) {
    const QString first = m.body.section(QLatin1Char('\n'), 0, 0).simplified();
    return senderOf(m) + QStringLiteral(": ") + first;
}

// Who a message talks to: a direct message's recipient, else the room ("").
QString talksTo(const RoomMessage& m) { return m.type == QLatin1String("direct") ? QStringLiteral("\u2192") + m.to : QString(); }

// "amber-fox is typing", "amber-fox and calm-heron are typing", "3 chats are typing" (without the dots)
QString typingText(const QStringList& who) {
    if (who.size() == 1) return QObject::tr("%1 is typing").arg(who.first());
    if (who.size() == 2) return QObject::tr("%1 and %2 are typing").arg(who[0], who[1]);
    return QObject::tr("%1 chats are typing").arg(who.size());
}

// The chats a picker chose, as room members (each gets its handle now).
QList<RoomMember> membersOf(const QList<QPair<QString, QString>>& chosen) {
    QList<RoomMember> out;
    for (const auto& [db, chat] : chosen)
        if (std::optional<RoomMember> m = irc::memberOf(db, chat)) out << *m;
    return out;
}

}  // namespace

RoomsPage::RoomsPage(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("rk_rooms"));
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    // top bar: back to the chat, the page's name, a new room
    auto* bar = new QWidget(this);
    bar->setObjectName(QStringLiteral("roomsBar"));
    auto* row = new QHBoxLayout(bar);
    row->setContentsMargins(6, 4, 8, 4);
    auto* back = new QToolButton(bar);
    back->setText(QStringLiteral("\u2039 ") + tr("Chat"));
    back->setCursor(Qt::PointingHandCursor);
    row->addWidget(back);
    auto* title = new QLabel(tr("Rooms"), bar);
    title->setObjectName(QStringLiteral("roomsPageTitle"));
    row->addWidget(title);
    row->addStretch(1);
    auto* add = new QToolButton(bar);
    add->setObjectName(QStringLiteral("roomsNew"));
    add->setText(tr("+ New room"));
    add->setCursor(Qt::PointingHandCursor);
    row->addWidget(add);
    layout->addWidget(bar);

    body_ = new QStackedWidget(this);
    empty_ = new QLabel(tr("No rooms yet.\n\nA room is a shared conversation between chats, of this binary and of those open "
                           "in every other IDA and Binary Ninja running Rikugan on this computer. Start one with + New room "
                           "and invite the chats, or an agent starts one when it posts to agent://#name. Each post reaches "
                           "every chat in the room, and their agents answer here."),
                        body_);
    empty_->setObjectName(QStringLiteral("roomsEmpty"));
    empty_->setWordWrap(true);
    empty_->setAlignment(Qt::AlignCenter);
    empty_->setMargin(28);
    body_->addWidget(empty_);

    split_ = new QSplitter(Qt::Horizontal, body_);
    split_->setChildrenCollapsible(false);
    list_ = new QListWidget(split_);
    list_->setObjectName(QStringLiteral("roomsList"));
    list_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    split_->addWidget(list_);

    auto* pane = new QWidget(split_);
    pane->setObjectName(QStringLiteral("roomsPane"));
    auto* col = new QVBoxLayout(pane);
    col->setContentsMargins(0, 0, 0, 0);
    col->setSpacing(0);
    // the room's name and the Members button (shows or hides the members beside the conversation)
    auto* head = new QWidget(pane);
    head->setObjectName(QStringLiteral("roomsHead"));
    auto* titleRow = new QHBoxLayout(head);
    titleRow->setContentsMargins(14, 8, 10, 8);
    roomTitle_ = plainLabel(QString(), head);
    roomTitle_->setObjectName(QStringLiteral("roomsTitle"));
    titleRow->addWidget(roomTitle_, 1);
    membersButton_ = new QToolButton(head);
    membersButton_->setObjectName(QStringLiteral("roomsMembersButton"));
    membersButton_->setCheckable(true);
    membersButton_->setChecked(true);
    membersButton_->setToolTip(tr("Show or hide who is in the room"));
    membersButton_->setCursor(Qt::PointingHandCursor);
    titleRow->addWidget(membersButton_);
    col->addWidget(head);
    convSplit_ = new QSplitter(Qt::Horizontal, pane);
    convSplit_->setObjectName(QStringLiteral("roomsConvSplit"));
    convSplit_->setChildrenCollapsible(false);
    auto* conv = new QWidget(convSplit_);
    auto* convCol = new QVBoxLayout(conv);
    convCol->setContentsMargins(0, 0, 0, 0);
    convCol->setSpacing(0);
    // the messages
    scroll_ = new QScrollArea(conv);
    scroll_->setObjectName(QStringLiteral("roomsScroll"));
    scroll_->setWidgetResizable(true);
    scroll_->setFrameShape(QFrame::NoFrame);
    scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    stream_ = new QWidget;
    stream_->setObjectName(QStringLiteral("roomsStream"));
    streamLayout_ = new QVBoxLayout(stream_);
    streamLayout_->setContentsMargins(14, 10, 14, 10);
    streamLayout_->setSpacing(2);
    streamLayout_->addStretch(1);  // messages sit at the bottom, like a chat
    streamEmpty_ = new QLabel(tr("No messages yet. Write the first one below."), stream_);
    streamEmpty_->setObjectName(QStringLiteral("roomsStreamEmpty"));
    streamEmpty_->setAlignment(Qt::AlignCenter);
    streamLayout_->addWidget(streamEmpty_);
    scroll_->setWidget(stream_);
    scroll_->viewport()->installEventFilter(this);
    // the messages follow their end (rows laid out later, bubbles fitted to a new width) until the user scrolls up
    QScrollBar* vbar = scroll_->verticalScrollBar();
    connect(vbar, &QScrollBar::rangeChanged, this, [this](int, int max) {
        if (follow_) scrollTo(max);
    });
    connect(vbar, &QScrollBar::valueChanged, this, [this, vbar](int value) {
        if (!settingScroll_) follow_ = value >= vbar->maximum() - 4;
    });
    convCol->addWidget(scroll_, 1);
    // "amber-fox is typing…" while another chat's agent writes an answer here
    typing_ = new QLabel(conv);
    typing_->setObjectName(QStringLiteral("roomsTyping"));
    typing_->setTextFormat(Qt::PlainText);
    typing_->hide();
    convCol->addWidget(typing_);
    typingDots_ = new QTimer(this);  // runs only while someone types and the page shows
    typingDots_->setInterval(450);
    connect(typingDots_, &QTimer::timeout, this, [this] {
        dots_ = (dots_ + 1) % 4;
        showTyping();
    });
    // the composer
    auto* composer = new QWidget(conv);
    composer->setObjectName(QStringLiteral("roomsComposer"));
    auto* cRow = new QVBoxLayout(composer);
    cRow->setContentsMargins(12, 8, 12, 8);
    cRow->setSpacing(4);
    auto* inputRow = new QHBoxLayout;
    inputRow->setSpacing(8);
    input_ = new QPlainTextEdit(composer);
    input_->setObjectName(QStringLiteral("roomsInput"));
    input_->setTabChangesFocus(true);
    input_->setFixedHeight(56);
    input_->installEventFilter(this);
    inputRow->addWidget(input_, 1);
    send_ = new QPushButton(tr("Send"), composer);
    send_->setObjectName(QStringLiteral("roomsPost"));
    send_->setCursor(Qt::PointingHandCursor);
    inputRow->addWidget(send_, 0, Qt::AlignBottom);
    cRow->addLayout(inputRow);
    note_ = new QLabel(composer);
    note_->setObjectName(QStringLiteral("roomsNote"));
    note_->setWordWrap(true);
    note_->setText(tr("Enter sends, Shift+Enter starts a new line, @ mentions a chat. Your post reaches every chat in the room; "
                      "with @mentions only those chats are woken, the others read it at their next run."));
    cRow->addWidget(note_);
    convCol->addWidget(composer);
    convSplit_->addWidget(conv);
    // who is in the room, beside the conversation
    members_ = new RoomMembersPanel(convSplit_);
    members_->setMinimumWidth(220);
    members_->setMaximumWidth(340);
    convSplit_->addWidget(members_);
    convSplit_->setStretchFactor(0, 1);
    convSplit_->setStretchFactor(1, 0);
    col->addWidget(convSplit_, 1);
    split_->addWidget(pane);
    split_->setStretchFactor(0, 1);
    split_->setStretchFactor(1, 3);
    body_->addWidget(split_);
    layout->addWidget(body_, 1);

    connect(back, &QToolButton::clicked, this, &RoomsPage::backRequested);
    connect(add, &QToolButton::clicked, this, &RoomsPage::newRoom);
    connect(membersButton_, &QToolButton::toggled, this, [this](bool on) {
        membersOpen_ = on;
        showMembers(on);
    });
    connect(members_, &RoomMembersPanel::inviteRequested, this, &RoomsPage::invite);
    connect(members_, &RoomMembersPanel::openChatRequested, this, &RoomsPage::openChatRequested);
    connect(members_, &RoomMembersPanel::removeRequested, this, &RoomsPage::confirmRemove);
    // the members' states follow their chats: one refresh per burst of changes
    membersTimer_ = new QTimer(this);
    membersTimer_->setSingleShot(true);
    membersTimer_->setInterval(0);
    connect(membersTimer_, &QTimer::timeout, this, [this] {
        const std::optional<RoomInfo> room = RoomStore::instance().room(selectedRoom());
        members_->setRoom(room ? &*room : nullptr);
    });
    ChatHub& hub = ChatHub::instance();
    connect(&hub, &ChatHub::chatsChanged, this, &RoomsPage::scheduleMembers);
    connect(&hub, &ChatHub::chatAdded, this, &RoomsPage::scheduleMembers);
    connect(&hub, &ChatHub::databasesChanged, this, &RoomsPage::scheduleMembers);
    // queued: the list is rebuilt, never inside its own signal
    connect(list_, &QListWidget::currentItemChanged, this, [this] { refresh(); }, Qt::QueuedConnection);
    connect(send_, &QPushButton::clicked, this, &RoomsPage::post);
    // "@" completes the room's members (the panel's own picker, floating over the page)
    mention_ = new PalettePopup(this, false);
    mention_->list()->setMaxRows(8);
    connect(mention_->list(), &PaletteList::activated, this, &RoomsPage::acceptMention);
    connect(mention_, &PalettePopup::dismissed, this, [this] { mentionAt_ = -1; });
    connect(input_, &QPlainTextEdit::textChanged, this, &RoomsPage::updateMention);
    connect(input_, &QPlainTextEdit::cursorPositionChanged, this, &RoomsPage::updateMention);
    if (ChangeNotifier* n = RoomStore::instance().notifier()) connect(n, &ChangeNotifier::changed, this, &RoomsPage::refresh);
    connect(&ThemeNotifier::instance(), &ThemeNotifier::changed, this, [this] {
        restyle();
        shownRoom_.clear();  // every row again, in the new colours
        refresh();
    });
    restyle();
    refresh();
}

QString RoomsPage::selectedRoom() const {
    const QListWidgetItem* it = list_->currentItem();
    return it ? it->data(Qt::UserRole).toString() : QString();
}

QString RoomsPage::streamText() const {
    QStringList lines;
    for (const RoomMessage& m : shownMessages_) lines << senderOf(m) + QStringLiteral(": ") + m.body;
    return lines.join(QLatin1Char('\n'));
}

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

QString RoomsPage::typingLine() const { return typing_->isHidden() ? QString() : typing_->text().trimmed(); }

QString RoomsPage::noteText() const { return note_->text(); }

void RoomsPage::scheduleMembers() {
    if (shown_) membersTimer_->start();  // a hidden page reads them when it shows (refresh)
}

void RoomsPage::showMembers(bool on) { members_->setVisible(on && !selectedRoom().isEmpty()); }

// The selected room's "… is typing" line, its dots moving only while it shows.
void RoomsPage::showTyping() {
    const QString id = selectedRoom();
    const QStringList who = id.isEmpty() ? QStringList() : irc::typing(id);
    if (who.isEmpty()) {
        typingDots_->stop();
        typing_->hide();
        return;
    }
    typing_->setText(typingText(who) + QString(dots_, QLatin1Char('.')) + QString(3 - dots_, QLatin1Char(' ')));
    typing_->show();
    if (shown_ && isVisible()) {
        if (!typingDots_->isActive()) typingDots_->start();
    } else {
        typingDots_->stop();
    }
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
    if (selected.isEmpty() || !listed(selected)) selected = !rooms.isEmpty() ? rooms.first().id : QString();
    // the room that shows while the page does is read
    const RoomInfo* current = nullptr;
    for (const RoomInfo& r : rooms)
        if (r.id == selected) current = &r;
    if (shown_ && current) seen_[current->id] = current->messages;
    int unread = 0;
    for (const RoomInfo& r : rooms) unread += std::max(0, r.messages - seen_.value(r.id, 0));
    fillList(rooms, selected);
    if (unread != unread_) {
        unread_ = unread;
        Q_EMIT unreadChanged(unread);
    }
    showRoom(current, selected != shownRoom_);
    showTyping();
}

void RoomsPage::fillList(const QList<RoomInfo>& rooms, const QString& selected) {
    const Theme& t = theme();
    const QSignalBlocker block(list_);
    list_->clear();
    auto addRow = [&](const QString& id, const QString& sub, int fresh, bool typing) {
        auto* item = new QListWidgetItem(list_);
        item->setData(Qt::UserRole, id);
        item->setData(Qt::AccessibleTextRole, QStringLiteral("# ") + id);  // the row widget paints it
        auto* w = new QWidget;
        w->setAttribute(Qt::WA_TransparentForMouseEvents);
        auto* g = new QVBoxLayout(w);
        g->setContentsMargins(10, 7, 10, 7);
        g->setSpacing(1);
        auto* top = new QHBoxLayout;
        top->setSpacing(6);
        QLabel* name = plainLabel(QStringLiteral("# ") + id, w);
        QFont nf = t.ui;
        nf.setWeight(fresh ? QFont::Bold : QFont::DemiBold);
        name->setFont(nf);
        top->addWidget(name, 1);
        if (fresh) {
            QLabel* badge = plainLabel(QString::number(fresh), w);
            badge->setAlignment(Qt::AlignCenter);
            badge->setMinimumWidth(20);
            badge->setStyleSheet(QStringLiteral("QLabel { background: %1; color: %2; border-radius: 9px; padding: 1px 6px; font-weight: 600; }")
                                     .arg(t.agent.name(), t.bg.name()));
            top->addWidget(badge);
        }
        g->addLayout(top);
        QLabel* last = plainLabel(QString(), w);
        last->setFont(t.uiSmall);
        // someone writing an answer there shows instead of the last message
        last->setStyleSheet(QStringLiteral("QLabel { color: %1; %2}").arg((typing ? t.agent : t.fg3).name(),
                                                                          typing ? QStringLiteral("font-style: italic; ") : QString()));
        last->setText(QFontMetrics(t.uiSmall).elidedText(sub, Qt::ElideRight, std::max(80, list_->viewport()->width() - 24)));
        g->addWidget(last);
        item->setSizeHint(w->sizeHint());
        list_->setItemWidget(item, w);
        if (id == selected) list_->setCurrentItem(item);
    };
    for (const RoomInfo& r : rooms) {
        const QStringList who = irc::typing(r.id);
        const QList<RoomMessage> last = RoomStore::instance().messages(r.id, 1);
        const QString sub = !who.isEmpty() ? typingText(who)
                            : last.isEmpty() ? tr("no messages")
                                             : preview(last.first());
        addRow(r.id, sub, std::max(0, r.messages - seen_.value(r.id, 0)), !who.isEmpty());
    }
    body_->setCurrentIndex(list_->count() ? 1 : 0);
}

void RoomsPage::clearMessages() {
    // everything after the leading stretch and the empty-room line
    while (streamLayout_->count() > 2) {
        QLayoutItem* item = streamLayout_->takeAt(2);
        if (QWidget* w = item->widget()) {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }
    bubbles_.clear();
    quotes_.clear();
    shownMessages_.clear();
    byId_.clear();
}

void RoomsPage::showRoom(const RoomInfo* info, bool rebuild) {
    const QString id = selectedRoom();
    send_->setEnabled(!id.isEmpty());
    input_->setEnabled(!id.isEmpty());
    input_->setPlaceholderText(id.isEmpty() ? QString() : tr("Message #%1").arg(id));
    roomTitle_->setText(id.isEmpty() ? QString() : QStringLiteral("# ") + id);
    const qsizetype count = info ? info->members.size() + 1 : 0;  // with you
    membersButton_->setText(tr("Members (%1)").arg(count));
    membersButton_->setVisible(!id.isEmpty());
    // the members' states and waiting messages are read while the page shows (and when it shows again)
    if (shown_) {
        membersTimer_->stop();
        members_->setRoom(info);
    }
    showMembers(membersOpen_);
    streamEmpty_->setText(info && info->members.isEmpty() ? tr("Only you so far. Invite chats (Members \u203a Invite\u2026) and your posts reach them.")
                                                          : tr("No messages yet. Write the first one below."));
    const QList<RoomMessage> msgs = id.isEmpty() ? QList<RoomMessage>() : RoomStore::instance().messages(id, kShown);
    // append when the room only grew; otherwise draw it again
    bool grows = !rebuild && id == shownRoom_ && msgs.size() >= shownMessages_.size();
    for (qsizetype i = 0; grows && i < shownMessages_.size(); ++i) grows = msgs[i].id == shownMessages_[i].id;
    if (!grows) clearMessages();
    if (id != shownRoom_) mention_->dismiss();  // it listed the other room's members
    shownRoom_ = id;
    const qsizetype from = shownMessages_.size();
    for (qsizetype i = from; i < msgs.size(); ++i) addMessage(msgs[i], i ? &msgs[i - 1] : nullptr, info);
    streamEmpty_->setVisible(!id.isEmpty() && msgs.isEmpty());
    // a room drawn again starts at its end, and so does your own post; others' posts keep it there while it follows
    if (!grows || (msgs.size() > from && isRoomUser(msgs.last().from))) scrollToEnd();
}

void RoomsPage::addMessage(const RoomMessage& m, const RoomMessage* prev, const RoomInfo* room) {
    const Theme& t = theme();
    const QColor color = roomColor(m.from);
    const bool mine = isRoomUser(m.from);
    const QDateTime when = QDateTime::fromMSecsSinceEpoch(m.ts);
    // a new day: its line
    if (!prev || QDateTime::fromMSecsSinceEpoch(prev->ts).date() != when.date()) {
        QLabel* day = plainLabel(dayLabel(when.date()), stream_);
        day->setObjectName(QStringLiteral("roomsDay"));
        day->setAlignment(Qt::AlignCenter);
        streamLayout_->addWidget(day);
    }
    // the same sender a moment later, not answering anything and talking to the same chat (a direct message's
    // recipient) or the room: the same turn, no new header
    const bool direct = m.type == QLatin1String("direct");
    const bool continued = prev && prev->from == m.from && talksTo(*prev) == talksTo(m) && m.replyTo.isEmpty() &&
                           m.ts - prev->ts < kGroupMs && QDateTime::fromMSecsSinceEpoch(prev->ts).date() == when.date();

    auto* rowW = new QWidget(stream_);
    auto* row = new QHBoxLayout(rowW);
    row->setContentsMargins(0, continued ? 0 : 8, 0, 0);
    row->setSpacing(8);
    // your own posts carry no avatar; a continued turn keeps the avatar's room empty
    QLabel* avatarL = nullptr;
    if (!mine) {
        avatarL = new QLabel(rowW);
        avatarL->setFixedSize(kAvatar, kAvatar);
        if (!continued) avatarL->setPixmap(roomAvatar(m.from, kAvatar, devicePixelRatioF()));
    }
    auto* colW = new QWidget(rowW);
    auto* col = new QVBoxLayout(colW);
    col->setContentsMargins(0, 0, 0, 0);
    col->setSpacing(3);
    if (!continued) {
        auto* head = new QHBoxLayout;
        head->setSpacing(6);
        QLabel* name = plainLabel(roomDisplayName(m.from), colW);
        QFont nf = t.ui;
        nf.setWeight(QFont::DemiBold);
        name->setFont(nf);
        name->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(roomTextColor(m.from).name()));
        QLabel* time = plainLabel(when.toString(QStringLiteral("HH:mm")), colW);
        time->setFont(t.uiSmall);
        time->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(t.fg3.name()));
        if (mine) {
            head->addStretch(1);
            head->addWidget(time);
            head->addWidget(name);
        } else {
            head->addWidget(name);
            head->addWidget(time);
            head->addStretch(1);
        }
        col->addLayout(head);
    }
    // a direct message says who it went to (the turn's first: the rest went to the same chat)
    if (direct && !continued) {
        QLabel* to = plainLabel(tr("\u2192 to %1").arg(m.to), colW);
        to->setObjectName(QStringLiteral("roomsDirectTo"));
        to->setFont(t.uiSmall);
        to->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(roomTextColor(m.to).name()));
        to->setToolTip(tr("%1 wrote to %2 directly: shown in the room, delivered to nobody else").arg(m.from, m.to));
        col->addWidget(to, 0, mine ? Qt::AlignRight : Qt::AlignLeft);
    }
    // an answer quotes the post it answers
    if (!m.replyTo.isEmpty()) {
        const auto it = byId_.constFind(m.replyTo);
        const QString quoted = it == byId_.constEnd() ? tr("an earlier post")
                                                       : roomDisplayName(it->from) + QStringLiteral(": ") +
                                                             it->body.simplified().left(kQuote) + (it->body.size() > kQuote ? QStringLiteral("\u2026") : QString());
        QLabel* quote = plainLabel(QString(), colW);
        quote->setFont(t.uiSmall);
        quote->setStyleSheet(QStringLiteral("QLabel { color: %1; border-left: 2px solid %2; padding: 1px 0 1px 8px; }")
                                 .arg(t.fg3.name(), t.line2.name()));
        quote->setToolTip(quoted);
        quotes_.append({quote, QStringLiteral("\u21B3 ") + tr("answering %1").arg(quoted)});
        col->addWidget(quote, 0, mine ? Qt::AlignRight : Qt::AlignLeft);
        fitQuote(quotes_.last());
    }
    // plain text; the members it mentions in their colours
    const QString html = room ? roomBodyHtml(m.body, RoomStore::mentions(m.body, *room)) : QString();
    QLabel* bubble = plainLabel(html.isEmpty() ? m.body : QString(), colW);
    if (!html.isEmpty()) {
        bubble->setTextFormat(Qt::RichText);  // built from escaped text: only the mention spans are markup
        bubble->setText(html);
    }
    bubble->setObjectName(QStringLiteral("roomsBubble"));
    bubble->setWordWrap(true);
    bubble->setTextInteractionFlags(Qt::TextSelectableByMouse);
    bubble->setFont(t.ui);
    // a direct message, one chat talking to another inside the room: quieter, its border dashed in the recipient's colour
    const QColor edge = direct ? blend(roomColor(m.to), t.bg, t.dark ? 0.5 : 0.6) : blend(color, t.bg, t.dark ? 0.7 : 0.78);
    const double fill = direct ? (t.dark ? 0.92 : 0.95) : (t.dark ? 0.84 : 0.9);
    bubble->setStyleSheet(QStringLiteral("QLabel { background: %1; color: %2; border: 1px %3 %4; border-radius: 10px; padding: 7px 11px; }")
                              .arg(blend(color, t.bg, fill).name(), t.fg.name(), direct ? QStringLiteral("dashed") : QStringLiteral("solid"),
                                   edge.name()));
    col->addWidget(bubble, 0, mine ? Qt::AlignRight : Qt::AlignLeft);
    bubbles_ << bubble;
    fitBubble(bubble);
    if (mine) {
        row->addStretch(1);
        row->addWidget(colW, 0, Qt::AlignRight);
    } else {
        row->addWidget(avatarL, 0, Qt::AlignTop);
        row->addWidget(colW, 1);
    }
    streamLayout_->addWidget(rowW);
    shownMessages_ << m;
    byId_.insert(m.id, m);
}

int RoomsPage::bubbleWidth() const { return std::max(160, int(scroll_->viewport()->width() * 0.76) - kAvatar); }

// A bubble as wide as its text needs, at most bubbleWidth, and as tall as its wrapped text: a word-wrapped label in
// an aligned layout slot would otherwise keep its one-line size.
void RoomsPage::fitBubble(QLabel* b) const {
    constexpr int padX = 2 * 11 + 2, padY = 2 * 7 + 2;  // the stylesheet's padding and border
    constexpr int slack = 8;                             // the label wraps a word earlier than the metrics say
    const int maxText = bubbleWidth() - padX;
    int textW = 0, textH = 0;
    if (b->textFormat() == Qt::RichText) {
        // a body with mentions: measured as the label lays it out (a text document without margins)
        QTextDocument doc;
        doc.setDefaultFont(b->font());
        doc.setDocumentMargin(0);
        doc.setHtml(b->text());
        doc.setTextWidth(maxText);
        textW = std::min(maxText, int(std::ceil(doc.idealWidth())) + slack);
        doc.setTextWidth(textW);
        textH = int(std::ceil(doc.size().height()));
    } else {
        const QFontMetrics fm(b->font());
        const QRect natural = fm.boundingRect(QRect(0, 0, maxText, 1 << 20), Qt::TextWordWrap, b->text());
        textW = std::min(maxText, natural.width() + slack);
        textH = fm.boundingRect(QRect(0, 0, textW, 1 << 20), Qt::TextWordWrap, b->text()).height();
    }
    b->setFixedSize(textW + padX, textH + padY + 2);
}

// An answer's quote: one line, cut to the bubble width.
void RoomsPage::fitQuote(const Quote& q) const {
    if (!q.label) return;
    q.label->setText(QFontMetrics(q.label->font()).elidedText(q.text, Qt::ElideRight, bubbleWidth() - 12));
}

// Bubbles take at most about three quarters of the width, so a conversation reads left and right.
void RoomsPage::fitBubbles() {
    for (QLabel* b : std::as_const(bubbles_)) fitBubble(b);
    for (const Quote& q : std::as_const(quotes_)) fitQuote(q);
}

void RoomsPage::scrollToEnd() {
    follow_ = true;
    scrollTo(scroll_->verticalScrollBar()->maximum());  // and the new maximum as the rows lay out (rangeChanged)
}

void RoomsPage::scrollTo(int value) {
    settingScroll_ = true;
    scroll_->verticalScrollBar()->setValue(value);
    settingScroll_ = false;
}

// "@" at a word start lists the room's members, filtered by what follows it. The room is read when the list opens
// and only filtered while the user types on.
void RoomsPage::updateMention() {
    static const QRegularExpression openRe(QStringLiteral(R"((?:^|[^\w@])@([A-Za-z0-9-]*)$)"));
    const QTextCursor c = input_->textCursor();
    const QRegularExpressionMatch m =
        c.hasSelection() || !input_->isEnabled() ? QRegularExpressionMatch() : openRe.match(c.block().text().left(c.positionInBlock()));
    if (!m.hasMatch()) {
        mention_->dismiss();
        return;
    }
    const int at = c.block().position() + int(m.capturedStart(1)) - 1;
    if (at != mentionAt_ || !mention_->isVisible()) {
        QList<PaletteEntry> entries;
        if (const std::optional<RoomInfo> room = RoomStore::instance().room(selectedRoom()))
            for (const RoomMember& member : room->members) {
                const irc::MemberState state = irc::stateOf(member);
                PaletteEntry e;
                e.enabled = state != irc::MemberState::Deleted;  // nothing reaches a deleted chat
                e.key = e.enabled ? member.name : QString();
                e.glyph = QStringLiteral("@");
                e.title = member.name;
                e.detail = (member.title.isEmpty() ? tr("Untitled chat") : member.title) + QStringLiteral(" \u00b7 ") + member.address;
                e.hint = memberStateLook(state).word;
                entries << e;
            }
        mention_->list()->setEntries(entries);
        mentionAt_ = at;
    }
    mention_->list()->setQuery(m.captured(1));
    mention_->list()->selectFirst();
    if (!mention_->list()->visibleCount()) {
        mention_->dismiss();
        return;
    }
    mention_->popupAt(input_, true, std::clamp(input_->width(), 300, 480));
    input_->setFocus();
}

// "@partial" becomes "@handle " (plain text: the backend reads the mention from the post's text).
void RoomsPage::acceptMention(const QString& handle) {
    if (handle.isEmpty()) return;  // a greyed member: the list stays
    const int at = mentionAt_;
    QTextCursor c = input_->textCursor();
    const QTextDocument* doc = input_->document();
    mention_->dismiss();
    // the "@" must still be where it was, before the cursor, in the same block
    if (at < 0 || at >= c.position() || doc->characterAt(at) != QLatin1Char('@') || doc->findBlock(at) != c.block()) return;
    c.setPosition(at);
    c.setPosition(input_->textCursor().position(), QTextCursor::KeepAnchor);
    c.insertText(QLatin1Char('@') + handle + QLatin1Char(' '));
    input_->setTextCursor(c);
    input_->setFocus();
}

void RoomsPage::post() {
    const QString id = selectedRoom();
    const QString body = input_->toPlainText().trimmed();
    if (id.isEmpty() || body.isEmpty()) return;
    QString error;
    const std::optional<irc::Reach> reach = irc::userPost(id, body, &error);
    if (!reach) {
        note_->setText(tr("Not sent: %1").arg(error));
        return;
    }
    input_->clear();
    scrollToEnd();  // your post shows at the end, however far up you had read
    // where it went: the chats that have it now, those that get it when they open, and those it never reaches (why)
    QStringList parts;
    if (reach->off) {
        parts << tr("Posted. Room messages are off in Settings \u203a Behavior, so no chat gets it.");
    } else {
        if (!reach->reached.isEmpty()) parts << tr("Delivered to %1.").arg(chatCount(reach->reached.size()));
        if (!reach->waiting.isEmpty())
            parts << tr("%1 waiting (they get it when they open): %2.").arg(reach->waiting.size()).arg(reach->waiting.join(QStringLiteral(", ")));
        if (!reach->unreachable.isEmpty()) parts << tr("Not reached: %1.").arg(reach->unreachable.join(QStringLiteral(", ")));
        if (parts.isEmpty()) parts << tr("Posted. Nobody else is in the room: invite chats to have your posts reach them.");
    }
    note_->setText(parts.join(QLatin1Char(' ')));
}

// A member's Remove from room: asked first, then it leaves (the panel and the note say who).
void RoomsPage::confirmRemove(const RoomMember& m) {
    const QString id = selectedRoom();
    if (id.isEmpty()) return;
    auto* box = new QMessageBox(QMessageBox::Question, tr("Remove from #%1").arg(id), QString(), QMessageBox::Cancel, this);
    box->setObjectName(QStringLiteral("roomsRemoveConfirm"));
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setTextFormat(Qt::PlainText);  // a title from another binary
    box->setText(tr("Remove %1 (\u201c%2\u201d in %3) from #%4?\n\nIt gets no more messages from the room and cannot post its way back "
                    "in. Invite it again to bring it back.")
                     .arg(m.name, m.title.isEmpty() ? tr("Untitled chat") : m.title, m.address, id));
    QPushButton* remove = box->addButton(tr("Remove"), QMessageBox::DestructiveRole);
    remove->setObjectName(QStringLiteral("roomsRemoveConfirmButton"));
    box->setDefaultButton(QMessageBox::Cancel);
    connect(box, &QMessageBox::buttonClicked, this, [this, remove, m, id](QAbstractButton* clicked) {
        if (clicked != remove) return;
        QString error;
        if (!irc::removeFromRoom(id, m.db, m.chat, &error)) {
            note_->setText(tr("%1 was not removed: %2").arg(m.name, error));
            return;
        }
        note_->setText(tr("Removed %1 from #%2. It gets nothing more from the room; invite it again to bring it back.").arg(m.name, id));
        refresh();
        if (selectedRoom() == id) members_->setNotice(tr("%1 was removed from the room.").arg(m.name));
    });
    box->open();
}

void RoomsPage::newRoom() {
    // the picker stays open while the page goes on; it ends with the page
    auto* picker = new RoomInviteDialog(nullptr, this);
    picker->setAttribute(Qt::WA_DeleteOnClose);
    connect(picker, &QDialog::accepted, this, [this, picker] {
        const QString id = RoomStore::slug(picker->roomName());
        QString error;
        const std::optional<RoomInfo> info = RoomStore::instance().create(id, QStringLiteral("you"), membersOf(picker->chosen()), &error);
        if (!info) {
            note_->setText(tr("Not created: %1.").arg(error));
            return;
        }
        refresh();
        selectRoom(id);
        note_->setText(info->members.isEmpty() ? tr("Created #%1 with only you. Invite chats to have your posts reach them.").arg(id)
                                               : tr("Created #%1 with %2. Your posts reach them.").arg(id, chatCount(info->members.size())));
        input_->setFocus();
    });
    picker->open();
}

void RoomsPage::invite() {
    const std::optional<RoomInfo> room = RoomStore::instance().room(selectedRoom());
    if (!room) return;
    auto* picker = new RoomInviteDialog(&*room, this);
    picker->setAttribute(Qt::WA_DeleteOnClose);
    const QString id = room->id;
    connect(picker, &QDialog::accepted, this, [this, picker, id] {
        QString error;
        const QList<RoomMember> members = membersOf(picker->chosen());
        if (!RoomStore::instance().invite(id, members, &error)) {
            note_->setText(tr("Not invited: %1.").arg(error));
            return;
        }
        QStringList names;
        for (const RoomMember& m : members) names << m.name;
        note_->setText(tr("Invited %1 into #%2: %3.").arg(chatCount(members.size()), id, names.join(QStringLiteral(", "))));
        members_->setNotice({});
    });
    picker->open();
}

bool RoomsPage::eventFilter(QObject* watched, QEvent* event) {
    if (watched == input_ && (event->type() == QEvent::KeyPress || event->type() == QEvent::ShortcutOverride)) {
        auto* k = static_cast<QKeyEvent*>(event);
        const int key = k->key();
        const bool enter = key == Qt::Key_Return || key == Qt::Key_Enter;
        // while the "@" list shows it takes its keys, before the host's shortcuts: Enter chooses, never sends
        if (mention_->isVisible() && (enter || key == Qt::Key_Tab || key == Qt::Key_Up || key == Qt::Key_Down || key == Qt::Key_Escape)) {
            if (event->type() == QEvent::ShortcutOverride) k->accept();
            else mention_->handleKey(key);
            return true;
        }
        if (event->type() == QEvent::KeyPress && enter && !(k->modifiers() & Qt::ShiftModifier)) {
            post();
            return true;
        }
    } else if (watched == scroll_->viewport() && event->type() == QEvent::Resize) {
        const auto* resize = static_cast<QResizeEvent*>(event);
        if (resize->size().width() != resize->oldSize().width()) fitBubbles();
    }
    return QWidget::eventFilter(watched, event);
}

void RoomsPage::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    // a narrow panel (Binary Ninja's sidebar) stacks the list over the conversation, the list no taller than it needs
    const bool narrow = event->size().width() < kSideBySideWidth;
    split_->setOrientation(narrow ? Qt::Vertical : Qt::Horizontal);
    list_->setMaximumHeight(narrow ? kNarrowListHeight : QWIDGETSIZE_MAX);
    list_->setMinimumWidth(narrow ? 0 : 200);
    // the members go beside the conversation where there is room; elsewhere the Members button shows them
    const bool wide = event->size().width() >= kMembersWidth;
    if (wide != wide_) {
        wide_ = wide;
        membersButton_->setChecked(wide);
    }
}

void RoomsPage::restyle() {
    const Theme& t = theme();
    QFont title = t.ui;
    title.setWeight(QFont::DemiBold);
    findChild<QLabel*>(QStringLiteral("roomsPageTitle"))->setFont(title);
    QFont roomFont = t.ui;
    roomFont.setPointSizeF(roomFont.pointSizeF() * 1.15);
    roomFont.setWeight(QFont::Bold);
    roomTitle_->setFont(roomFont);
    membersButton_->setFont(t.uiSmall);
    note_->setFont(t.uiSmall);
    setStyleSheet(QStringLiteral("#roomsBar { background: %1; border-bottom: 1px solid %2; }"
                                 "#roomsList { background: %1; border: none; border-right: 1px solid %2; }"
                                 "#roomsList::item { border-bottom: 1px solid %2; }"
                                 "#roomsList::item:selected { background: %3; }"
                                 "#roomsHead { background: %4; border-bottom: 1px solid %2; }"
                                 "#roomsNote, #roomsEmpty, #roomsStreamEmpty { color: %5; }"
                                 "#roomsConvSplit::handle { background: %2; }"
                                 "#roomsDay { color: %5; padding: 10px 0 2px 0; }"
                                 "#roomsTyping { color: %10; font-style: italic; padding: 3px 16px; background: %4; }"
                                 "#roomsStream, #roomsScroll { background: %4; }"
                                 "#roomsComposer { background: %1; border-top: 1px solid %2; }"
                                 "#roomsInput { background: %4; color: %6; border: 1px solid %7; border-radius: 8px; padding: 4px 6px; }"
                                 "#roomsInput:focus { border-color: %8; }"
                                 "#roomsPost { background: %8; color: %9; border: none; border-radius: 8px; padding: 6px 16px; }"
                                 "#roomsPost:disabled { background: %7; }")
                      .arg(t.bg2.name(), t.line.name(), t.accentSoft.name(), t.bg.name(), t.fg3.name(), t.fg.name(), t.line2.name(),
                           t.accent.name(), t.accentFg.name())
                      .arg(t.agent.name()));
}

}  // namespace rk::ui
