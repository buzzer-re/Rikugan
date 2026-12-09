#pragma once
// The panel's Rooms page (header button): the rooms the chats of the databases open here talk in (Rooms.h,
// IrcBridge.h), laid out as a chat. The room list (each room's last message and how many are new); the selected
// room's messages (one row per sender turn: avatar, name, time, then each message in a bubble; your posts on the
// right; an answer quotes the post it answers; a direct message between two members says who it went to, in a dashed
// bubble; the members a message @mentions in their colours; a line per day), which follow their end until the user
// scrolls up, with, beside them, its members (RoomMembersPanel: state, waiting messages, Invite…, open a member's
// chat, remove it; hidden on a narrow page until the Members button shows it); and a box to post as the user (Enter
// sends, "@" completes a member's handle), which reaches every chat in the room, with a note of where the post went.
// + New room names a room and picks its chats (RoomInviteDialog). Everything shown is text from other binaries: plain
// text (only the mentions it names are drawn), never HTML. UI thread.
#include <QHash>
#include <QList>
#include <QPointer>
#include <QWidget>

#include "common/agent/Rooms.h"

QT_FORWARD_DECLARE_CLASS(QLabel)
QT_FORWARD_DECLARE_CLASS(QListWidget)
QT_FORWARD_DECLARE_CLASS(QPlainTextEdit)
QT_FORWARD_DECLARE_CLASS(QPushButton)
QT_FORWARD_DECLARE_CLASS(QToolButton)
QT_FORWARD_DECLARE_CLASS(QScrollArea)
QT_FORWARD_DECLARE_CLASS(QSplitter)
QT_FORWARD_DECLARE_CLASS(QStackedWidget)
QT_FORWARD_DECLARE_CLASS(QTimer)
QT_FORWARD_DECLARE_CLASS(QVBoxLayout)

namespace rk::ui {

class PalettePopup;
class RoomMembersPanel;

class RoomsPage : public QWidget {
    Q_OBJECT
public:
    explicit RoomsPage(QWidget* parent = nullptr);

    void selectRoom(const QString& id);
    QString selectedRoom() const;
    // Called when the page shows or hides: messages that arrive while it shows are read.
    void setShown(bool shown);
    // tests: the shown messages as "sender: text" lines ("sender → recipient: text" for a direct message)
    QString streamText() const;
    // tests: the selected room's "… is typing" line, empty when nobody types
    QString typingLine() const;
    // tests: the line under the composer
    QString noteText() const;

Q_SIGNALS:
    void backRequested();
    // messages posted since the host started that the page has not shown yet, for the header's count
    void unreadChanged(int unread);
    // a member's Open chat: the panel turns to that chat (of any open database) and leaves the page
    void openChatRequested(const QString& dbId, const QString& chatId);

protected:
    void resizeEvent(QResizeEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void refresh(const QString& changed = {});
    void fillList(const QList<RoomInfo>& rooms, const QString& selected);
    void showRoom(const RoomInfo* info, bool rebuild);
    void addMessage(const RoomMessage& m, const RoomMessage* prev, const RoomInfo* room);
    void clearMessages();
    // Follows the end again and goes there; the scroll bar's range changes keep it there while it follows.
    void scrollToEnd();
    void scrollTo(int value);
    // "@" at a word start in the composer: the room's members to mention; choosing one writes "@handle ".
    void updateMention();
    void acceptMention(const QString& handle);
    struct Quote {
        QPointer<QLabel> label;
        QString text;
    };
    void fitBubbles();
    void fitBubble(QLabel* bubble) const;
    void fitQuote(const Quote& quote) const;
    int bubbleWidth() const;
    void post();
    void newRoom();
    void invite();
    void confirmRemove(const RoomMember& member);
    void restyle();
    void showTyping();
    // the members panel, at once when the page shows (one refresh per burst of chat changes), else when it shows
    void scheduleMembers();
    void showMembers(bool on);

    QHash<QString, int> seen_;  // room -> messages seen
    bool baselined_ = false;
    bool shown_ = false;
    int unread_ = 0;
    // the messages follow their end while the scroll bar is there (as the chat's transcript does)
    bool follow_ = true;
    bool settingScroll_ = false;
    // the messages on screen: rows are appended while the room only grows
    QString shownRoom_;
    QList<RoomMessage> shownMessages_;
    QHash<QString, RoomMessage> byId_;  // the shown room's messages, for the posts answers quote
    QList<QLabel*> bubbles_;
    QList<Quote> quotes_;

    QStackedWidget* body_ = nullptr;
    QLabel* empty_ = nullptr;
    QSplitter* split_ = nullptr;
    QListWidget* list_ = nullptr;
    QLabel* roomTitle_ = nullptr;
    QToolButton* membersButton_ = nullptr;
    QSplitter* convSplit_ = nullptr;  // the conversation and the members panel
    RoomMembersPanel* members_ = nullptr;
    QTimer* membersTimer_ = nullptr;
    bool membersOpen_ = true;
    bool wide_ = true;  // room for the members panel beside the conversation
    QScrollArea* scroll_ = nullptr;
    QWidget* stream_ = nullptr;
    QVBoxLayout* streamLayout_ = nullptr;
    QLabel* streamEmpty_ = nullptr;
    QPlainTextEdit* input_ = nullptr;
    QPushButton* send_ = nullptr;
    QLabel* note_ = nullptr;
    QLabel* typing_ = nullptr;
    QTimer* typingDots_ = nullptr;
    int dots_ = 0;
    PalettePopup* mention_ = nullptr;
    int mentionAt_ = -1;  // the "@" the list completes, -1 while it is closed
};

}  // namespace rk::ui
