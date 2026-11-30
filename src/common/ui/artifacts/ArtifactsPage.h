#pragma once
// The panel's Artifacts page (header ▤ button): what the agent saved for the current database. The list newest first,
// and the selected artifact in a viewer: Markdown for reports, highlighted code for scripts and rules, a hex view for
// bytes. Copy, Export, Show in folder, Open in a host tab (bytes, where the host opens tabs) and Delete. UI thread.
#include <memory>

#include <QMetaObject>
#include <QWidget>

QT_FORWARD_DECLARE_CLASS(QLabel)
QT_FORWARD_DECLARE_CLASS(QLineEdit)
QT_FORWARD_DECLARE_CLASS(QListWidget)
QT_FORWARD_DECLARE_CLASS(QPlainTextEdit)
QT_FORWARD_DECLARE_CLASS(QPushButton)
QT_FORWARD_DECLARE_CLASS(QSplitter)
QT_FORWARD_DECLARE_CLASS(QStackedWidget)
QT_FORWARD_DECLARE_CLASS(QTextBrowser)

namespace rk {

class CancelToken;
struct DbContext;

namespace ui {

class CodeHighlighter;

class ArtifactsPage : public QWidget {
    Q_OBJECT
public:
    explicit ArtifactsPage(QWidget* parent = nullptr);
    ~ArtifactsPage() override;

    void setDatabase(std::shared_ptr<DbContext> db);
    void selectArtifact(const QString& id);
    QString selectedId() const;
    // What the viewer shows: "text", "code", "hex" (tests).
    QString viewerKind() const;

Q_SIGNALS:
    void backRequested();
    void countChanged(int artifacts);

protected:
    void resizeEvent(QResizeEvent* event) override;

private:
    void refresh();
    void showSelected();
    void exportSelected();
    void deleteSelected();
    void openInHost();
    void restyle();

    std::shared_ptr<DbContext> db_;
    QMetaObject::Connection storeConn_;
    std::shared_ptr<CancelToken> openToken_;  // an "Open in a tab" in flight
    QLineEdit* search_ = nullptr;
    QStackedWidget* body_ = nullptr;
    QLabel* empty_ = nullptr;
    QSplitter* split_ = nullptr;
    QListWidget* list_ = nullptr;
    QLabel* meta_ = nullptr;
    QStackedWidget* viewer_ = nullptr;
    QTextBrowser* markdown_ = nullptr;
    QPlainTextEdit* code_ = nullptr;
    CodeHighlighter* highlighter_ = nullptr;
    QPlainTextEdit* hex_ = nullptr;
    QPushButton* copy_ = nullptr;
    QPushButton* export_ = nullptr;
    QPushButton* reveal_ = nullptr;
    QPushButton* open_ = nullptr;
    QPushButton* delete_ = nullptr;
};

}  // namespace ui
}  // namespace rk
