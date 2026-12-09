#pragma once
// The Rooms page's picker for a room's chats, for + New room ("New room": its name and its chats) and for a room's
// Invite… ("Invite to #room"). It says what an invited chat gets (every message posted in the room; a closed chat
// opens to take them), lists every chat of every open database under its database with its title, handle and state,
// filters them, and picks them with check boxes (none at first: the user ticks the chats it wants) and Select all /
// Select none (the chats the filter shows). A room's members show checked and fixed, "already in the room". OK says
// what happens ("Create room with 3 chats", "Invite 2 chats") and is off until a chat is ticked (and, for a new
// room, it is named). UI thread.
#include <QDialog>
#include <QList>
#include <QPair>

#include "common/agent/Rooms.h"

QT_FORWARD_DECLARE_CLASS(QLabel)
QT_FORWARD_DECLARE_CLASS(QLineEdit)
QT_FORWARD_DECLARE_CLASS(QPushButton)
QT_FORWARD_DECLARE_CLASS(QTreeWidget)

namespace rk::ui {

class RoomInviteDialog : public QDialog {
    Q_OBJECT
public:
    // `room` null: a new room, named here; else the room whose members show checked.
    explicit RoomInviteDialog(const RoomInfo* room, QWidget* parent = nullptr);

    QString roomName() const;  // as typed (RoomStore::slug makes it an id)
    // The chats chosen that are not in the room yet: (database id, chat id).
    QList<QPair<QString, QString>> chosen() const;

private:
    void filter(const QString& text);
    void selectShown(bool on);
    void sync();

    bool fresh_ = true;
    QString room_;
    QLineEdit* name_ = nullptr;
    QLineEdit* filter_ = nullptr;
    QTreeWidget* list_ = nullptr;
    QLabel* count_ = nullptr;
    QPushButton* ok_ = nullptr;
};

}  // namespace rk::ui
