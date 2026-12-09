#pragma once
// What the Rooms page, its members panel and its invite picker share: a sender's name, colour and avatar (initials in
// a disc of its colour), plain-text labels (everything shown is text from other binaries), and how a member chat's
// state reads. UI thread.
#include <QColor>
#include <QLabel>
#include <QPixmap>
#include <QString>

#include "common/agent/IrcBridge.h"

namespace rk::ui {

// "you": the user, in every room.
bool isRoomUser(const QString& who);
QString roomDisplayName(const QString& who);  // "You" for the user, else the handle
// One colour per sender, in the order senders first show up; the user's is the accent.
QColor roomColor(const QString& who);
QString roomInitials(const QString& who);
// A sender's colour for text on the page's background (names, mentions, a direct message's recipient).
QColor roomTextColor(const QString& who);
// A message body as rich text: each `@handle` token naming one of `handles` (lowercase, RoomStore::mentions) bold in
// that member's text colour, everything else escaped plain text with its line breaks and spaces. Empty when it names
// none of them (the body shows as plain text then).
QString roomBodyHtml(const QString& body, const QStringList& handles);
QPixmap roomAvatar(const QString& who, int diameter, qreal dpr);

// A label that shows `text` as plain text, never rich text.
QLabel* plainLabel(const QString& text, QWidget* parent);

// "1 chat", "3 chats"
QString chatCount(qsizetype n);

// How a member's state reads: a word (Working, Online, Offline, Database closed, Chat deleted), what it means for the
// room's messages, and its dot's colour.
struct MemberStateLook {
    QString word;
    QString detail;
    QColor dot;
};
MemberStateLook memberStateLook(irc::MemberState state);

// A one-line label cut with "…" to its width; its full text in the tooltip when cut.
class ElidedLabel : public QLabel {
public:
    explicit ElidedLabel(QWidget* parent = nullptr);
    void setFullText(const QString& text);
    QString fullText() const { return full_; }
    QSize minimumSizeHint() const override;
    QSize sizeHint() const override;

protected:
    void resizeEvent(QResizeEvent* event) override;
    void changeEvent(QEvent* event) override;

private:
    void elide();
    QString full_;
};

}  // namespace rk::ui
