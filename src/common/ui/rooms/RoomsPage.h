#pragma once
// The panel's Rooms page (header button): the rooms the databases open here talk in (Rooms.h, IrcBridge.h). The room
// list with members and what is new since the host started, the selected room's messages (answers indented), and a
// box to post as the user, which the other open databases may answer. Everything shown is text from other binaries:
// escaped, never rendered as HTML. UI thread.
#include <QHash>
#include <QMetaObject>
#include <QWidget>

QT_FORWARD_DECLARE_CLASS(QLabel)
QT_FORWARD_DECLARE_CLASS(QListWidget)
QT_FORWARD_DECLARE_CLASS(QPlainTextEdit)
QT_FORWARD_DECLARE_CLASS(QPushButton)
QT_FORWARD_DECLARE_CLASS(QSplitter)
QT_FORWARD_DECLARE_CLASS(QStackedWidget)
QT_FORWARD_DECLARE_CLASS(QTextBrowser)

namespace rk::ui {

class RoomsPage : public QWidget {
    Q_OBJECT
public:
    explicit RoomsPage(QWidget* parent = nullptr);

    void selectRoom(const QString& id);
    QString selectedRoom() const;
    // Called when the page shows or hides: messages that arrive while it shows are read.
    void setShown(bool shown);
    // tests: what the stream shows, as plain text
    QString streamText() const;

Q_SIGNALS:
    void backRequested();
    // messages posted since the host started that the page has not shown yet, for the header's count
    void unreadChanged(int unread);

protected:
    void resizeEvent(QResizeEvent* event) override;

private:
    void refresh(const QString& changed = {});
    void showRoom(const QStringList& members);
    void post();
    void newRoom();
    void restyle();

    QString pendingRoom_;              // a room named with New room, not posted in yet
    QHash<QString, int> seen_;         // room -> messages seen
    bool baselined_ = false;
    bool shown_ = false;
    int unread_ = 0;
    QStackedWidget* body_ = nullptr;
    QLabel* empty_ = nullptr;
    QSplitter* split_ = nullptr;
    QListWidget* list_ = nullptr;
    QLabel* header_ = nullptr;
    QTextBrowser* stream_ = nullptr;
    QPlainTextEdit* input_ = nullptr;
    QPushButton* post_ = nullptr;
    QLabel* note_ = nullptr;
};

}  // namespace rk::ui
