#include "common/ui/rooms/RoomMembersPanel.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QMenu>
#include <QToolButton>
#include <QVBoxLayout>

#include "common/agent/ChatIndex.h"
#include "common/agent/Databases.h"
#include "common/agent/DbContext.h"
#include "common/agent/IrcBridge.h"
#include "common/ui/Theme.h"
#include "common/ui/rooms/RoomLook.h"

namespace rk::ui {

namespace {

constexpr int kAvatar = 30;
constexpr int kIndexRole = Qt::UserRole;  // members_ index; -1 for you

bool canOpen(irc::MemberState s) { return s != irc::MemberState::DatabaseClosed && s != irc::MemberState::Deleted; }
// A chat this process can show: not one of another Rikugan's (another IDA, a Binary Ninja), which lives in that app.
bool canOpen(const RoomMember& m, irc::MemberState s) { return canOpen(s) && irc::hostOf(m.db).isEmpty(); }

}  // namespace

RoomMembersPanel::RoomMembersPanel(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("roomsMembersPanel"));
    auto* col = new QVBoxLayout(this);
    col->setContentsMargins(0, 0, 0, 0);
    col->setSpacing(0);
    auto* head = new QWidget(this);
    head->setObjectName(QStringLiteral("roomsMembersHead"));
    auto* row = new QHBoxLayout(head);
    row->setContentsMargins(12, 8, 8, 8);
    title_ = new QLabel(head);
    title_->setObjectName(QStringLiteral("roomsMembersTitle"));
    row->addWidget(title_, 1);
    invite_ = new QToolButton(head);
    invite_->setObjectName(QStringLiteral("roomsInvite"));
    invite_->setText(tr("Invite\u2026"));
    invite_->setToolTip(tr("Invite chats of the open databases into this room"));
    invite_->setCursor(Qt::PointingHandCursor);
    row->addWidget(invite_);
    col->addWidget(head);

    list_ = new QListWidget(this);
    list_->setObjectName(QStringLiteral("roomsMemberList"));
    list_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    list_->setContextMenuPolicy(Qt::CustomContextMenu);
    list_->setSelectionMode(QAbstractItemView::SingleSelection);
    col->addWidget(list_, 1);

    notice_ = new QLabel(this);
    notice_->setObjectName(QStringLiteral("roomsMembersNotice"));
    notice_->setTextFormat(Qt::PlainText);
    notice_->setWordWrap(true);
    notice_->hide();
    col->addWidget(notice_);

    connect(invite_, &QToolButton::clicked, this, &RoomMembersPanel::inviteRequested);
    connect(list_, &QListWidget::customContextMenuRequested, this, &RoomMembersPanel::showMenu);
    connect(list_, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) { open(item); });
    connect(&ThemeNotifier::instance(), &ThemeNotifier::changed, this, &RoomMembersPanel::restyle);
    restyle();
    setRoom(nullptr);
}

void RoomMembersPanel::setRoom(const RoomInfo* room) {
    const QString id = room ? room->id : QString();
    if (id != room_) setNotice({});
    room_ = id;
    invite_->setEnabled(room);
    members_.clear();
    if (room)
        for (RoomMember m : room->members) {
            // the chat's title and its database's address as they are now, when that database is open
            if (const std::shared_ptr<DbContext> db = databases::find(m.db); db && db->dbId == m.db) {
                m.address = irc::databaseAddress(*db);
                if (const ChatEntry* e = db->chats->find(m.chat)) m.title = e->title;
            } else if (const std::optional<RoomMember> now = irc::memberOf(m.db, m.chat)) {
                m.address = now->address;  // open in another Rikugan: as that process publishes it
                m.title = now->title;
            }
            members_ << m;
        }
    title_->setText(room ? tr("Members \u00b7 %1").arg(members_.size() + 1) : tr("Members"));
    const int keep = list_->currentRow();
    list_->clear();
    if (!room) return;
    addUserRow();
    for (int i = 0; i < members_.size(); ++i) addMemberRow(members_[i], i);
    if (keep >= 0 && keep < list_->count()) list_->setCurrentRow(keep);
}

void RoomMembersPanel::setNotice(const QString& text) {
    notice_->setText(text);
    notice_->setVisible(!text.isEmpty());
}

QStringList RoomMembersPanel::rows() const {
    QStringList out;
    for (int i = 0; i < list_->count(); ++i) out << list_->item(i)->data(Qt::AccessibleTextRole).toString();
    return out;
}

void RoomMembersPanel::addUserRow() {
    const Theme& t = theme();
    auto* item = new QListWidgetItem(list_);
    item->setData(kIndexRole, -1);
    const QString you = roomDisplayName(QStringLiteral("you"));
    item->setData(Qt::AccessibleTextRole, you + QStringLiteral(" \u2014 ") + tr("in every room"));
    item->setToolTip(tr("You are in every room: your posts from this page reach every chat in it."));
    auto* w = new QWidget;
    w->setAttribute(Qt::WA_TransparentForMouseEvents);
    auto* row = new QHBoxLayout(w);
    row->setContentsMargins(10, 6, 10, 6);
    row->setSpacing(9);
    auto* avatar = new QLabel(w);
    avatar->setFixedSize(kAvatar, kAvatar);
    avatar->setPixmap(roomAvatar(QStringLiteral("you"), kAvatar, devicePixelRatioF()));
    row->addWidget(avatar, 0, Qt::AlignTop);
    auto* text = new QVBoxLayout;
    text->setSpacing(1);
    QLabel* name = plainLabel(you, w);
    name->setFont(t.uiBold);
    text->addWidget(name);
    QLabel* sub = plainLabel(tr("in every room"), w);
    sub->setFont(t.uiSmall);
    sub->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(t.fg3.name()));
    text->addWidget(sub);
    row->addLayout(text, 1);
    item->setSizeHint(w->sizeHint());
    list_->setItemWidget(item, w);
}

void RoomMembersPanel::addMemberRow(const RoomMember& m, int index) {
    const Theme& t = theme();
    const irc::MemberState state = irc::stateOf(m);
    const MemberStateLook look = memberStateLook(state);
    const int waiting = state == irc::MemberState::Deleted ? 0 : RoomStore::instance().unreadCount(room_, m);
    const QString title = m.title.isEmpty() ? tr("Untitled chat") : m.title;
    const QString host = irc::hostOf(m.db);  // another Rikugan's chat: the app it is in
    const QString where = title + QStringLiteral(" \u00b7 ") + m.address + (host.isEmpty() ? QString() : QStringLiteral(" \u00b7 ") + host);
    const QString waitingText = waiting > 0 ? tr("%1 waiting").arg(waiting) : QString();

    auto* item = new QListWidgetItem(list_);
    item->setData(kIndexRole, index);
    QStringList summary{m.name, look.word, where};
    if (waiting > 0) summary << waitingText;
    item->setData(Qt::AccessibleTextRole, summary.join(QStringLiteral(" \u2014 ")));
    QString tip = tr("%1: \u201c%2\u201d in %3\n%4: %5").arg(m.name, title, m.address, look.word, look.detail);
    if (waiting > 0)
        tip += QLatin1Char('\n') + (waiting == 1 ? tr("1 room message not given to it yet") : tr("%1 room messages not given to it yet").arg(waiting)) +
               tr(": it gets them when its session opens or its next run starts.");
    if (canOpen(m, state)) tip += QLatin1Char('\n') + tr("Double-click to open the chat; right-click for more.");
    else if (!host.isEmpty()) tip += QLatin1Char('\n') + tr("Its chat is open in %1.").arg(host);
    item->setToolTip(tip);

    auto* w = new QWidget;
    w->setAttribute(Qt::WA_TransparentForMouseEvents);
    auto* row = new QHBoxLayout(w);
    row->setContentsMargins(10, 6, 10, 6);
    row->setSpacing(9);
    auto* avatar = new QLabel(w);
    avatar->setFixedSize(kAvatar, kAvatar);
    avatar->setPixmap(roomAvatar(m.name, kAvatar, devicePixelRatioF()));
    row->addWidget(avatar, 0, Qt::AlignTop);
    auto* text = new QVBoxLayout;
    text->setSpacing(1);
    auto* top = new QHBoxLayout;
    top->setSpacing(6);
    auto* name = new ElidedLabel(w);
    name->setFont(t.uiBold);
    const QColor c = roomColor(m.name);
    name->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg((t.dark ? c.lighter(115) : c.darker(115)).name()));
    name->setFullText(m.name);
    top->addWidget(name, 1);
    if (waiting > 0) {
        QLabel* badge = plainLabel(waitingText, w);
        badge->setObjectName(QStringLiteral("roomsMemberWaiting"));
        badge->setFont(t.uiSmall);
        badge->setStyleSheet(QStringLiteral("QLabel { background: %1; color: %2; border-radius: 8px; padding: 0 6px; }")
                                 .arg(blend(t.warn, t.bg, t.dark ? 0.7 : 0.8).name(), t.fg.name()));
        top->addWidget(badge);
    }
    text->addLayout(top);
    auto* sub = new ElidedLabel(w);
    sub->setFont(t.uiSmall);
    sub->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(t.fg2.name()));
    sub->setFullText(where);
    text->addWidget(sub);
    auto* status = new ElidedLabel(w);
    status->setFont(t.uiSmall);
    status->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(t.fg3.name()));
    // the dot is drawn as a character in the state's colour: the label is plain text, so it is its own label
    auto* stateRow = new QHBoxLayout;
    stateRow->setSpacing(4);
    QLabel* dot = plainLabel(QStringLiteral("\u25cf"), w);
    dot->setFont(t.uiSmall);
    dot->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(look.dot.name()));
    stateRow->addWidget(dot);
    status->setFullText(state == irc::MemberState::Closed ? look.word + QStringLiteral(" \u00b7 ") + look.detail : look.word);
    stateRow->addWidget(status, 1);
    text->addLayout(stateRow);
    row->addLayout(text, 1);
    item->setSizeHint(QSize(0, w->sizeHint().height()));
    list_->setItemWidget(item, w);
}

const RoomMember* RoomMembersPanel::memberAt(const QListWidgetItem* item) const {
    const int i = item ? item->data(kIndexRole).toInt() : -1;
    return i >= 0 && i < members_.size() ? &members_[i] : nullptr;
}

void RoomMembersPanel::open(const QListWidgetItem* item) {
    const RoomMember* m = memberAt(item);
    if (m && canOpen(*m, irc::stateOf(*m))) Q_EMIT openChatRequested(m->db, m->chat);
}

void RoomMembersPanel::showMenu(const QPoint& pos) {
    QListWidgetItem* item = list_->itemAt(pos);
    const RoomMember* m = memberAt(item);
    if (!m) return;  // you: nothing to open or remove
    list_->setCurrentItem(item);
    const RoomMember member = *m;
    auto* menu = new QMenu(this);
    menu->setObjectName(QStringLiteral("roomsMemberMenu"));
    menu->setAttribute(Qt::WA_DeleteOnClose);
    QAction* open = menu->addAction(tr("Open chat"));
    open->setObjectName(QStringLiteral("roomsMemberOpen"));
    const irc::MemberState state = irc::stateOf(member);
    open->setEnabled(canOpen(member, state));
    if (const QString host = irc::hostOf(member.db); !host.isEmpty()) open->setText(tr("Open chat (in %1)").arg(host));
    else if (!canOpen(state)) open->setText(tr("Open chat (%1)").arg(memberStateLook(state).word.toLower()));
    connect(open, &QAction::triggered, this, [this, member] { Q_EMIT openChatRequested(member.db, member.chat); });
    menu->addSeparator();
    QAction* remove = menu->addAction(tr("Remove from room\u2026"));
    remove->setObjectName(QStringLiteral("roomsMemberRemove"));
    connect(remove, &QAction::triggered, this, [this, member] { Q_EMIT removeRequested(member); });
    menu->popup(list_->viewport()->mapToGlobal(pos));
}

void RoomMembersPanel::restyle() {
    const Theme& t = theme();
    QFont f = t.ui;
    f.setWeight(QFont::DemiBold);
    title_->setFont(f);
    notice_->setFont(t.uiSmall);
    setStyleSheet(QStringLiteral("#roomsMembersPanel { background: %1; }"
                                 "#roomsMembersHead { background: %1; border-bottom: 1px solid %2; }"
                                 "#roomsMemberList { background: %1; border: none; }"
                                 "#roomsMemberList::item { border-bottom: 1px solid %2; }"
                                 "#roomsMemberList::item:selected { background: %3; }"
                                 "#roomsMembersNotice { color: %4; padding: 6px 12px; border-top: 1px solid %2; }")
                      .arg(t.bg2.name(), t.line.name(), t.accentSoft.name(), t.fg2.name()));
}

}  // namespace rk::ui
