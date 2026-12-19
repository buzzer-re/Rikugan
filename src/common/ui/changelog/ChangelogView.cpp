#include "common/ui/changelog/ChangelogView.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QMetaObject>
#include <QMovie>
#include <QPainter>
#include <QPointer>
#include <QRegularExpression>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextFragment>
#include <QTextImageFormat>
#include <QTimer>
#include <QUrl>

#include "common/config/Paths.h"
#include "common/ui/Theme.h"
#include "common/update/Update.h"
#include "common/util/ModuleLifetime.h"

namespace rk::ui {

namespace {

bool remote(const QUrl& url) {
    return (url.scheme() == QLatin1String("https") || url.scheme() == QLatin1String("http")) && !url.host().isEmpty();
}

// The cache file of a picture: its address hashed, the extension kept when it is a plain one.
QString cacheFile(const QUrl& url) {
    const QString dir = paths::home() + QStringLiteral("/cache/notes");
    QString ext = QFileInfo(url.path()).suffix().toLower();
    static const QRegularExpression plain(QStringLiteral("^[a-z0-9]{1,5}$"));
    if (!plain.match(ext).hasMatch()) ext = QStringLiteral("img");
    const QByteArray hash = QCryptographicHash::hash(url.toString(QUrl::FullyEncoded).toUtf8(), QCryptographicHash::Sha256);
    return dir + QLatin1Char('/') + QString::fromLatin1(hash.toHex().left(32)) + QLatin1Char('.') + ext;
}

}  // namespace

ChangelogView::ChangelogView(QWidget* parent) : QTextBrowser(parent) {
    setObjectName(QStringLiteral("rk_changelog"));
    setOpenExternalLinks(true);
    setFrameShape(QFrame::NoFrame);
    document()->setUndoRedoEnabled(false);
    document()->setDocumentMargin(20);
    refit_ = new QTimer(this);
    refit_->setSingleShot(true);
    refit_->setInterval(60);
    connect(refit_, &QTimer::timeout, this, &ChangelogView::fit);
    connect(&ThemeNotifier::instance(), &ThemeNotifier::changed, this, &ChangelogView::restyle);
    restyle();
}

void ChangelogView::restyle() {
    const Theme& t = theme();
    setFont(t.ui);
    QPalette pal = palette();
    pal.setColor(QPalette::Base, t.bg);
    pal.setColor(QPalette::Text, t.fg);
    pal.setColor(QPalette::Link, t.accent);
    pal.setColor(QPalette::LinkVisited, t.accent);
    setPalette(pal);
    setStyleSheet(QStringLiteral("#rk_changelog { background: %1; color: %2; border: none; }").arg(t.bg.name(), t.fg.name()));
    // placeholders are drawn in the theme's colours
    for (auto& [key, p] : pictures_)
        if (p.state != Picture::Ready && !p.at.isEmpty()) publish(key, p);
}

void ChangelogView::setNotes(const QString& markdown) {
    document()->setMarkdown(markdown, QTextDocument::MarkdownFeatures(QTextDocument::MarkdownDialectGitHub |
                                                                       QTextDocument::MarkdownNoHTML));
    // room to read: headings set apart from what came before, paragraphs with air between their lines
    {
        QTextCursor c(document());
        for (QTextBlock b = document()->begin(); b.isValid(); b = b.next()) {
            QTextBlockFormat f = b.blockFormat();
            if (f.headingLevel() > 0) {
                f.setTopMargin(f.headingLevel() <= 2 ? 22 : 16);
                f.setBottomMargin(6);
            } else if (!b.textList()) {
                f.setLineHeight(135, QTextBlockFormat::ProportionalHeight);
                f.setBottomMargin(10);
            }
            c.setPosition(b.position());
            c.setBlockFormat(f);
        }
    }
    // the view's own cursor ends up after the inserted text, and QTextEdit keeps it in sight: back to the top
    setTextCursor(QTextCursor(document()));
    verticalScrollBar()->setValue(0);
    for (auto& [key, p] : pictures_) p.at.clear();
    QStringList wanted;
    for (QTextBlock b = document()->begin(); b.isValid(); b = b.next())
        for (auto it = b.begin(); !it.atEnd(); ++it) {
            const QTextFragment f = it.fragment();
            if (!f.isValid() || !f.charFormat().isImageFormat()) continue;
            const QString key = f.charFormat().toImageFormat().name();
            if (!remote(QUrl(key))) continue;
            Picture& p = pictures_[key];
            // a fragment may hold several pictures in a row: each is one character
            for (int i = 0; i < f.length(); ++i) p.at << f.position() + i;
            if (p.state == Picture::Loading && !p.fetching) {
                p.fetching = true;
                wanted << key;
            }
        }
    fittedWidth_ = 0;
    fit();
    if (!wanted.isEmpty()) fetch(wanted);
}

QVariant ChangelogView::loadResource(int type, const QUrl& url) {
    if (type != QTextDocument::ImageResource) return QTextBrowser::loadResource(type, url);
    // a picture the layout asks for before setNotes() has sized it. Anything outside http(s) gets the "not available"
    // picture: answering nothing would let QTextDocument read the file itself.
    const qreal dpr = devicePixelRatioF();
    const int w = contentWidth();
    const bool web = remote(url);
    QImage img = placeholder((QSizeF(w, web ? w * 9.0 / 16.0 : 48.0) * dpr).toSize(), !web);
    img.setDevicePixelRatio(dpr);
    return QPixmap::fromImage(img);
}

void ChangelogView::fetch(const QStringList& keys) {
    QPointer<ChangelogView> self(this);
    // one after another, in the order the notes show them
    spawnThread([self, keys] {
        for (const QString& key : keys) {
            const QUrl url(key);
            const QString file = cacheFile(url);
            if (QFileInfo(file).size() <= 0) {
                QDir().mkpath(QFileInfo(file).absolutePath());
                const QString part = file + QStringLiteral(".part");
                QString error;
                if (!update::download(url, part, &error) || (QFile::exists(file) && !QFile::remove(file)) ||
                    !QFile::rename(part, file)) {
                    QFile::remove(part);
                }
            }
            QImageReader reader(file);
            const QSize natural = reader.size();
            const bool animated = reader.supportsAnimation() && reader.imageCount() != 1;
            const QImage still = animated ? QImage() : reader.read();
            QMetaObject::invokeMethod(uiAnchor(), [self, key, file, still, animated, natural] {
                if (self) self->arrived(key, file, still, animated, natural);
            }, Qt::QueuedConnection);
        }
    });
}

void ChangelogView::arrived(const QString& key, const QString& file, const QImage& still, bool animated,
                            const QSize& natural) {
    Picture& p = pictures_[key];
    p.fetching = false;
    if (animated && natural.isValid()) {
        p.movie = new QMovie(file, QByteArray(), this);
        p.movie->setCacheMode(QMovie::CacheNone);
        connect(p.movie, &QMovie::frameChanged, this, [this, key] { frame(key); });
        p.natural = natural;
        p.state = Picture::Ready;
    } else if (!still.isNull()) {
        p.still = still;
        p.natural = still.size();
        p.state = Picture::Ready;
    } else {
        p.state = Picture::Failed;
    }
    fittedWidth_ = 0;
    fit();
    if (p.movie && isVisible()) p.movie->start();
}

int ChangelogView::contentWidth() const {
    return qMax(120, viewport()->width() - 2 * int(document()->documentMargin()) - 4);
}

QSize ChangelogView::shownSize(const Picture& p) const {
    const int width = contentWidth();
    if (p.state != Picture::Ready || !p.natural.isValid()) return {width, int(width * 9 / 16)};
    const int w = qMin(width, p.natural.width());
    return {w, qMax(1, int(qRound(double(w) * p.natural.height() / p.natural.width())))};
}

QImage ChangelogView::placeholder(const QSize& pixels, bool failed) const {
    QImage img(pixels.expandedTo(QSize(1, 1)), QImage::Format_ARGB32_Premultiplied);
    const qreal dpr = devicePixelRatioF();
    img.setDevicePixelRatio(dpr);
    const Theme& t = theme();
    img.fill(t.bg2);
    QPainter painter(&img);
    painter.setRenderHint(QPainter::Antialiasing);
    const QRectF r(QPointF(0, 0), QSizeF(pixels) / dpr);
    painter.setPen(QPen(t.line, 1));
    painter.drawRect(r.adjusted(0.5, 0.5, -0.5, -0.5));
    painter.setPen(t.fg3);
    painter.setFont(t.uiSmall);
    painter.drawText(r, Qt::AlignCenter, failed ? tr("Picture not available") : tr("Loading picture\u2026"));
    return img;
}

void ChangelogView::publish(const QString& key, Picture& p) {
    const qreal dpr = devicePixelRatioF();
    const QSize pixels = (QSizeF(shownSize(p)) * dpr).toSize();
    QImage img;
    if (p.state == Picture::Ready && p.movie) {
        if (p.movie->scaledSize() != pixels) p.movie->setScaledSize(pixels);
        img = p.movie->currentImage();
        if (img.size() != pixels) {
            // before its first frame, or the frame of the earlier size: the first frame at this size
            if (p.movie->state() == QMovie::NotRunning) p.movie->jumpToFrame(0);
            img = p.movie->currentImage();
            if (img.size() != pixels && !img.isNull()) img = img.scaled(pixels, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        }
    } else if (p.state == Picture::Ready) {
        img = p.still.scaled(pixels, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }
    if (img.isNull()) img = placeholder(pixels, p.state == Picture::Failed);
    img.setDevicePixelRatio(dpr);
    document()->addResource(QTextDocument::ImageResource, QUrl(key), QPixmap::fromImage(img));
}

void ChangelogView::frame(const QString& key) {
    auto it = pictures_.find(key);
    if (it == pictures_.end() || !it->second.movie || it->second.at.isEmpty()) return;
    QImage img = it->second.movie->currentImage();
    if (img.isNull()) return;
    img.setDevicePixelRatio(devicePixelRatioF());
    document()->addResource(QTextDocument::ImageResource, QUrl(key), QPixmap::fromImage(img));
    for (const int pos : it->second.at) document()->markContentsDirty(pos, 1);
}

void ChangelogView::fit() {
    const int width = contentWidth();
    if (width == fittedWidth_) return;
    fittedWidth_ = width;
    QTextCursor c(document());
    for (auto& [key, p] : pictures_) {
        if (p.at.isEmpty()) continue;
        publish(key, p);
        const QSize s = shownSize(p);
        for (const int pos : p.at) {
            c.setPosition(pos);
            c.setPosition(pos + 1, QTextCursor::KeepAnchor);
            QTextImageFormat f = c.charFormat().toImageFormat();
            if (!f.isValid() || f.name() != key) continue;
            if (qRound(f.width()) == s.width() && qRound(f.height()) == s.height()) {
                document()->markContentsDirty(pos, 1);  // same size, new picture
                continue;
            }
            f.setWidth(s.width());
            f.setHeight(s.height());
            c.setCharFormat(f);
        }
    }
}

void ChangelogView::resizeEvent(QResizeEvent* e) {
    QTextBrowser::resizeEvent(e);
    if (contentWidth() != fittedWidth_) refit_->start();
}

void ChangelogView::showEvent(QShowEvent* e) {
    QTextBrowser::showEvent(e);
    fit();
    for (auto& [key, p] : pictures_) {
        if (!p.movie) continue;
        if (p.movie->state() == QMovie::Paused) p.movie->setPaused(false);
        else if (p.movie->state() == QMovie::NotRunning) p.movie->start();
    }
}

void ChangelogView::hideEvent(QHideEvent* e) {
    QTextBrowser::hideEvent(e);
    for (auto& [key, p] : pictures_)
        if (p.movie && p.movie->state() == QMovie::Running) p.movie->setPaused(true);
}

}  // namespace rk::ui
