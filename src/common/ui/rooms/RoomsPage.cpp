#include "common/ui/rooms/RoomsPage.h"

#include <algorithm>

#include <QDateTime>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QLocale>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QSplitter>
#include <QStackedWidget>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include "common/agent/IrcBridge.h"
#include "common/ui/Theme.h"

namespace rk::ui {

namespace {

constexpr int kSideBySideWidth = 640;
constexpr int kNarrowListHeight = 140;  // the room list over the conversation: about three rooms
constexpr int kShown = 300;          // messages a room shows
constexpr int kAvatar = 30;          // avatar diameter
constexpr qint64 kGroupMs = 5 * 60 * 1000;  // a sender's messages this close share one header
constexpr int kQuote = 110;          // characters of the post an answer quotes

bool isUser(const QString& who) { return who == QLatin1String("you"); }

QString displayName(const QString& who) { return isUser(who) ? QObject::tr("You") : who; }

// One colour per sender, in the order senders first show up (so two databases differ until the palette runs out);
// the user's is the accent.
QColor senderColor(const QString& who) {
    const Theme& t = theme();
    if (isUser(who)) return t.accent;
    static QHash<QString, int> slots;  // UI thread only
    const auto it = slots.constFind(who);
    const int slot = it != slots.constEnd() ? *it : int(slots.size());
    if (it == slots.constEnd()) slots.insert(who, slot);
    const QColor palette[] = {t.agent, t.web, t.warn, t.workspace, t.ok, t.sym, t.addr};
    return palette[size_t(slot) % (sizeof(palette) / sizeof(palette[0]))];
}

// Two characters for an avatar: the name's first, then its first digit (hv1360.elf: H1), else its second.
QString initials(const QString& who) {
    if (isUser(who)) return QObject::tr("You").left(2).toUpper();
    const QString stem = who.section(QLatin1Char('.'), 0, 0).isEmpty() ? who : who.section(QLatin1Char('.'), 0, 0);
    QString alnum;
    for (const QChar ch : stem)
        if (ch.isLetterOrNumber()) alnum += ch.toUpper();
    if (alnum.isEmpty()) return QStringLiteral("?");
    for (qsizetype i = 1; i < alnum.size(); ++i)
        if (alnum[i].isDigit() && !alnum[0].isDigit()) return QString(alnum[0]) + alnum[i];
    return alnum.left(2);
}

// The sender's initials in a disc of its colour.
QPixmap avatar(const QString& who, qreal dpr) {
    const Theme& t = theme();
    const QColor c = senderColor(who);
    QPixmap pm(QSize(kAvatar, kAvatar) * dpr);
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(blend(c, t.bg, t.dark ? 0.55 : 0.75));
    p.drawEllipse(QRectF(0.5, 0.5, kAvatar - 1, kAvatar - 1));
    QFont f = t.uiBold;
    f.setPixelSize(12);
    p.setFont(f);
    p.setPen(t.dark ? t.fg : c.darker(160));
    p.drawText(QRect(0, 0, kAvatar, kAvatar), Qt::AlignCenter, initials(who));
    return pm;
}

QLabel* plainLabel(const QString& text, QWidget* parent) {
    auto* l = new QLabel(parent);
    l->setTextFormat(Qt::PlainText);  // text from other binaries: never rich text
    l->setText(text);
    return l;
}

QString dayLabel(const QDate& d) {
    const QDate today = QDate::currentDate();
    if (d == today) return QObject::tr("Today");
    if (d == today.addDays(-1)) return QObject::tr("Yesterday");
    return QLocale().toString(d, QLocale::LongFormat);
}

QString preview(const RoomMessage& m) {
    const QString first = m.body.section(QLatin1Char('\n'), 0, 0).simplified();
    return displayName(m.from) + QStringLiteral(": ") + first;
}

// "b.bndb is typing", "a and b are typing", "3 databases are typing" (without the dots)
QString typingText(const QStringList& who) {
    if (who.size() == 1) return QObject::tr("%1 is typing").arg(who.first());
    if (who.size() == 2) return QObject::tr("%1 and %2 are typing").arg(who[0], who[1]);
    return QObject::tr("%n databases are typing", nullptr, int(who.size()));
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
    empty_ = new QLabel(tr("No rooms yet.\n\nA room is a shared conversation between the binaries open in Binary Ninja's tabs. "
                           "An agent starts one when it posts to agent://#name, or start one yourself with + New room. "
                           "Each post reaches the other open databases, and their agents answer here."),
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
    // the room's name and who is in it
    auto* head = new QWidget(pane);
    head->setObjectName(QStringLiteral("roomsHead"));
    auto* headCol = new QVBoxLayout(head);
    headCol->setContentsMargins(14, 8, 14, 8);
    headCol->setSpacing(1);
    roomTitle_ = plainLabel(QString(), head);
    roomTitle_->setObjectName(QStringLiteral("roomsTitle"));
    headCol->addWidget(roomTitle_);
    roomMembers_ = plainLabel(QString(), head);
    roomMembers_->setObjectName(QStringLiteral("roomsMembers"));
    roomMembers_->setWordWrap(true);
    headCol->addWidget(roomMembers_);
    col->addWidget(head);
    // the messages
    scroll_ = new QScrollArea(pane);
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
    col->addWidget(scroll_, 1);
    // "b.bndb is typing…" while another database's agent writes an answer here
    typing_ = new QLabel(pane);
    typing_->setObjectName(QStringLiteral("roomsTyping"));
    typing_->setTextFormat(Qt::PlainText);
    typing_->hide();
    col->addWidget(typing_);
    typingDots_ = new QTimer(this);  // runs only while someone types and the page shows
    typingDots_->setInterval(450);
    connect(typingDots_, &QTimer::timeout, this, [this] {
        dots_ = (dots_ + 1) % 4;
        showTyping();
    });
    // the composer
    auto* composer = new QWidget(pane);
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
    note_->setText(tr("Enter sends, Shift+Enter starts a new line. Your post reaches every other open database."));
    cRow->addWidget(note_);
    col->addWidget(composer);
    split_->addWidget(pane);
    split_->setStretchFactor(0, 1);
    split_->setStretchFactor(1, 3);
    body_->addWidget(split_);
    layout->addWidget(body_, 1);

    connect(back, &QToolButton::clicked, this, &RoomsPage::backRequested);
    connect(add, &QToolButton::clicked, this, &RoomsPage::newRoom);
    // queued: the list is rebuilt, never inside its own signal
    connect(list_, &QListWidget::currentItemChanged, this, [this] { refresh(); }, Qt::QueuedConnection);
    connect(send_, &QPushButton::clicked, this, &RoomsPage::post);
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
    for (const RoomMessage& m : shownMessages_) lines << displayName(m.from) + QStringLiteral(": ") + m.body;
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

// The selected room's "… is typing" line, its dots moving only while it shows.
void RoomsPage::showTyping() {
    const QString id = selectedRoom();
    const QStringList who = id.isEmpty() ? QStringList() : RoomStore::instance().typing(id);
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
    if (listed(pendingRoom_)) pendingRoom_.clear();
    if (selected.isEmpty() || (!listed(selected) && selected != pendingRoom_))
        selected = !rooms.isEmpty() ? rooms.first().id : pendingRoom_;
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
        const QStringList who = RoomStore::instance().typing(r.id);
        const QList<RoomMessage> last = RoomStore::instance().messages(r.id, 1);
        const QString sub = !who.isEmpty() ? typingText(who)
                            : last.isEmpty() ? tr("no messages")
                                             : preview(last.first());
        addRow(r.id, sub, std::max(0, r.messages - seen_.value(r.id, 0)), !who.isEmpty());
    }
    if (!pendingRoom_.isEmpty()) addRow(pendingRoom_, tr("new: send a message to start it"), 0, false);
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
    QStringList who;
    if (info)
        for (const QString& m : info->members) who << m;
    roomMembers_->setText(id.isEmpty() ? QString()
                          : who.isEmpty() ? tr("Only you so far. Your post reaches every other open database.")
                                          : tr("%n database(s): %1", nullptr, int(who.size())).arg(who.join(QStringLiteral(", "))));
    const QList<RoomMessage> msgs = id.isEmpty() ? QList<RoomMessage>() : RoomStore::instance().messages(id, kShown);
    // append when the room only grew; otherwise draw it again
    bool grows = !rebuild && id == shownRoom_ && msgs.size() >= shownMessages_.size();
    for (qsizetype i = 0; grows && i < shownMessages_.size(); ++i) grows = msgs[i].id == shownMessages_[i].id;
    const QScrollBar* bar = scroll_->verticalScrollBar();
    const bool atEnd = bar->value() >= bar->maximum() - 24;
    if (!grows) clearMessages();
    shownRoom_ = id;
    const qsizetype from = shownMessages_.size();
    for (qsizetype i = from; i < msgs.size(); ++i) addMessage(msgs[i], i ? &msgs[i - 1] : nullptr);
    streamEmpty_->setVisible(!id.isEmpty() && msgs.isEmpty());
    if (!grows || (msgs.size() > from && (atEnd || isUser(msgs.last().from)))) scrollToEnd();
}

void RoomsPage::addMessage(const RoomMessage& m, const RoomMessage* prev) {
    const Theme& t = theme();
    const QColor color = senderColor(m.from);
    const bool mine = isUser(m.from);
    const QDateTime when = QDateTime::fromMSecsSinceEpoch(m.ts);
    // a new day: its line
    if (!prev || QDateTime::fromMSecsSinceEpoch(prev->ts).date() != when.date()) {
        QLabel* day = plainLabel(dayLabel(when.date()), stream_);
        day->setObjectName(QStringLiteral("roomsDay"));
        day->setAlignment(Qt::AlignCenter);
        streamLayout_->addWidget(day);
    }
    // the same sender a moment later, not answering anything: the same turn, no new header
    const bool continued = prev && prev->from == m.from && m.replyTo.isEmpty() && m.ts - prev->ts < kGroupMs &&
                           QDateTime::fromMSecsSinceEpoch(prev->ts).date() == when.date();

    auto* rowW = new QWidget(stream_);
    auto* row = new QHBoxLayout(rowW);
    row->setContentsMargins(0, continued ? 0 : 8, 0, 0);
    row->setSpacing(8);
    // your own posts carry no avatar; a continued turn keeps the avatar's room empty
    QLabel* avatarL = nullptr;
    if (!mine) {
        avatarL = new QLabel(rowW);
        avatarL->setFixedSize(kAvatar, kAvatar);
        if (!continued) avatarL->setPixmap(avatar(m.from, devicePixelRatioF()));
    }
    auto* colW = new QWidget(rowW);
    auto* col = new QVBoxLayout(colW);
    col->setContentsMargins(0, 0, 0, 0);
    col->setSpacing(3);
    if (!continued) {
        auto* head = new QHBoxLayout;
        head->setSpacing(6);
        QLabel* name = plainLabel(displayName(m.from), colW);
        QFont nf = t.ui;
        nf.setWeight(QFont::DemiBold);
        name->setFont(nf);
        name->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg((t.dark ? color.lighter(115) : color.darker(115)).name()));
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
    // an answer quotes the post it answers
    if (!m.replyTo.isEmpty()) {
        const auto it = byId_.constFind(m.replyTo);
        const QString quoted = it == byId_.constEnd() ? tr("an earlier post")
                                                       : displayName(it->from) + QStringLiteral(": ") +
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
    QLabel* bubble = plainLabel(m.body, colW);
    bubble->setObjectName(QStringLiteral("roomsBubble"));
    bubble->setWordWrap(true);
    bubble->setTextInteractionFlags(Qt::TextSelectableByMouse);
    bubble->setFont(t.ui);
    bubble->setStyleSheet(QStringLiteral("QLabel { background: %1; color: %2; border: 1px solid %3; border-radius: 10px; padding: 7px 11px; }")
                              .arg(blend(color, t.bg, t.dark ? 0.84 : 0.9).name(), t.fg.name(), blend(color, t.bg, t.dark ? 0.7 : 0.78).name()));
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
    const QFontMetrics fm(b->font());
    const int maxText = bubbleWidth() - padX;
    const QRect natural = fm.boundingRect(QRect(0, 0, maxText, 1 << 20), Qt::TextWordWrap, b->text());
    const int textW = std::min(maxText, natural.width() + slack);
    const QRect wrapped = fm.boundingRect(QRect(0, 0, textW, 1 << 20), Qt::TextWordWrap, b->text());
    b->setFixedSize(textW + padX, wrapped.height() + padY + 2);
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
    // after the new rows are laid out
    QMetaObject::invokeMethod(
        this, [this] { scroll_->verticalScrollBar()->setValue(scroll_->verticalScrollBar()->maximum()); }, Qt::QueuedConnection);
}

void RoomsPage::post() {
    const QString id = selectedRoom();
    const QString body = input_->toPlainText().trimmed();
    if (id.isEmpty() || body.isEmpty()) return;
    QString error;
    if (!irc::userPost(id, body, &error)) {
        note_->setText(tr("Not sent: %1").arg(error));
        return;
    }
    input_->clear();
    note_->setText(tr("Sent. The other open databases answer here."));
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

bool RoomsPage::eventFilter(QObject* watched, QEvent* event) {
    if (watched == input_ && event->type() == QEvent::KeyPress) {
        const auto* k = static_cast<QKeyEvent*>(event);
        if ((k->key() == Qt::Key_Return || k->key() == Qt::Key_Enter) && !(k->modifiers() & Qt::ShiftModifier)) {
            post();
            return true;
        }
    } else if (watched == scroll_->viewport() && event->type() == QEvent::Resize) {
        fitBubbles();
    }
    return QWidget::eventFilter(watched, event);
}

void RoomsPage::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    // a narrow panel (Binary Ninja's sidebar) stacks the list over the conversation, the list no taller than it needs
    const bool narrow = event->size().width() < kSideBySideWidth;
    split_->setOrientation(narrow ? Qt::Vertical : Qt::Horizontal);
    list_->setMaximumHeight(narrow ? kNarrowListHeight : QWIDGETSIZE_MAX);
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
    roomMembers_->setFont(t.uiSmall);
    note_->setFont(t.uiSmall);
    setStyleSheet(QStringLiteral("#roomsBar { background: %1; border-bottom: 1px solid %2; }"
                                 "#roomsList { background: %1; border: none; border-right: 1px solid %2; }"
                                 "#roomsList::item { border-bottom: 1px solid %2; }"
                                 "#roomsList::item:selected { background: %3; }"
                                 "#roomsHead { background: %4; border-bottom: 1px solid %2; }"
                                 "#roomsMembers, #roomsNote, #roomsEmpty, #roomsStreamEmpty { color: %5; }"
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
