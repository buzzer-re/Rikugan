#include "common/ui/rooms/RoomInviteDialog.h"

#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTreeWidget>
#include <QVBoxLayout>

#include "common/agent/IrcBridge.h"
#include "common/ui/Theme.h"
#include "common/ui/rooms/RoomLook.h"

namespace rk::ui {

namespace {

constexpr int kDbRole = Qt::UserRole;
constexpr int kChatRole = Qt::UserRole + 1;
constexpr int kMemberRole = Qt::UserRole + 2;
constexpr int kFindRole = Qt::UserRole + 3;  // what the filter matches: title, handle and database, lowercase

// The chats a room can take: every row under a database that is not a member already.
template <typename F>
void eachChat(QTreeWidget* list, F&& fn) {
    for (int i = 0; i < list->topLevelItemCount(); ++i) {
        QTreeWidgetItem* section = list->topLevelItem(i);
        for (int j = 0; j < section->childCount(); ++j) fn(section->child(j));
    }
}

}  // namespace

RoomInviteDialog::RoomInviteDialog(const RoomInfo* room, QWidget* parent)
    : QDialog(parent), fresh_(!room), room_(room ? room->id : QString()) {
    const Theme& t = theme();
    setObjectName(QStringLiteral("roomsInviteDialog"));
    const QString heading = room ? tr("Invite to #%1").arg(room->id) : tr("New room");
    setWindowTitle(heading);
    auto* layout = new QVBoxLayout(this);
    layout->setSpacing(8);
    QLabel* head = plainLabel(heading, this);
    head->setObjectName(QStringLiteral("roomsInviteHeading"));
    QFont hf = t.ui;
    hf.setPointSizeF(hf.pointSizeF() * 1.2);
    hf.setWeight(QFont::Bold);
    head->setFont(hf);
    layout->addWidget(head);
    QLabel* about = plainLabel(
        fresh_ ? tr("Each chat you invite gets every message posted in the room, and its agent can answer there. A closed chat "
                    "opens to take them. You are in every room.")
               : tr("Each chat you invite gets every message posted in #%1 from now on, and its agent can answer there. A closed "
                    "chat opens to take them.")
                     .arg(room->id),
        this);
    about->setObjectName(QStringLiteral("roomsInviteAbout"));
    about->setWordWrap(true);
    layout->addWidget(about);

    if (fresh_) {
        auto* nameRow = new QHBoxLayout;
        nameRow->addWidget(new QLabel(tr("Room name"), this));
        name_ = new QLineEdit(this);
        name_->setObjectName(QStringLiteral("roomsInviteName"));
        name_->setPlaceholderText(tr("loader-family (letters, digits and dashes)"));
        nameRow->addWidget(name_, 1);
        layout->addLayout(nameRow);
    }

    filter_ = new QLineEdit(this);
    filter_->setObjectName(QStringLiteral("roomsInviteFilter"));
    filter_->setPlaceholderText(tr("Filter chats by title, handle or database"));
    filter_->setClearButtonEnabled(true);
    layout->addWidget(filter_);

    list_ = new QTreeWidget(this);
    list_->setObjectName(QStringLiteral("roomsInviteList"));
    list_->setColumnCount(3);
    list_->setHeaderLabels({tr("Chat"), tr("Handle"), tr("State")});
    list_->header()->setStretchLastSection(false);
    list_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    list_->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    list_->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    list_->setRootIsDecorated(false);
    list_->setItemsExpandable(false);
    list_->setSelectionMode(QAbstractItemView::NoSelection);
    list_->setMinimumSize(520, 280);
    useThemeCheckBoxes(list_);
    layout->addWidget(list_, 1);

    // every chat of every open database, under its database
    const QColor muted = t.fg3;
    QTreeWidgetItem* section = nullptr;
    int inSection = 0;
    const auto closeSection = [&] {
        if (section) section->setText(0, section->text(0) + QStringLiteral("  \u00b7  ") + chatCount(inSection));
    };
    for (const RoomMember& c : irc::openChats()) {
        if (!section || section->data(0, kDbRole).toString() != c.db) {
            closeSection();
            // a database of another Rikugan (another IDA, a Binary Ninja) says which app it is open in
            const QString host = irc::hostOf(c.db);
            const QString label = host.isEmpty() ? c.address : c.address + QStringLiteral("  \u00b7  ") + host;
            section = new QTreeWidgetItem(list_, {label});
            section->setData(0, kDbRole, c.db);
            section->setData(0, kFindRole, label.toLower());
            section->setFlags(Qt::ItemIsEnabled);
            section->setFirstColumnSpanned(true);
            section->setExpanded(true);
            QFont f = t.uiBold;
            section->setFont(0, f);
            inSection = 0;
        }
        ++inSection;
        const bool member = room && room->member(c.db, c.chat);
        const MemberStateLook look = memberStateLook(irc::stateOf(c));
        QString state = member ? tr("already in the room") : look.word;
        if (!member && room && room->wasRemoved(c.db, c.chat)) state += tr(" \u00b7 removed earlier");
        auto* item = new QTreeWidgetItem(section, {c.title.isEmpty() ? tr("Untitled chat") : c.title, c.name.isEmpty() ? QStringLiteral("\u2013") : c.name, state});
        item->setData(0, kDbRole, c.db);
        item->setData(0, kChatRole, c.chat);
        item->setData(0, kMemberRole, member);
        item->setData(0, kFindRole, (c.title + QLatin1Char(' ') + c.name + QLatin1Char(' ') + c.address).toLower());
        item->setFlags(member ? Qt::ItemIsUserCheckable : Qt::ItemIsUserCheckable | Qt::ItemIsEnabled);
        item->setCheckState(0, member ? Qt::Checked : Qt::Unchecked);  // the user ticks the chats to bring in
        if (c.name.isEmpty()) {
            item->setForeground(1, muted);
            item->setToolTip(1, tr("It gets a handle when it joins a room"));
        }
        if (member) item->setToolTip(0, tr("Already in the room"));
        else item->setForeground(2, look.dot);
        item->setToolTip(2, member ? tr("Already in the room") : look.word + QStringLiteral(": ") + look.detail);
    }
    closeSection();
    if (!list_->topLevelItemCount()) {
        auto* none = new QTreeWidgetItem(list_, {tr("No chats in the open databases yet: a chat shows here once it was used.")});
        none->setFirstColumnSpanned(true);
        none->setFlags(Qt::NoItemFlags);
    }

    auto* pick = new QHBoxLayout;
    auto* all = new QPushButton(tr("Select all"), this);
    all->setObjectName(QStringLiteral("roomsInviteSelectAll"));
    all->setAutoDefault(false);
    auto* none = new QPushButton(tr("Select none"), this);
    none->setObjectName(QStringLiteral("roomsInviteSelectNone"));
    none->setAutoDefault(false);
    pick->addWidget(all);
    pick->addWidget(none);
    pick->addStretch(1);
    count_ = new QLabel(this);
    count_->setObjectName(QStringLiteral("roomsInviteCount"));
    count_->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(t.fg3.name()));
    pick->addWidget(count_);
    layout->addLayout(pick);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, this);
    // its own button: the primary look is a property the stylesheet reads when the button is first polished
    ok_ = new QPushButton(this);
    ok_->setObjectName(QStringLiteral("roomsInviteOk"));
    ok_->setProperty("rkPrimary", true);
    ok_->setDefault(true);
    buttons->addButton(ok_, QDialogButtonBox::AcceptRole);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(all, &QPushButton::clicked, this, [this] { selectShown(true); });
    connect(none, &QPushButton::clicked, this, [this] { selectShown(false); });
    connect(filter_, &QLineEdit::textChanged, this, &RoomInviteDialog::filter);
    connect(list_, &QTreeWidget::itemChanged, this, [this] { sync(); });
    if (name_) connect(name_, &QLineEdit::textChanged, this, [this] { sync(); });
    (name_ ? name_ : filter_)->setFocus();
    sync();
}

QString RoomInviteDialog::roomName() const { return name_ ? name_->text().trimmed() : QString(); }

QList<QPair<QString, QString>> RoomInviteDialog::chosen() const {
    QList<QPair<QString, QString>> out;
    eachChat(list_, [&](const QTreeWidgetItem* item) {
        if (!item->data(0, kMemberRole).toBool() && item->checkState(0) == Qt::Checked)
            out.append({item->data(0, kDbRole).toString(), item->data(0, kChatRole).toString()});
    });
    return out;
}

// The chats whose title, handle or database has `text`; a database whose address has it shows all its chats.
void RoomInviteDialog::filter(const QString& text) {
    const QString needle = text.trimmed().toLower();
    for (int i = 0; i < list_->topLevelItemCount(); ++i) {
        QTreeWidgetItem* section = list_->topLevelItem(i);
        const bool whole = needle.isEmpty() || section->data(0, kFindRole).toString().contains(needle);
        int shown = 0;
        for (int j = 0; j < section->childCount(); ++j) {
            QTreeWidgetItem* item = section->child(j);
            const bool show = whole || item->data(0, kFindRole).toString().contains(needle);
            item->setHidden(!show);
            shown += show ? 1 : 0;
        }
        section->setHidden(section->childCount() && !shown);
    }
}

// Select all / Select none: the chats the filter shows (the members stay as they are).
void RoomInviteDialog::selectShown(bool on) {
    {
        const QSignalBlocker block(list_);
        eachChat(list_, [&](QTreeWidgetItem* item) {
            if (!item->data(0, kMemberRole).toBool() && !item->isHidden()) item->setCheckState(0, on ? Qt::Checked : Qt::Unchecked);
        });
    }
    list_->viewport()->update();
    sync();
}

// OK says what it does: a new room needs a name and a chat, an invitation a chat.
void RoomInviteDialog::sync() {
    int selectable = 0;
    eachChat(list_, [&](const QTreeWidgetItem* item) { selectable += item->data(0, kMemberRole).toBool() ? 0 : 1; });
    const qsizetype n = chosen().size();
    count_->setText(tr("%1 of %2 chosen").arg(n).arg(chatCount(selectable)));
    count_->setVisible(selectable > 0);
    if (fresh_) {
        const bool named = !RoomStore::slug(roomName()).isEmpty();
        ok_->setText(n ? tr("Create room with %1").arg(chatCount(n)) : tr("Create room"));
        ok_->setEnabled(named && n > 0);
        ok_->setToolTip(!named ? tr("Name the room first") : n ? QString() : tr("Check the chats to put in the room"));
    } else {
        ok_->setText(n ? tr("Invite %1").arg(chatCount(n)) : tr("Invite"));
        ok_->setEnabled(n > 0);
        ok_->setToolTip(n ? QString() : tr("Check the chats to invite"));
    }
}

}  // namespace rk::ui
