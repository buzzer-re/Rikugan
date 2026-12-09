#include "common/ui/rooms/RoomLook.h"

#include <QHash>
#include <QPainter>
#include <QRegularExpression>
#include <QResizeEvent>

#include "common/ui/Theme.h"

namespace rk::ui {

bool isRoomUser(const QString& who) { return who == QLatin1String("you"); }

QString roomDisplayName(const QString& who) { return isRoomUser(who) ? QObject::tr("You") : who; }

// in the order senders first show up, so two databases differ until the palette runs out
QColor roomColor(const QString& who) {
    const Theme& t = theme();
    if (isRoomUser(who)) return t.accent;
    static QHash<QString, int> slots;  // UI thread only
    const auto it = slots.constFind(who);
    const int slot = it != slots.constEnd() ? *it : int(slots.size());
    if (it == slots.constEnd()) slots.insert(who, slot);
    const QColor palette[] = {t.agent, t.web, t.warn, t.workspace, t.ok, t.sym, t.addr};
    return palette[size_t(slot) % (sizeof(palette) / sizeof(palette[0]))];
}

QColor roomTextColor(const QString& who) {
    const QColor c = roomColor(who);
    return theme().dark ? c.lighter(115) : c.darker(115);
}

QString roomBodyHtml(const QString& body, const QStringList& handles) {
    if (handles.isEmpty()) return {};
    // the tokens RoomStore::mentions reads
    static const QRegularExpression at(QStringLiteral("(?<![\\w@])@([A-Za-z0-9][A-Za-z0-9-]*[A-Za-z0-9])"));
    const auto plain = [](QStringView s) { return s.toString().toHtmlEscaped().replace(QLatin1Char('\n'), QStringLiteral("<br>")); };
    QString html;
    qsizetype from = 0;
    for (auto it = at.globalMatch(body); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        const QString name = m.captured(1).toLower();
        if (!handles.contains(name)) continue;
        html += plain(QStringView(body).mid(from, m.capturedStart(0) - from));
        html += QStringLiteral("<span style=\"color: %1; font-weight: bold;\">%2</span>").arg(roomTextColor(name).name(), m.captured(0));
        from = m.capturedEnd(0);
    }
    if (html.isEmpty()) return {};
    html += plain(QStringView(body).mid(from));
    return QStringLiteral("<div style=\"white-space: pre-wrap;\">") + html + QStringLiteral("</div>");
}

// Two characters: a handle's first two words (amber-fox: AF), else the name's first, then its first digit (hv1360.elf:
// H1), else its second.
QString roomInitials(const QString& who) {
    if (isRoomUser(who)) return QObject::tr("You").left(2).toUpper();
    const QStringList words = who.split(QLatin1Char('-'), Qt::SkipEmptyParts);
    if (words.size() >= 2 && words[0][0].isLetter() && words[1][0].isLetter()) return QString(words[0][0]).toUpper() + QString(words[1][0]).toUpper();
    const QString stem = who.section(QLatin1Char('.'), 0, 0).isEmpty() ? who : who.section(QLatin1Char('.'), 0, 0);
    QString alnum;
    for (const QChar ch : stem)
        if (ch.isLetterOrNumber()) alnum += ch.toUpper();
    if (alnum.isEmpty()) return QStringLiteral("?");
    for (qsizetype i = 1; i < alnum.size(); ++i)
        if (alnum[i].isDigit() && !alnum[0].isDigit()) return QString(alnum[0]) + alnum[i];
    return alnum.left(2);
}

QPixmap roomAvatar(const QString& who, int diameter, qreal dpr) {
    const Theme& t = theme();
    const QColor c = roomColor(who);
    QPixmap pm(QSize(diameter, diameter) * dpr);
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(blend(c, t.bg, t.dark ? 0.55 : 0.75));
    p.drawEllipse(QRectF(0.5, 0.5, diameter - 1, diameter - 1));
    QFont f = t.uiBold;
    f.setPixelSize(std::max(9, diameter * 2 / 5));
    p.setFont(f);
    p.setPen(t.dark ? t.fg : c.darker(160));
    p.drawText(QRect(0, 0, diameter, diameter), Qt::AlignCenter, roomInitials(who));
    return pm;
}

QLabel* plainLabel(const QString& text, QWidget* parent) {
    auto* l = new QLabel(parent);
    l->setTextFormat(Qt::PlainText);  // text from other binaries: never rich text
    l->setText(text);
    return l;
}

QString chatCount(qsizetype n) { return n == 1 ? QObject::tr("1 chat") : QObject::tr("%1 chats").arg(n); }

MemberStateLook memberStateLook(irc::MemberState state) {
    const Theme& t = theme();
    switch (state) {
    case irc::MemberState::Running:
        return {QObject::tr("Working"), QObject::tr("its agent is working; it reads new messages at its next step"), t.agent};
    case irc::MemberState::Open:
        return {QObject::tr("Online"), QObject::tr("idle; a new message wakes it"), t.ok};
    case irc::MemberState::Closed:
        return {QObject::tr("Offline"), QObject::tr("opens for new messages"), t.fg3};
    case irc::MemberState::DatabaseClosed:
        return {QObject::tr("Database closed"), QObject::tr("messages wait until its database is open again"), t.warn};
    case irc::MemberState::Deleted:
        return {QObject::tr("Chat deleted"), QObject::tr("it gets nothing more"), t.err};
    }
    return {};
}

ElidedLabel::ElidedLabel(QWidget* parent) : QLabel(parent) { setTextFormat(Qt::PlainText); }

void ElidedLabel::setFullText(const QString& text) {
    full_ = text;
    elide();
    updateGeometry();
}

QSize ElidedLabel::minimumSizeHint() const { return {0, QLabel::minimumSizeHint().height()}; }

QSize ElidedLabel::sizeHint() const {
    return {fontMetrics().horizontalAdvance(full_) + 2 * margin() + 2, QLabel::sizeHint().height()};
}

void ElidedLabel::resizeEvent(QResizeEvent* event) {
    QLabel::resizeEvent(event);
    elide();
}

void ElidedLabel::changeEvent(QEvent* event) {
    QLabel::changeEvent(event);
    if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange) elide();
}

void ElidedLabel::elide() {
    const QString shown = fontMetrics().elidedText(full_, Qt::ElideRight, std::max(0, width() - 2 * margin()));
    if (shown != text()) setText(shown);
    setToolTip(shown == full_ ? QString() : full_);
}

}  // namespace rk::ui
