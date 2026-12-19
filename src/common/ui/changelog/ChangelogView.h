#pragma once
// Markdown release notes with their pictures (the What's new window, ChangelogWindow.h). A picture at an http(s) address
// is downloaded once into ~/.rikugan/cache/notes/ on a worker thread (the system's curl, update::download), fitted to
// the view's width at the screen's pixel density, and an animated GIF plays while the view shows. A picture anywhere
// else stays blank: the notes never read local files. Raw HTML is not rendered; links open in the browser. UI thread.
#include <map>

#include <QImage>
#include <QList>
#include <QTextBrowser>

QT_FORWARD_DECLARE_CLASS(QMovie)
QT_FORWARD_DECLARE_CLASS(QTimer)

namespace rk::ui {

class ChangelogView : public QTextBrowser {
    Q_OBJECT
public:
    explicit ChangelogView(QWidget* parent = nullptr);

    // Replaces the text; pictures already fetched by this view are reused.
    void setNotes(const QString& markdown);

protected:
    QVariant loadResource(int type, const QUrl& url) override;
    void resizeEvent(QResizeEvent* e) override;
    void showEvent(QShowEvent* e) override;
    void hideEvent(QHideEvent* e) override;

private:
    struct Picture {
        enum State { Loading, Ready, Failed } state = Loading;
        bool fetching = false;
        QImage still;             // a still picture, as decoded
        QMovie* movie = nullptr;  // an animated one (owned by the view)
        QSize natural;            // its size in pixels
        QList<int> at;            // the document positions that show it
    };

    void restyle();
    void fetch(const QStringList& keys);
    void arrived(const QString& key, const QString& file, const QImage& still, bool animated, const QSize& natural);
    // Each shown picture's format sized to the width, its resource rendered for that size.
    void fit();
    void publish(const QString& key, Picture& p);
    void frame(const QString& key);
    QSize shownSize(const Picture& p) const;
    QImage placeholder(const QSize& pixels, bool failed) const;
    int contentWidth() const;

    std::map<QString, Picture> pictures_;  // by address
    int fittedWidth_ = 0;
    QTimer* refit_ = nullptr;  // resizing refits once it settles
};

}  // namespace rk::ui
