#pragma once
// The panel's Findings page (header ◆ button): the current database's notebook. Status filters with counts, a search,
// the list newest first and the selected finding in full (evidence, the verifier's verdict), with Jump to its
// address, Check again and Delete. Follows the notebook as the agent and the verifier change it. UI thread.
#include <memory>

#include <QMetaObject>
#include <QWidget>

QT_FORWARD_DECLARE_CLASS(QButtonGroup)
QT_FORWARD_DECLARE_CLASS(QLabel)
QT_FORWARD_DECLARE_CLASS(QLineEdit)
QT_FORWARD_DECLARE_CLASS(QListWidget)
QT_FORWARD_DECLARE_CLASS(QPushButton)
QT_FORWARD_DECLARE_CLASS(QSplitter)
QT_FORWARD_DECLARE_CLASS(QStackedWidget)
QT_FORWARD_DECLARE_CLASS(QTextBrowser)
QT_FORWARD_DECLARE_CLASS(QToolButton)

namespace rk {

struct DbContext;

namespace ui {

class FindingsPage : public QWidget {
    Q_OBJECT
public:
    explicit FindingsPage(QWidget* parent = nullptr);

    void setDatabase(std::shared_ptr<DbContext> db);
    // Shows this finding (filters cleared when it is hidden by them).
    void selectFinding(const QString& id);
    QString selectedId() const;

Q_SIGNALS:
    void backRequested();
    void navigateRequested(quint64 address);
    // the findings not settled yet (draft or verifying), for the header's count
    void countChanged(int unsettled);

protected:
    void resizeEvent(QResizeEvent* event) override;

private:
    void refresh();
    void showDetail();
    void restyle();

    std::shared_ptr<DbContext> db_;
    QMetaObject::Connection notebookConn_;
    QString status_;  // the filter: "" for every status
    QLineEdit* search_ = nullptr;
    QButtonGroup* filters_ = nullptr;
    QList<QToolButton*> filterButtons_;
    QStackedWidget* body_ = nullptr;  // the empty state, or the list and detail
    QLabel* empty_ = nullptr;
    QSplitter* split_ = nullptr;
    QListWidget* list_ = nullptr;
    QTextBrowser* detail_ = nullptr;
    QPushButton* jump_ = nullptr;
    QPushButton* recheck_ = nullptr;
    QPushButton* delete_ = nullptr;
};

}  // namespace ui
}  // namespace rk
