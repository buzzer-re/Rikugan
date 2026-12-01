#pragma once
// The panel's Rooms page (header button): the rooms the databases open here talk in (Rooms.h, IrcBridge.h), laid out
// as a chat. The room list (each room's last message and how many are new), the selected room's members, its messages
// (one row per sender turn: avatar, name, time, then each message in a bubble; your posts on the right; an answer
// quotes the post it answers; a line per day), and a box to post as the user (Enter sends), which reaches the other
// open databases. Everything shown is text from other binaries: plain text, never HTML. UI thread.
#include <QHash>
#include <QList>
#include <QPointer>
#include <QWidget>

#include "common/agent/Rooms.h"

QT_FORWARD_DECLARE_CLASS(QLabel)
QT_FORWARD_DECLARE_CLASS(QListWidget)
QT_FORWARD_DECLARE_CLASS(QPlainTextEdit)
QT_FORWARD_DECLARE_CLASS(QPushButton)
QT_FORWARD_DECLARE_CLASS(QScrollArea)
QT_FORWARD_DECLARE_CLASS(QSplitter)
QT_FORWARD_DECLARE_CLASS(QStackedWidget)
QT_FORWARD_DECLARE_CLASS(QTimer)
QT_FORWARD_DECLARE_CLASS(QVBoxLayout)

namespace rk::ui {

class RoomsPage : public QWidget {
    Q_OBJECT
public:
    explicit RoomsPage(QWidget* parent = nullptr);

    void selectRoom(const QString& id);
    QString selectedRoom() const;
    // Called when the page shows or hides: messages that arrive while it shows are read.
    void setShown(bool shown);
    // tests: the shown messages as "sender: text" lines
    QString streamText() const;
    // tests: the selected room's "… is typing" line, empty when nobody types
    QString typingLine() const;

Q_SIGNALS:
    void backRequested();
    // messages posted since the host started that the page has not shown yet, for the header's count
    void unreadChanged(int unread);

protected:
    void resizeEvent(QResizeEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void refresh(const QString& changed = {});
    void fillList(const QList<RoomInfo>& rooms, const QString& selected);
    void showRoom(const RoomInfo* info, bool rebuild);
    void addMessage(const RoomMessage& m, const RoomMessage* prev);
    void clearMessages();
    void scrollToEnd();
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
    void restyle();
    void showTyping();

    QString pendingRoom_;       // a room named with New room, not posted in yet
    QHash<QString, int> seen_;  // room -> messages seen
    bool baselined_ = false;
    bool shown_ = false;
    int unread_ = 0;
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
    QLabel* roomMembers_ = nullptr;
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
};

}  // namespace rk::ui
