#pragma once
// The Rooms page's side panel: who is in the selected room. "Members" with their count and Invite…, then one row per
// member: you first (in every room, never removable), then each chat with its avatar, handle, title and database, where
// it is now (irc::stateOf: Working, Online, Offline, Database closed, Chat deleted) and how many of the room's
// messages it has not been given yet ("N waiting"). A member's menu (right click) opens its chat (also a double click;
// not for a closed database or a deleted chat) or removes it from the room. A line under the list says who was
// removed. Plain text only. UI thread.
#include <QWidget>

#include "common/agent/Rooms.h"

QT_FORWARD_DECLARE_CLASS(QLabel)
QT_FORWARD_DECLARE_CLASS(QListWidget)
QT_FORWARD_DECLARE_CLASS(QListWidgetItem)
QT_FORWARD_DECLARE_CLASS(QMenu)
QT_FORWARD_DECLARE_CLASS(QToolButton)

namespace rk::ui {

class RoomMembersPanel : public QWidget {
    Q_OBJECT
public:
    explicit RoomMembersPanel(QWidget* parent = nullptr);

    // The room shown (null: none). Reads each member's state and waiting count now.
    void setRoom(const RoomInfo* room);
    // A line under the list ("amber-fox was removed"); empty hides it. A different room clears it.
    void setNotice(const QString& text);
    QSize sizeHint() const override { return {300, QWidget::sizeHint().height()}; }
    // tests: each row as "handle — State — title · address[ — N waiting]", you first
    QStringList rows() const;

Q_SIGNALS:
    void inviteRequested();
    void openChatRequested(const QString& dbId, const QString& chatId);
    void removeRequested(const rk::RoomMember& member);

private:
    void addUserRow();
    void addMemberRow(const RoomMember& m, int index);
    void showMenu(const QPoint& pos);
    void open(const QListWidgetItem* item);
    const RoomMember* memberAt(const QListWidgetItem* item) const;
    void restyle();

    QString room_;
    QList<RoomMember> members_;  // as shown: the live title and address when its database is open
    QLabel* title_ = nullptr;
    QToolButton* invite_ = nullptr;
    QListWidget* list_ = nullptr;
    QLabel* notice_ = nullptr;
};

}  // namespace rk::ui
