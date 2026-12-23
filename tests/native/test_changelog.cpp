// The What's new window: when release notes pop up, and the notes view against a local web server (pictures fitted to the
// width, animated GIFs playing, pictures kept for offline use, local files never read, a release's notes downloaded
// from the release).
#include <QDir>
#include <QFile>
#include <QImage>
#include <QPixmap>
#include <QScrollBar>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTextBlock>
#include <QTextDocument>
#include <QTextFragment>
#include <QTextImageFormat>
#include <QtTest>

#include "TestEnv.h"
#include "common/config/Paths.h"
#include "common/ui/changelog/ChangelogView.h"
#include "common/ui/changelog/ChangelogWindow.h"
#include "common/update/Update.h"
#include "common/update/WhatsNew.h"

using namespace rk;
using rk::ui::ChangelogView;

namespace {

// 8x8, two frames: red, then blue, 60 ms each, looping
const char kGif[] =
    "\x47\x49\x46\x38\x39\x61\x08\x00\x08\x00\x81\x00\x00\xff\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x21\xff\x0b"
    "\x4e\x45\x54\x53\x43\x41\x50\x45\x32\x2e\x30\x03\x01\x00\x00\x00\x21\xf9\x04\x00\x06\x00\x00\x00\x2c\x00\x00\x00"
    "\x00\x08\x00\x08\x00\x00\x08\x0f\x00\x01\x08\x1c\x48\xb0\xa0\xc1\x83\x08\x13\x2a\x4c\x18\x10\x00\x21\xf9\x04\x01"
    "\x06\x00\x01\x00\x2c\x00\x00\x00\x00\x08\x00\x08\x00\x81\x00\x00\xff\x00\x00\x00\x00\x00\x00\x00\x00\x00\x08\x0f"
    "\x00\x01\x08\x1c\x48\xb0\xa0\xc1\x83\x08\x13\x2a\x4c\x18\x10\x00\x3b";

// The picture the view shows for `url` (its resource), as an image.
QImage shown(ChangelogView& view, const QString& url) {
    const QVariant v = view.document()->resource(QTextDocument::ImageResource, QUrl(url));
    return v.canConvert<QPixmap>() ? v.value<QPixmap>().toImage() : QImage();
}

QColor middle(const QImage& img) { return img.isNull() ? QColor() : img.pixelColor(img.width() / 2, img.height() / 2); }

// The size the document lays `url` out at.
QSizeF laidOut(ChangelogView& view, const QString& url) {
    for (QTextBlock b = view.document()->begin(); b.isValid(); b = b.next())
        for (auto it = b.begin(); !it.atEnd(); ++it)
            if (it.fragment().charFormat().isImageFormat()) {
                const QTextImageFormat f = it.fragment().charFormat().toImageFormat();
                if (f.name() == url) return {f.width(), f.height()};
            }
    return {};
}

}  // namespace

class ChangelogTest : public QObject {
    Q_OBJECT
    QTemporaryDir site;
    QTcpServer server;
    QString base;

    bool startServer() {
        if (!server.listen(QHostAddress::LocalHost)) return false;
        base = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        return true;
    }

private Q_SLOTS:
    void initTestCase() {
        QVERIFY(site.isValid());
        QImage wide(1600, 1000, QImage::Format_RGB32);
        wide.fill(QColor(0, 200, 0));
        QVERIFY(wide.save(site.filePath(QStringLiteral("wide.png"))));
        QFile gif(site.filePath(QStringLiteral("anim.gif")));
        QVERIFY(gif.open(QIODevice::WriteOnly));
        gif.write(kGif, sizeof(kGif) - 1);
        gif.close();
        QDir().mkpath(site.filePath(QStringLiteral("download/v9.9.9")));
        QFile notes(site.filePath(QStringLiteral("download/v9.9.9/rikugan-9.9.9-notes.md")));
        QVERIFY(notes.open(QIODevice::WriteOnly));
        notes.write("### Faster everything\n\nRikugan 9.9.9 is here.\n");
        notes.close();
        connect(&server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket* socket = server.nextPendingConnection()) {
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                    const QByteArray request = socket->property("request").toByteArray() + socket->readAll();
                    if (!request.contains("\r\n\r\n")) {
                        socket->setProperty("request", request);
                        return;
                    }
                    const QByteArray path = request.split(' ').value(1);
                    QByteArray body;
                    if (path == "/wide.png" || path == "/anim.gif" || path == "/download/v9.9.9/rikugan-9.9.9-notes.md") {
                        QFile file(site.path() + QString::fromLatin1(path));
                        if (file.open(QIODevice::ReadOnly)) body = file.readAll();
                    }
                    socket->write(body.isEmpty() ? "HTTP/1.1 404 Not Found\r\n" : "HTTP/1.1 200 OK\r\n");
                    socket->write("Connection: close\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n");
                    socket->write(body);
                    socket->disconnectFromHost();
                });
            }
        });
        QVERIFY2(startServer(), qPrintable(server.errorString()));
    }

    void notesPopUpOnceAfterAnUpdate() {
        QVERIFY(update::notesDue(QStringLiteral("2.0.1"), QStringLiteral("2.1.0"), true));
        QVERIFY(!update::notesDue(QStringLiteral("2.1.0"), QStringLiteral("2.1.0"), true));
        // 2.0 kept no record: its folder says it was there; a first install shows nothing
        QVERIFY(update::notesDue({}, QStringLiteral("2.1.0"), true));
        QVERIFY(!update::notesDue({}, QStringLiteral("2.1.0"), false));
        // the first start of this version takes them (the test home exists), the next one does not
        QFile::remove(paths::home() + QStringLiteral("/update.json"));
        QVERIFY(update::takeInstalledNotes());
        QVERIFY(!update::takeInstalledNotes());
    }

    void aReleaseIsOfferedOnce() {
        QVERIFY(update::takeOfferedNotes(QStringLiteral("9.0.0")));
        QVERIFY(!update::takeOfferedNotes(QStringLiteral("9.0.0")));
        QVERIFY(update::takeOfferedNotes(QStringLiteral("9.0.1")));
    }

    void picturesFitTheWidthAndGifsPlay() {
        const QString png = base + QStringLiteral("/wide.png"), gif = base + QStringLiteral("/anim.gif"),
                      missing = base + QStringLiteral("/missing.png");
        ChangelogView view;
        view.resize(820, 640);
        // as the window does: the notes first, then the first show
        view.setNotes(QStringLiteral("## New\n\n![a missing one](%1)\n\n![wide](%2)\n\nText between.\n\n![anim](%3)\n")
                          .arg(missing, png, gif));
        view.show();
        // the 16:10 picture, not the 16:9 placeholder, at the view's width
        QVERIFY(rktest::waitFor([&] { return middle(shown(view, png)) == QColor(0, 200, 0); }));
        const QSizeF size = laidOut(view, png);
        QVERIFY2(size.width() > 400 && size.width() <= view.viewport()->width(), qPrintable(QString::number(size.width())));
        QVERIFY(qAbs(size.height() - size.width() * 10 / 16) <= 1);
        // the GIF keeps its own size and shows both of its frames
        bool red = false, blue = false;
        QVERIFY(rktest::waitFor([&] {
            const QColor c = middle(shown(view, gif));
            red |= c == QColor(255, 0, 0);
            blue |= c == QColor(0, 0, 255);
            return red && blue;
        }));
        QCOMPARE(laidOut(view, gif), QSizeF(8, 8));
        // notes open at their top, however the pictures changed the layout below
        QCOMPARE(view.verticalScrollBar()->value(), 0);
        // a wider view refits the picture
        view.resize(1100, 640);
        QVERIFY(rktest::waitFor([&] { return laidOut(view, png).width() > size.width(); }));
    }

    void picturesStayForOfflineUse() {
        const QString png = base + QStringLiteral("/wide.png");
        const QString notes = QStringLiteral("![wide](%1)\n").arg(png);
        {
            ChangelogView first;
            first.setNotes(notes);
            QVERIFY(rktest::waitFor([&] { return middle(shown(first, png)) == QColor(0, 200, 0); }));
        }
        server.close();
        ChangelogView view;
        view.resize(820, 640);
        view.show();
        view.setNotes(notes);
        QVERIFY(rktest::waitFor([&] { return middle(shown(view, png)) == QColor(0, 200, 0); }));
        QVERIFY2(startServer(), qPrintable(server.errorString()));
    }

    void localFilesAreNeverRead() {
        ChangelogView view;
        const QString local = QUrl::fromLocalFile(site.filePath(QStringLiteral("wide.png"))).toString();
        view.setNotes(QStringLiteral("![local](%1)\n").arg(local));
        const QImage img = shown(view, local);
        QVERIFY(!img.isNull());  // the "not available" picture, not the file
        QVERIFY(middle(img) != QColor(0, 200, 0));
    }

    void aReleasesNotesComeFromTheRelease() {
        update::Release r;
        r.tag = QStringLiteral("v9.9.9");
        r.version = QStringLiteral("9.9.9");
        r.page = QUrl(base + QStringLiteral("/tag/v9.9.9"));
        r.notes = QUrl(base + QStringLiteral("/download/v9.9.9/rikugan-9.9.9-notes.md"));
        ui::ChangelogWindow* w = ui::ChangelogWindow::showRelease(r);
        QPointer<ui::ChangelogWindow> guard(w);
        QCOMPARE(w->version(), QStringLiteral("9.9.9"));
        QVERIFY(rktest::waitFor([&] { return w->view()->toPlainText().contains(QStringLiteral("Rikugan 9.9.9 is here.")); }));
        // a release without its notes file points to its page
        r.tag = QStringLiteral("v9.9.8");
        r.version = QStringLiteral("9.9.8");
        r.notes = QUrl(base + QStringLiteral("/download/v9.9.8/rikugan-9.9.8-notes.md"));
        QCOMPARE(ui::ChangelogWindow::showRelease(r), w);  // one window at a time
        QVERIFY(rktest::waitFor([&] { return w->view()->toPlainText().contains(QStringLiteral("Read them on GitHub")); }));
        w->close();
        QVERIFY(rktest::waitFor([&] { return guard.isNull(); }));
    }
};

RK_TEST(ChangelogTest)
#include "test_changelog.moc"
